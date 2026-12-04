// SPDX-License-Identifier: BSD-2-Clause-Patent
#if defined(XNU_PAD_A750_GMU_FIRMWARE)
#include "PadA750HfiSource.h"
#include "ShengGmuCommandDb.h"
#include "ShengGmuCommandDbSource.h"
#include <kern/clock.h>

static char padA750HfiReport[620];
static unsigned padA750HfiReady;
static char padA750GxReport[240];
static unsigned padA750GxReady;

struct PadA750HfiQueueSnapshot {
    uint32_t table;
    uint32_t version, first, stride, queues, active;
    uint32_t command[7];
    uint32_t status, type, read, write;
    uint32_t packet[4];
    uint32_t debugRead, debugWrite, debugHeader;
};

static void padReadA750HfiQueues(PadA750HfiQueueSnapshot &out)
{
    const auto *shared = padA750GmuDevice.hfi.shared;
    if (!shared)
        return;
    __asm__ volatile("dmb oshld" ::: "memory");
    out.table = shared[1];
    out.version = shared[0];
    out.first = shared[2];
    out.stride = shared[3];
    out.queues = shared[4];
    out.active = shared[5];
    for (unsigned i = 0; i < 5; ++i)
        out.command[i] = shared[6 + i];
    out.command[5] = shared[6 + 10];
    out.command[6] = shared[6 + 11];
    const auto *response = shared + 6 + 12;
    out.status = response[0];
    out.type = response[2];
    out.read = response[10];
    out.write = response[11];
    const auto *debug = response + 12;
    out.debugRead = debug[10];
    out.debugWrite = debug[11];
    __asm__ volatile("dmb oshld" ::: "memory");
    constexpr unsigned kRingWords = 1024;
    const auto *ring = shared + PAD_HFI_RING_DWORD_OFFSET + kRingWords;
    if (out.read < kRingWords && out.read != out.write) {
        for (unsigned i = 0; i < sizeof(out.packet) / sizeof(out.packet[0]); ++i)
            out.packet[i] = ring[(out.read + i) & (kRingWords - 1)];
    }
    if (out.debugRead < kRingWords && out.debugRead != out.debugWrite)
        out.debugHeader = ring[kRingWords + out.debugRead];
}

static int padReadA750HfiCore(uint32_t reg, uint32_t &value)
{
    auto &io = padA750GmuDevice.io;
    return io.read32(io.cookie, ShengGmuCore, reg * 4 - SHENG_GMU_CORE_GPU_DELTA, &value);
}

static int padWriteA750HfiCore(uint32_t reg, uint32_t value)
{
    auto &io = padA750GmuDevice.io;
    return io.write32(io.cookie, ShengGmuCore, reg * 4 - SHENG_GMU_CORE_GPU_DELTA, value) ||
        io.barrier(io.cookie);
}

static bool padA750HfiHealthy()
{
    uint32_t reset, ready, ao, cm3;
    return !__atomic_load_n(&padA750SmmuGlobalFault, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&padA750SmmuContextFault, __ATOMIC_ACQUIRE) &&
        !padReadA750HfiCore(REG_GMU_CM3_SYSRESET, reset) && reset == 0 &&
        !padReadA750HfiCore(REG_GMU_HFI_CTRL_STATUS, ready) && (ready & 1) &&
        !padReadA750HfiCore(REG_GMU_AO_HOST_INTERRUPT_STATUS, ao) && !(ao & SHENG_GMU_AO_FATAL_MASK) &&
        !padReadA750HfiCore(REG_GMU_GMU2HOST_INTR_INFO, cm3) && !(cm3 & SHENG_GMU_CM3_FATAL_MASK);
}

