// SPDX-License-Identifier: BSD-2-Clause-Patent
#if defined(XNU_PAD_A750_GMU_FIRMWARE)
#include "PadA750CpSource.h"
#include "NativeAdrenoCpInit.h"
#include "NativeAdrenoPwrup.h"
#include <kern/clock.h>

static char padA750CpReport[360];
static unsigned padA750CpReady;
static unsigned padA750CpPhase;
static uint32_t padA750CpGxClock, padA750CpGxGmuClock;
static uint32_t padA750CpCgcStatus;
static int32_t padA750CpScmInit, padA750CpScmAvailability, padA750CpScmAperture;
static uint32_t padA750CpScmApertureSupported;
static NativeAdrenoRing padA750CpRing;
static void padStartA750Zap();

static int padReadA750Cp(void *cookie, uint32_t reg, uint32_t *value)
{
    const auto &io = *static_cast<const ShengGmuIo *>(cookie);
    return io.read32(io.cookie, ShengGmuGpu, reg * 4, value);
}

static int padWriteA750Cp(void *cookie, uint32_t reg, uint32_t value)
{
    const auto &io = *static_cast<const ShengGmuIo *>(cookie);
    return io.write32(io.cookie, ShengGmuGpu, reg * 4, value);
}

struct PadA750CpObservation {
    unsigned phase;
    uint32_t rp, wp, rbbm, status3, interrupts, fault, protect;
};

static void padA750CpCheckpoint(unsigned phase)
{
    __atomic_store_n(&padA750CpPhase, phase, __ATOMIC_RELEASE);
    // The CP path is opt-in. Let the independent Boot writer persist the next
    // phase before GPU register access can stop the host on a bus fault.
    IOSleep(400);
}