static AdrenoHfiStartupStatus padA750HfiVotes(AdrenoHfiStartupConfig &config, ShengGmuDbStatus &dbStatus)
{
    const auto map = padMapA750Mmio(SHENG_GMU_COMMAND_DB_BASE, SHENG_GMU_COMMAND_DB_BYTES);
    auto *copy = map ? static_cast<uint8_t *>(IOMallocData(SHENG_GMU_COMMAND_DB_BYTES)) : nullptr;
    if (!copy)
        return AdrenoHfiStartupInvalid;
    for (size_t offset = 0; offset < SHENG_GMU_COMMAND_DB_BYTES; offset += sizeof(uint32_t)) {
        const uint32_t value = read32(map->getVirtualAddress(), static_cast<unsigned>(offset));
        memcpy(copy + offset, &value, sizeof(value));
    }
    ShengGmuVoteInputs votes{};
    votes.chip_id = SHENG_GMU_CHIP_ID;
    // Board AOP DB version from the bound OPD2404 cold-boot receipt.
    dbStatus = ShengGmuCommandDbInputs(copy, SHENG_GMU_COMMAND_DB_BYTES, 1, &votes);
    const auto status = dbStatus == ShengGmuDbSuccess ? ShengGmuBuildStartup(&votes, &config) : AdrenoHfiStartupInvalid;
    IOFreeData(copy, SHENG_GMU_COMMAND_DB_BYTES);
    return status;
}

static AdrenoHfiStatus padA750HfiExchange(unsigned id, const uint32_t *data, size_t words,
    uint32_t &header, uint32_t &error, uint32_t *value = nullptr)
{
    auto &hfi = padA750GmuDevice.hfi;
    if (!padA750HfiHealthy())
        return AdrenoHfiWaitError;
    uint64_t deadline;
    // Use the original Gen7 HFI completion signal and deadline. The message
    // interrupt follows firmware's publication of the response queue data.
    constexpr uint32_t kMessageQueue = 1;
    clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
    auto status = AdrenoHfiSend(&hfi, id, data, words, &header);
    if (status != AdrenoHfiSuccess)
        return status;
    uint32_t reply[16];
    size_t replyWords = 0;
    for (unsigned poll = 0; poll < 1000 && mach_absolute_time() < deadline; ++poll) {
        uint32_t interrupts;
        if (!padA750HfiHealthy() || padReadA750HfiCore(REG_GMU_GMU2HOST_INTR_INFO, interrupts))
            return AdrenoHfiWaitError;
        if (interrupts & kMessageQueue) {
            if (padWriteA750HfiCore(REG_GMU_GMU2HOST_INTR_CLR, kMessageQueue))
                return AdrenoHfiWaitError;
            status = AdrenoHfiPoll(&hfi, reply, sizeof(reply) / sizeof(reply[0]), &replyWords, &error);
            if (status != AdrenoHfiEmpty) {
                if (value && status == AdrenoHfiSuccess) {
                    if (replyWords != 1) return AdrenoHfiCorrupt;
                    *value = reply[0];
                }
                return status;
            }
        }
        IOSleep(1);
    }
    return AdrenoHfiTimeout;
}

struct PadA750GxObservation {
    uint32_t header, error, interrupt, gxBefore, gxDuring, fence;
    unsigned phase, vote, held;
};

static IOReturn padObserveA750Gx(PadA750GxObservation &seen)
{
    constexpr unsigned kGxCfgGdsc = 0x9060; // stock GX GDSCR + CFG_GDSCR_OFFSET
    constexpr uint32_t kGxPowerUp = 1u << 16;
    constexpr uint32_t kOobGpuSet = 1u << 30;
    constexpr uint32_t kOobGpuAck = 1u << 31;
    auto cc = padMapA750Mmio(kPadA750GpuCc, kPadA750GpuCcBytes);
    if (!cc || !padA750HfiHealthy())
        return kIOReturnNotReady;
    const uintptr_t base = cc->getVirtualAddress();
    seen.gxBefore = read32(base, kGxCfgGdsc);
    if (seen.gxBefore == UINT32_MAX)
        return kIOReturnIOError;
    unsigned bandwidth = 0;
    const uint32_t perf = ShengGmuPerfVote(1, &bandwidth);
    if (perf != 1 || !bandwidth)
        return kIOReturnUnsupported;
    const uint32_t payload[] = {1, perf, bandwidth}; // blocking HFI GX_BW_PERF_VOTE
    seen.phase = 1;
    seen.vote = padA750HfiExchange(30, payload, sizeof(payload) / sizeof(payload[0]), seen.header, seen.error);
    if (seen.vote != AdrenoHfiSuccess)
        return kIOReturnIOError;

    seen.phase = 2;
    if (padReadA750HfiCore(REG_GMU_GMU2HOST_INTR_INFO, seen.interrupt) || (seen.interrupt & kOobGpuAck))
        return kIOReturnBusy;
    if (padWriteA750HfiCore(REG_GMU_HOST2GMU_INTR_SET, kOobGpuSet))
        return kIOReturnIOError;
    IOReturn result = kIOReturnTimeout;
    uint64_t deadline;
    clock_interval_to_deadline(20, NSEC_PER_MSEC, &deadline);
    for (unsigned poll = 0; poll < 200 && mach_absolute_time() < deadline; ++poll) {
        if (!padA750HfiHealthy() || padReadA750HfiCore(REG_GMU_GMU2HOST_INTR_INFO, seen.interrupt)) {
            result = kIOReturnIOError;
            break;
        }
        seen.gxDuring = read32(base, kGxCfgGdsc);
        if ((seen.interrupt & kOobGpuAck) && seen.gxDuring != UINT32_MAX && (seen.gxDuring & kGxPowerUp)) {
            result = padReadA750HfiCore(REG_GMU_AO_AHB_FENCE_CTRL, seen.fence) ? kIOReturnIOError : kIOReturnSuccess;
            break;
        }
        IODelay(100);
    }
    unsigned prepareGpu = 0;
    if (!result && !seen.fence &&
        PE_parse_boot_argn("opd2404-a750-gpu-dma", &prepareGpu, sizeof(prepareGpu)) && prepareGpu == 1 &&
        padPrepareA750GpuDma() == kIOReturnSuccess) {
        unsigned startCp = 0;
        if (PE_parse_boot_argn("opd2404-a750-cp", &startCp, sizeof(startCp)) && startCp == 1)
            padStartA750Cp();
    }
    // Own the OOB vote for the lifetime of the published graphics service.
    // Otherwise release this request after the command-processor handoff.
#if defined(XNU_PAD_A750_GRAPHICS)
    seen.held = padA750GraphicsLive;
#endif
    if (padWriteA750HfiCore(REG_GMU_GMU2HOST_INTR_CLR, kOobGpuAck) ||
        (!seen.held && padWriteA750HfiCore(REG_GMU_HOST2GMU_INTR_SET, kOobGpuAck)))
        return kIOReturnIOError;
    if (!result)
        seen.phase = 3;
    return result;
}

#if defined(XNU_PAD_A750_GRAPHICS)
#include "PadA750Dcvs.inc"
#endif

static void padStartA750Gx()
{
    PadA750GxObservation seen{};
    const IOReturn result = padObserveA750Gx(seen);
    snprintf(padA750GxReport, sizeof(padA750GxReport),
        "OPD2404 A750 GX: result=%08x phase=%u vote=%u header=%08x fw_error=%08x "
        "intr=%08x gx_before=%08x gx_during=%08x fence=%08x held=%u\n",
        static_cast<unsigned>(result), seen.phase, seen.vote, seen.header, seen.error,
        seen.interrupt, seen.gxBefore, seen.gxDuring, seen.fence, seen.held);
    __atomic_store_n(&padA750GxReady, 1, __ATOMIC_RELEASE);
#if defined(XNU_PAD_A750_GRAPHICS)
    if (!result && seen.held) padStartA750Dcvs();
#endif
}