static IOReturn padA750CpPlatform()
{
    const auto clocks = padMapA750Mmio(kPadA750GpuCc, kPadA750GpuCcBytes);
    if (!clocks)
        return kIOReturnNoResources;
    const uintptr_t base = clocks->getVirtualAddress();
    padA750CpGxClock = read32(base, 0x90a8);
    padA750CpGxGmuClock = read32(base, 0x90bc);
    // Mainline and the board's original driver use GPU_INIT_REGS for
    // always-on and thermal sensor registers. BCL remains disabled here.
    const auto init = padA750ScmCall(0x42002801, 1, (1u << 0) | (1u << 3));
    padA750CpScmInit = static_cast<int32_t>(init.transport);
    if (init.transport && init.transport != -4)
        return kIOReturnIOError;
    // SCM configures the CP aperture for the already verified GPU bank 0.
    const auto available = padA750ScmCall(0x42000601, 1, 0x02000c1b);
    padA750CpScmAvailability = static_cast<int32_t>(available.transport);
    padA750CpScmApertureSupported = !available.transport && available.result;
    if (padA750CpScmApertureSupported) {
        const auto aperture = padA750ScmCall(0x42000c1b, 4, 0xffff0000, UINT32_MAX, UINT32_MAX, UINT32_MAX);
        padA750CpScmAperture = static_cast<int32_t>(aperture.transport);
        if (aperture.transport)
            return kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

static IOReturn padEnableA750CpClockGating(const ShengGmuIo &io)
{
    const auto gmuWrite = [&](uint32_t reg, uint32_t value) {
        return io.write32(io.cookie, ShengGmuCore, reg * 4 - SHENG_GMU_CORE_GPU_DELTA, value);
    };
    const auto gpuWrite = [&](uint32_t reg, uint32_t value) {
        return io.write32(io.cookie, ShengGmuGpu, reg * 4, value);
    };
    // The A750 profile has no per-block HWCG table. Both KGSL and MSM
    // load the A7xx hardware clock-gating state through the P2S handshake.
    if (gmuWrite(REG_GPU_GMU_AO_GMU_CGC_MODE_CNTL, PAD_CP_A750_GMU_CGC_MODE) ||
        gmuWrite(REG_GPU_GMU_AO_GMU_CGC_DELAY_CNTL, 0x10111) ||
        gmuWrite(REG_GPU_GMU_AO_GMU_CGC_HYST_CNTL, 0x5555) ||
        gpuWrite(PAD_CP_RBBM_CLOCK_CNTL_GLOBAL, 1) || gpuWrite(PAD_CP_RBBM_CGC_GLOBAL_LOAD_CMD, 1) ||
        gpuWrite(PAD_CP_RBBM_CGC_P2S_TRIG_CMD, 1) || io.barrier(io.cookie))
        return kIOReturnIOError;
    uint32_t status;
    for (unsigned poll = 0; poll < 10; ++poll) {
        IODelay(1);
        if (io.read32(io.cookie, ShengGmuGpu, PAD_CP_RBBM_CGC_P2S_STATUS * 4, &status) ||
            status == UINT32_MAX)
            return kIOReturnIOError;
        __atomic_store_n(&padA750CpCgcStatus, status, __ATOMIC_RELAXED);
        if (status & 1)
            return gpuWrite(PAD_CP_RBBM_CLOCK_CNTL_GLOBAL, 0) || io.barrier(io.cookie) ?
                kIOReturnIOError : kIOReturnSuccess;
    }
    return kIOReturnTimeout;
}

// Stock pineapple_data assigns SCID 9 to graphics and SCID 11 to GPU
// page-table walks. Each slice's capacity is split across the four banks.
struct PadGpuCacheState {
    unsigned stage;
    uint32_t version, banks, config, ways, writeMask, before, after, route[2], bank, offset, observed;
};
static PadGpuCacheState padGpuCache, padGpuHtwCache;
enum class PadGpuSlice : unsigned { Graphics = 9, TableWalk = 11 };

static void padActivateGpuSlice(PadGpuCacheState &s, PadGpuSlice client)
{
    constexpr unsigned base = 0x25000000, broadcast = 0x25800000;
    const unsigned slice = static_cast<unsigned>(client);
    const bool walk = client == PadGpuSlice::TableWalk;
    const unsigned capacityKiB = walk ? 512 : 3096;
    const unsigned attr = (capacityKiB * 1024 / 4 / 64) << 16 | (1u << 4) | (walk ? 1u << 3 : 0);
    s.stage = 1;
    auto common = padMapA750Mmio(base + 0x34000, 0x1000);
    if (!common) return;
    s.version = read32(common->getVirtualAddress(), 0);
    s.banks = read32(common->getVirtualAddress(), 0xc) >> 28;
    if (s.version >> 24 != 5 || s.banks != 4) return;
    OSSharedPtr<IOMemoryMap> states[4], configs[4];
    bool active = true;
    unsigned emptyBanks = 0;
    // The settings are per-SCID bitmaps shared with other LLCC clients.
    // Program their GPU bit only on an unconfigured, inactive slice.
    const unsigned bit = 1u << slice;
    constexpr unsigned regs[] = {0xf00, 0xf0c, 0xf10, 0xf14, 0xf18, 0xf1c,
                                 0xf20, 0xf24, 0xf28, 0xf30, 0xf2c};
    constexpr unsigned count = sizeof(regs) / sizeof(regs[0]);
    uint32_t original[count]{}, wanted[count]{};
    for (unsigned i = 0; i < 4; ++i) {
        s.bank = i;
        configs[i] = padMapA750Mmio(base + i * 0x200000 + 0x21000, 0x1000);
        states[i] = padMapA750Mmio(base + i * 0x200000 + slice * 4096, 0x1000);
        if (!configs[i] || !states[i]) return;
        const auto cfg = configs[i]->getVirtualAddress();
        s.config = read32(cfg, 4 + slice * 8);
        s.ways = read32(cfg, 0x100 + slice * 4);
        s.before = read32(states[i]->getVirtualAddress(), 4);
        s.offset = slice * 8;
        s.observed = read32(cfg, s.offset);
        if (s.observed || ((s.before & 3) != 1 && (s.before & 3) != 2)) return;
        const bool empty = !s.config && !s.ways && (s.before & 3) == 2;
        if (empty) ++emptyBanks;
        else if (s.config != attr || s.ways != 0xffffff) return;
        for (unsigned j = 0; j < count; ++j) {
            s.offset = regs[j];
            s.observed = read32(cfg, regs[j]);
            // VICT_PRIO is a 32-SCID bitmap. On the stock 5.0 controller
            // it reads with every bit set before Linux configures the slices.
            // Require all four banks and the broadcast copy to agree before
            // changing the GPU bit, then check that every other bit survived.
            if ((s.observed == UINT32_MAX && regs[j] != 0xf30) ||
                (i && original[j] != s.observed)) return;
            original[j] = s.observed;
            wanted[j] = !walk && regs[j] == 0xf2c ? s.observed | bit : s.observed & ~bit;
            if (!empty && s.observed != wanted[j]) return;
        }
        s.writeMask = original[count - 1];
        active &= (s.before & 3) == 1;
    }
    if (emptyBanks) {
        if (emptyBanks != 4) return;
        auto config = padMapA750Mmio(broadcast + 0x21000, 0x1000, true);
        if (!config) return;
        const auto cfg = config->getVirtualAddress();
        for (unsigned j = 0; j < count; ++j) {
            s.offset = regs[j]; s.observed = read32(cfg, regs[j]);
            if (s.observed != original[j]) return;
        }
        write32(cfg, 4 + slice * 8, attr);
        write32(cfg, 0x100 + slice * 4, 0xffffff);
        for (unsigned j = 0; j < count; ++j)
            if (original[j] != wanted[j]) write32(cfg, regs[j], wanted[j]);
        __asm__ volatile("dsb sy" ::: "memory");
        bool verified = true;
        for (auto &bank : configs) {
            const auto at = bank->getVirtualAddress();
            s.config = read32(at, 4 + slice * 8);
            s.ways = read32(at, 0x100 + slice * 4);
            s.writeMask = read32(at, 0xf2c);
            verified &= s.config == attr && s.ways == 0xffffff;
            for (unsigned j = 0; j < count; ++j) {
                s.offset = regs[j]; s.observed = read32(at, regs[j]);
                if (s.observed != wanted[j]) { verified = false; break; }
            }
            if (!verified) break;
        }
        if (!verified) {
            for (unsigned j = 0; j < count; ++j)
                if (original[j] != wanted[j]) write32(cfg, regs[j], original[j]);
            write32(cfg, 0x100 + slice * 4, 0);
            write32(cfg, 4 + slice * 8, 0);
            __asm__ volatile("dsb sy" ::: "memory");
            return;
        }
    }
    s.stage = 2;
    if (!active) {
        auto control = padMapA750Mmio(broadcast + slice * 4096, 0x1000, true);
        if (!control) return;
        const auto address = control->getVirtualAddress();
        write32(address, 0, 3);
        __asm__ volatile("dsb sy" ::: "memory");
        write32(address, 0, 2);
        __asm__ volatile("dsb sy" ::: "memory");
        for (unsigned us = 0; us < 100; ++us) {
            active = true;
            for (auto &state : states) {
                s.after = read32(state->getVirtualAddress(), 4);
                active &= (s.after & 0x13) == 0x11;
            }
            if (active) break;
            IODelay(1);
        }
        if (!active) return;
        write32(address, 8, 1);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    s.stage = 3;
}

static void padConfigureGpuCache()
{
    unsigned requested = 0;
    if (!PE_get_default("opd2404-gpu-system-cache", &requested, sizeof(requested)) || requested != 1) return;
    auto &s = padGpuCache;
    padActivateGpuSlice(s, PadGpuSlice::Graphics);
    if (s.stage != 3) return;
    constexpr auto slice = static_cast<unsigned>(PadGpuSlice::Graphics);
    auto &io = padA750GmuDevice.io;
    const unsigned route0 = (slice << 10) | (1u << 8), route1 = slice * 0x2108421u;
    uint32_t previous0 = 0, previous1 = 0;
    if (padReadA750Cp(&io, PAD_CP_GBIF_SCACHE_CNTL0, &previous0) ||
        padReadA750Cp(&io, PAD_CP_GBIF_SCACHE_CNTL1, &previous1) ||
        previous0 == UINT32_MAX || previous1 == UINT32_MAX) return;
    if (padWriteA750Cp(&io, PAD_CP_GBIF_SCACHE_CNTL1, route1) ||
        padWriteA750Cp(&io, PAD_CP_GBIF_SCACHE_CNTL0, route0) || io.barrier(io.cookie) ||
        padReadA750Cp(&io, PAD_CP_GBIF_SCACHE_CNTL0, &s.route[0]) ||
        padReadA750Cp(&io, PAD_CP_GBIF_SCACHE_CNTL1, &s.route[1]) ||
        s.route[0] != route0 || s.route[1] != route1) {
        (void)padWriteA750Cp(&io, PAD_CP_GBIF_SCACHE_CNTL0, previous0);
        (void)padWriteA750Cp(&io, PAD_CP_GBIF_SCACHE_CNTL1, previous1);
        (void)io.barrier(io.cookie);
        return;
    }
    s.stage = 4;
    // On this coherent QSMMUv500, KGSL activates the HTW slice without a
    // second GBIF route or a change of the live context-bank cache policy.
    padActivateGpuSlice(padGpuHtwCache, PadGpuSlice::TableWalk);
}

static IOReturn padInitializeA750Cp(PadA750CpObservation &seen, bool restarting = false, uint32_t completed = 0)
{
    auto &io = padA750GmuDevice.io;
    const auto wr = [&](uint32_t reg, uint32_t value) { return padWriteA750Cp(&io, reg, value); };
    const auto rd = [&](uint32_t reg, uint32_t &value) { return padReadA750Cp(&io, reg, &value); };
    const auto wr64 = [&](uint32_t reg, uint64_t value) {
        return wr(reg, static_cast<uint32_t>(value)) || wr(reg + 1, static_cast<uint32_t>(value >> 32));
    };
    const auto faulted = [] {
        return __atomic_load_n(&padA750GpuContextFault, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&padA750SmmuGlobalFault, __ATOMIC_ACQUIRE);
    };
    const auto checkpoint = [restarting](unsigned phase) {
        if (!restarting)
            padA750CpCheckpoint(phase);
    };
    if (faulted())
        return kIOReturnNotReady;
    seen.phase = 1;
    checkpoint(1);
    if (!restarting) {
        if (const IOReturn platform = padA750CpPlatform())
            return platform;
    }
    // Core values are from the selected A750 A7xx init path. Keep this
    // single ring idle and in its initial secure state during CP_ME_INIT.
    constexpr uint64_t kUcheTrapBase = 0x1fffffffff000ull;
    constexpr uint64_t kGmemBase = 16u << 20;
    constexpr uint64_t kGmemBytes = 3u << 20;
    if (wr(PAD_CP_RBBM_INT_0_MASK, 0) || wr(PAD_CP_GBIF_HALT, 0) || wr(PAD_CP_RBBM_GBIF_HALT, 0) ||
        wr(PAD_CP_RBBM_GBIF_CLIENT_QOS_CNTL, 0x02120212) || wr(PAD_CP_UCHE_GBIF_GX_CONFIG, 0x010240e0) ||
        wr(PAD_CP_RBBM_PERFCTR_GPU_BUSY_MASKED, UINT32_MAX) ||
        wr64(PAD_CP_UCHE_TRAP_BASE, kUcheTrapBase) || wr64(PAD_CP_UCHE_WRITE_THRU_BASE, kUcheTrapBase) ||
        wr64(PAD_CP_UCHE_GMEM_RANGE_MIN, kGmemBase) ||
        wr64(PAD_CP_UCHE_GMEM_RANGE_MAX, kGmemBase + kGmemBytes - 1) ||
        wr(PAD_CP_UCHE_CACHE_WAYS, 1u << 23) || wr(PAD_CP_CP_AHB_CNTL, 1) ||
        wr(PAD_CP_RBBM_PERFCTR_CNTL, 1) || wr(PAD_CP_RBBM_INTERFACE_HANG_INT_CNTL, 0x40cfffff) ||
        wr(PAD_CP_UCHE_CLIENT_PF, 0x81) || wr(PAD_CP_UCHE_CMDQ_CONFIG, 0x6690e))
        return kIOReturnIOError;
    uint32_t eco;
    if (rd(PAD_CP_RB_CMP_DBG_ECO_CNTL, eco) || wr(PAD_CP_RB_CMP_DBG_ECO_CNTL, eco | (1u << 19)) ||
        wr(PAD_CP_TPL1_DBG_ECO_CNTL1, 0xc0700))
        return kIOReturnIOError;
    unsigned rendering = 0;
    if (PE_parse_boot_argn("opd2404-a750-graphics", &rendering, sizeof(rendering)) && rendering == 1) {
        // Pineapple uses UBWC 4.0 encoding, swizzle levels 2/3 and bank
        // bit 16. A7xx sets the GRAS mode for both BR and BV pipes.
        if (wr(PAD_CP_RB_NC_MODE_CNTL, (1u << 11) | (1u << 4) | (3u << 1)) ||
            wr(PAD_CP_TPL1_NC_MODE_CNTL, 3u << 1) ||
            wr(PAD_CP_SP_NC_MODE_CNTL, (2u << 4) | (3u << 1)) ||
            wr(PAD_CP_UCHE_MODE_CNTL, 3u << 21) || wr(PAD_CP_RBBM_NC_MODE_CNTL, 1))
            return kIOReturnIOError;
        for (unsigned pipe = 1; pipe <= 2; ++pipe) {
            if (wr(PAD_CP_CP_APERTURE_CNTL_HOST, pipe << 12) || wr(PAD_CP_GRAS_NC_MODE_CNTL, 3u << 5))
                return kIOReturnIOError;
        }
        if (wr(PAD_CP_CP_APERTURE_CNTL_HOST, 0))
            return kIOReturnIOError;
        padConfigureGpuCache();
    }
    checkpoint(2);
    if (wr(PAD_CP_CP_PROTECT_CNTL, 0x0b))
        return kIOReturnIOError;
    for (unsigned index = 0; index < sizeof(pad_a750_cp_protect) / sizeof(pad_a750_cp_protect[0]); ++index) {
        const uint32_t value = pad_a750_cp_protect[index];
        uint32_t readback;
        if (value && (wr(PAD_CP_CP_PROTECT + index, value) ||
            rd(PAD_CP_CP_PROTECT + index, readback) || readback != value))
            return kIOReturnIOError;
    }
    if (const IOReturn gating = padEnableA750CpClockGating(io))
        return gating;
    uint32_t values[sizeof(pad_a750_cp_powerup) / sizeof(pad_a750_cp_powerup[0])];
    for (unsigned index = 0; index < sizeof(values) / sizeof(values[0]); ++index) {
        if (rd(pad_a750_cp_powerup[index], values[index]))
            return kIOReturnIOError;
    }
    size_t written;
    const NativeAdrenoPwrupCounts counts{0, sizeof(values) / sizeof(values[0]), 0};
    auto status = NativeAdrenoPwrupList::pack(counts, nullptr, nullptr, pad_a750_cp_powerup, values, nullptr,
        static_cast<uint8_t *>(padA750GpuBuffers[3].cpu), padA750GpuExtents[3].bytes, &written);
    if (status)
        return status;

    seen.phase = 2;
    checkpoint(3);
    const auto &sqe = padA750GpuExtents[0];
    const auto &ring = padA750GpuExtents[1];
    const auto &fence = padA750GpuExtents[2];
    // Standard A7xx APRIV CP fetches, register data reads and writes.
    // The bring-up does not start the auxiliary LPAC ring.
    if (wr(PAD_CP_CP_APRIV_CNTL, 0x6f) || wr(PAD_CP_CP_BV_APRIV_CNTL, 0x0f) ||
        wr64(PAD_CP_CP_SQE_INSTR_BASE, sqe.iova))
        return kIOReturnIOError;
    const NativeAdrenoRingIo ringIo{&io, padWriteA750Cp, padReadA750Cp, [](void *cookie) {
        const auto &bus = *static_cast<const ShengGmuIo *>(cookie);
        return bus.barrier(bus.cookie);
    }, nullptr, nullptr};
    const NativeAdrenoRingCache ringCache{nullptr,
        [](void *, const volatile uint32_t *, size_t) { __asm__ volatile("dsb oshst" ::: "memory"); return 0; },
        [](void *, volatile uint32_t *, size_t) { __asm__ volatile("dmb oshld" ::: "memory"); return 0; }};
    status = restarting ? padA750CpRing.restart(completed) :
        padA750CpRing.attach(&ringIo, &ringCache, padA750GpuBuffers[1].cpu, ring.bytes, ring.iova,
            padA750GpuBuffers[2].cpu, fence.bytes, fence.iova);
    if (status)
        return status;
    checkpoint(4);
    uint32_t bvLow, bvHigh;
    if (wr64(PAD_CP_CP_BV_RB_RPTR_ADDR, fence.iova + 8) || io.barrier(io.cookie) ||
        rd(PAD_CP_CP_BV_RB_RPTR_ADDR, bvLow) || rd(PAD_CP_CP_BV_RB_RPTR_ADDR + 1, bvHigh) ||
        ((uint64_t(bvHigh) << 32) | bvLow) != fence.iova + 8)
        return kIOReturnIOError;
    checkpoint(5);
    if (wr(PAD_CP_CP_SQE_CNTL, 1) || io.barrier(io.cookie))
        return kIOReturnIOError;
    seen.phase = 3;
    checkpoint(6);
    const NativeAdrenoCpInitConfig config{sqe.iova, padA750GpuExtents[3].iova, 1};
    uint32_t unusedFence = 0;
    NativeAdrenoCpInit init;
    status = init.run(&ringIo, &padA750CpRing, &config, &unusedFence, false);
    if (status)
        return status;
    uint64_t deadline;
    clock_interval_to_deadline(20, NSEC_PER_MSEC, &deadline);
    for (unsigned poll = 0; poll < 200 && mach_absolute_time() < deadline; ++poll) {
        if (rd(PAD_CP_CP_RB_RPTR, seen.rp) || rd(PAD_CP_CP_RB_WPTR, seen.wp) ||
            rd(PAD_CP_RBBM_STATUS, seen.rbbm) || rd(PAD_CP_RBBM_STATUS3, seen.status3) ||
            rd(PAD_CP_RBBM_INT_0_STATUS, seen.interrupts) || rd(PAD_CP_CP_HW_FAULT, seen.fault) ||
            rd(PAD_CP_CP_PROTECT_STATUS, seen.protect) || faulted())
            return kIOReturnIOError;
        if (seen.rp == 10 && seen.wp == 10 && !(seen.rbbm & (1u << 31)) && !seen.fault && !seen.protect) {
            seen.phase = 4;
            return kIOReturnSuccess;
        }
        IODelay(100);
    }
    return kIOReturnTimeout;
}

static void padStartA750Cp()
{
    PadA750CpObservation seen{};
    const auto status = padInitializeA750Cp(seen);
    snprintf(padA750CpReport, sizeof(padA750CpReport),
        "OPD2404 A750 CP: result=%08x phase=%u rp=%08x wp=%08x rbbm=%08x status3=%08x "
        "intr=%08x fault=%08x protect=%08x fsr=%08x clocks=%08x,%08x scm=%d,%d,%u,%d\n",
        static_cast<unsigned>(status), seen.phase, seen.rp, seen.wp, seen.rbbm, seen.status3,
        seen.interrupts, seen.fault, seen.protect, __atomic_load_n(&padA750GpuContextFault, __ATOMIC_ACQUIRE),
        padA750CpGxClock, padA750CpGxGmuClock,
        padA750CpScmInit, padA750CpScmAvailability, padA750CpScmApertureSupported, padA750CpScmAperture);
    __atomic_store_n(&padA750CpReady, 1, __ATOMIC_RELEASE);
    unsigned loadZap = 0;
    if (!status && PE_parse_boot_argn("opd2404-a750-zap", &loadZap, sizeof(loadZap)) && loadZap == 1)
        padStartA750Zap();
}
#endif