static void padStartA750Hfi()
{
    auto &device = padA750GmuDevice;
    AdrenoHfiStartupConfig config{};
    ShengGmuDbStatus dbStatus = ShengGmuDbArgument;
    AdrenoHfiStatus exchange = AdrenoHfiInvalid;
    uint32_t version = UINT32_MAX, header = 0, error = 0;
    unsigned acknowledged = 0;
    unsigned stage = AdrenoHfiStageNone;
    if (padA750HfiHealthy() && !padReadA750HfiCore(REG_GMU_CM3_DTCM_START + 0xffc, version) &&
        version == 0x20060001 && padA750HfiVotes(config, dbStatus) == AdrenoHfiStartupSuccess) {
        // OnePlus HFI 2.6.1 uses a versioned performance table (message 15).
        // The two sections carry GX and GMU OPPs in kHz, with ACD disabled.
        uint32_t payload[159]{};
        unsigned stock = 0;
        if (!PE_get_default("opd2404-gpu-stock-dvfs", &stock, sizeof(stock)) || stock != 1) {
            // AdrenoHfiStartupValidate rejects a table whose entries past gpu_count still
            // carry an OPP, so the truncation must zero the remaining levels. With ACD the
            // mask indexes the original OPP positions, so keep the full validated table.
            if (!config.acd_enable_mask) {
                for (unsigned i = 5; i < sizeof(config.gpu) / sizeof(config.gpu[0]); ++i)
                    config.gpu[i] = AdrenoHfiPerformanceLevel{};
                config.gpu_count = 5; // Off plus the original four startup levels.
            }
        }
        size_t size = 0;
        payload[size++] = 0;
        payload[size++] = 1; // HFI_TABLE_GPU_PERF
        payload[size++] = config.gpu_count;
        payload[size++] = 3;
        for (unsigned i = 0; i < config.gpu_count; ++i) {
            payload[size++] = config.gpu[i].vote;
            payload[size++] = UINT32_MAX;
            payload[size++] = static_cast<uint32_t>(config.gpu[i].hz / 1000);
        }
        payload[size++] = config.gmu_count;
        payload[size++] = 2;
        for (unsigned i = 0; i < config.gmu_count; ++i) {
            payload[size++] = config.gmu[i].vote;
            payload[size++] = static_cast<uint32_t>(config.gmu[i].hz / 1000);
        }
        stage = AdrenoHfiStagePerformance;
        exchange = padA750HfiExchange(15, payload, size, header, error);
        const AdrenoHfiStartupStage next[] = {AdrenoHfiStageBandwidth, AdrenoHfiStageCoreStart, AdrenoHfiStageStart};
        for (const auto nextStage : next) {
            if (exchange != AdrenoHfiSuccess)
                break;
            acknowledged |= 1u << stage;
            stage = nextStage;
            uint32_t id = 0;
            if (AdrenoHfiStartupEncode(&config, nextStage, &id, payload, sizeof(payload) / sizeof(payload[0]), &size)) {
                exchange = AdrenoHfiInvalid;
                break;
            }
            exchange = padA750HfiExchange(id, payload, size, header, error);
        }
        if (exchange == AdrenoHfiSuccess && !padA750HfiHealthy())
            exchange = AdrenoHfiWaitError;
        if (exchange == AdrenoHfiSuccess) {
            acknowledged |= 1u << stage;
            stage = AdrenoHfiStageComplete;
        }
    }
    uint32_t reset = 0;
    PadA750HfiQueueSnapshot queues{};
    if (exchange != AdrenoHfiSuccess && stage != AdrenoHfiStageNone) {
        padReadA750HfiQueues(queues);
        device.poisoned = 1;
        device.hfi.poisoned = 1;
        if (padWriteA750HfiCore(REG_GMU_CM3_SYSRESET, 1) || padReadA750HfiCore(REG_GMU_CM3_SYSRESET, reset))
            reset = UINT32_MAX;
    }
    snprintf(padA750HfiReport, sizeof(padA750HfiReport),
        "OPD2404 A750 HFI: result=%u stage=%u ack=%08x db=%u version=%08x header=%08x error=%08x "
        "skipped=%u skipped_header=%08x skipped_code=%08x reset=%08x table=%u response=%08x,%08x,%u,%u "
        "packet=%08x,%08x,%08x,%08x debug=%u,%u,%08x "
        "qtbl=%x,%x,%x,%x,%x cmd=%x,%x,%x,%x,%x,%x,%x\n",
        exchange, stage, acknowledged, dbStatus, version, header, error,
        device.hfi.skipped, device.hfi.skipped_header, device.hfi.skipped_code, reset,
        queues.table, queues.status, queues.type, queues.read, queues.write,
        queues.packet[0], queues.packet[1], queues.packet[2], queues.packet[3],
        queues.debugRead, queues.debugWrite, queues.debugHeader,
        queues.version, queues.first, queues.stride, queues.queues, queues.active,
        queues.command[0], queues.command[1], queues.command[2], queues.command[3], queues.command[4],
        queues.command[5], queues.command[6]);
    __atomic_store_n(&padA750HfiReady, 1, __ATOMIC_RELEASE);
    unsigned gx = 0;
    if (stage == AdrenoHfiStageComplete &&
        PE_parse_boot_argn("opd2404-a750-gx", &gx, sizeof(gx)) && gx == 1)
        padStartA750Gx();
}
#endif
