// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 (SM8650) speaker audio driver:
//   - Apps SMMU bypass for audio streams 0x1001, 0x1081, 0x1061
//   - Physically contiguous <4 GiB DMA buffer (128 KiB: 8 x 16 KiB slots for 8ch x 32-bit x 480 frames)
//   - SM8650 TLMM pins: QUP I2C Hub SE4 (gpio72/73), SE7 (gpio78/79), Secondary TDM (gpio121..124)
//   - SM8650 GCC clocks for QUP I2C Hub (0x52008 bits 7,8,14,17; RCG 0x17078/0x170cc @ 19.2 MHz)
//   - QUP I2C Hub GENI engines 0x00990000 & 0x0099c000 @ 400 kHz -> 6x Awinic AW88261 (PID 0x2113)
//   - AudioReach Secondary TDM sink (0x0700100E, 8 slots x 32-bit @ 48 kHz) over PadPmicGlink adsp_apps channel
//   - Publishes ShengAudio IOKit service for the macOS CoreAudio HAL plug-in
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <string.h>
#include "PadPlatformLock.h"
#include "PadQupSerialVote.h"
extern "C" {
#include "ShengGpr.h"
#include "GeniI2c.h"
#include "SmmuBypass.h"
#include "ShengAudioAbi.h"
#include "PadAudioReach.h"
#include "PadAw882xx.h"
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" void opd2404_audio_service_static_init(void) __asm__("__GLOBAL__sub_I_PadAudioService.cpp");
extern "C" void opd2404_audio_service_start(void);
extern "C" volatile int32_t opd2404_audio_service_stats[8];
extern "C" volatile uint64_t opd2404_audio_clock_stats[4];

typedef void (*Opd2404AdspRxFn)(void *ctx, const uint8_t *data, uint32_t length);
extern "C" void opd2404_adsp_audio_attach(Opd2404AdspRxFn rx, void *ctx) __attribute__((weak_import));
extern "C" void opd2404_adsp_audio_set_active(bool active) __attribute__((weak_import));
extern "C" bool opd2404_adsp_audio_is_ready(void) __attribute__((weak_import));
extern "C" int opd2404_adsp_audio_send(const void *data, uint32_t length) __attribute__((weak_import));

namespace {
constexpr uint32_t kPort = 0x2001u;
constexpr uint32_t kRate = SHENG_AUDIO_RATE;
constexpr uint32_t kOutChannels = SHENG_AUDIO_OUT_CHANNELS;
constexpr uint32_t kTdmChannels = 8u;
constexpr uint32_t kPeriodFrames = SHENG_AUDIO_PERIOD_FRAMES;             // 480 frames (10 ms)
constexpr uint32_t kTdmPeriodBytes = kPeriodFrames * kTdmChannels * 4u;   // 15360 bytes
constexpr uint32_t kSlotStride = 16384u;                                  // 16 KiB per slot
constexpr uint32_t kSlots = 8u;
constexpr uint32_t kBufferBytes = kSlots * kSlotStride;                   // 128 KiB
constexpr uint32_t kRingFrames = SHENG_AUDIO_RING_FRAMES;
constexpr uint32_t kInFlight = 4u;
constexpr uint32_t kLeadFrames = 30u * kPeriodFrames;                     // 300 ms
constexpr uint32_t kKeepMs = 5000u;
constexpr uint32_t kMsgRing = 32u;
constexpr uint32_t kMsgMax = 128u;

// SM8650 (OPD2404) physical hardware bases from stock FDT & gcc-sm8650.c
constexpr uint64_t kGcc = 0x00100000ULL;
constexpr uint64_t kTlmm = 0x0f100000ULL; // pinctrl@f000000 + REG_BASE 0x100000
constexpr uint64_t kSmmu = 0x15000000ULL;
constexpr uint64_t kSmmuSize = 0x00100000ULL;
constexpr uint64_t kSe[2] = { 0x00990000ULL, 0x0099c000ULL }; // qupv3_hub_i2c4 (L), qupv3_hub_i2c7 (R)
constexpr uint64_t kSeSize = 0x4000ULL;

// GCC SM8650 QUP I2C Hub clock registers (gcc-sm8650.c)
constexpr uint32_t kGccVoteOff = 0x52008u;
constexpr uint32_t kGccVoteBits = (1u << 7) | (1u << 8) | (1u << 14) | (1u << 17);
constexpr uint32_t kGccRcg[2] = { 0x17078u, 0x170ccu };
constexpr uint32_t kGccHalts[4] = { 0x23000u, 0x23004u, 0x17074u, 0x170c8u };

// GENI I2C Hub 400 kHz timing from stock i2c-msm-geni.ko geni_i2c_hub_clk_map
constexpr uint32_t kHubClkCfg = (2u << 4) | 1u;                                // 0x21
constexpr uint32_t kHubSclCounters = (7u << 20) | (10u << 10) | 24u;           // 0x00702818

constexpr uint16_t kAudioStreams[3] = { 0x1001u, 0x1081u, 0x1061u };

const int16_t kSine[64] = {
    0, 3212, 6393, 9512, 12539, 15446, 18204, 20787, 23170, 25329, 27245, 28898, 30273, 31356, 32137, 32609,
    32767, 32609, 32137, 31356, 30273, 28898, 27245, 25329, 23170, 20787, 18204, 15446, 12539, 9512, 6393, 3212,
    0, -3212, -6393, -9512, -12539, -15446, -18204, -20787, -23170, -25329, -27245, -28898, -30273, -31356, -32137, -32609,
    -32767, -32609, -32137, -31356, -30273, -28898, -27245, -25329, -23170, -20787, -18204, -15446, -12539, -9512, -6393, -3212
};

struct Region {
    OSSharedPtr<IOMemoryMap> keep;
    uintptr_t va = 0;
};

bool mapRegion(uint64_t phys, uint64_t length, Region &region, IOOptionBits cache = kIOMapInhibitCache)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, length);
    if (!memory) return false;
    region.keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | cache), OSNoRetain);
    memory->release();
    region.va = region.keep ? static_cast<uintptr_t>(region.keep->getVirtualAddress()) : 0;
    return region.va != 0;
}

inline uint32_t rd32(uintptr_t base, uint32_t reg) { return *reinterpret_cast<volatile uint32_t *>(base + reg); }
inline void wr32(uintptr_t base, uint32_t reg, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

void cacheClean(const void *p, size_t len)
{
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15u);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1), end = reinterpret_cast<uintptr_t>(p) + len;
         a < end; a += line) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t ioRd(void *ctx, uint32_t reg) { return rd32(reinterpret_cast<uintptr_t>(ctx), reg); }
void ioWr(void *ctx, uint32_t reg, uint32_t value)
{
    // Polling mode: keep GENI_SE_M_IRQ_EN masked so we never assert an unclaimed SPI line.
    if (reg == GENI_SE_IRQ_EN) value &= ~GENI_SE_M_IRQ_EN;
    wr32(reinterpret_cast<uintptr_t>(ctx), reg, value);
}

uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

struct AudioState {
    Region gcc17, gcc23, gccVote, smmu, se[2];
    Region pins[8];
    unsigned pinCount = 0;
    GeniI2c bus[2]{};

    Region lowBuf;
    uint8_t *bufferVa = nullptr;
    uint64_t bufferPa = 0;
    uint64_t dspAddr = 0;

    OSSharedPtr<IOBufferMemoryDescriptor> control, outRing, inRing;
    ShengAudioControl *ctl = nullptr;
    int16_t *out = nullptr;
    int16_t *in = nullptr;

    IOLock *lock = nullptr;
    IOSimpleLock *ringLock = nullptr;
    struct { uint32_t length; uint8_t data[kMsgMax]; } ring[kMsgRing]{};
    uint32_t ringHead = 0, ringCount = 0;

    uint32_t token = 100, handle = 0;
    uint32_t toneMs = 0, attenDb = 24;
    volatile uint32_t want = 0;
    volatile uint32_t serving = 0;
    bool running = false, tone = false, statusRead = false;
    uint64_t next = 0, done = 0, first = 0, stopAsked = 0;
    uint32_t inFlight = 0;
    int64_t baseLead = 0;

    // Telemetry
    volatile int32_t stage = 0;
    volatile int32_t lastStatus = 0;
    volatile uint32_t answers = 0;
    volatile uint32_t lastOpcode = 0;
    volatile uint32_t smmuMask = 0;
    volatile uint32_t busCfg[2]{};
    volatile uint32_t i2cFail = 0;
    volatile uint32_t ampsFound = 0;
    volatile uint32_t ampsLocked = 0;
    volatile uint16_t ampIds[PAD_AW_AMPS]{};
    volatile uint16_t ampSysst[PAD_AW_AMPS]{};
    volatile uint32_t sentPeriods = 0;
    volatile uint32_t donePeriods = 0;
    volatile uint32_t starts = 0;
    volatile uint32_t stops = 0;
    volatile uint32_t resyncs = 0;
    volatile uint32_t bootMs = 0;
    volatile uint32_t peakOut = 0;
};

AudioState gAudio;
unsigned gStarted = 0;

void setStage(int32_t s) { __atomic_store_n(&gAudio.stage, s, __ATOMIC_RELEASE); }

void dspReceive(void *, const uint8_t *data, uint32_t length)
{
    IOSimpleLockLock(gAudio.ringLock);
    if (gAudio.ringCount < kMsgRing) {
        auto &slot = gAudio.ring[(gAudio.ringHead + gAudio.ringCount) % kMsgRing];
        slot.length = length < kMsgMax ? length : kMsgMax;
        memcpy(slot.data, data, slot.length);
        gAudio.ringCount++;
    }
    IOSimpleLockUnlock(gAudio.ringLock);
    IOLockWakeup(gAudio.lock, &gAudio.ringCount, false);
}

bool nextAnswer(PadArAnswer &a, uint32_t ms)
{
    const uint64_t end = nowMs() + ms;
    for (;;) {
        uint8_t data[kMsgMax];
        uint32_t length = 0;
        IOSimpleLockLock(gAudio.ringLock);
        if (gAudio.ringCount) {
            auto &slot = gAudio.ring[gAudio.ringHead];
            length = slot.length;
            memcpy(data, slot.data, length);
            gAudio.ringHead = (gAudio.ringHead + 1u) % kMsgRing;
            gAudio.ringCount--;
        }
        IOSimpleLockUnlock(gAudio.ringLock);
        if (length) {
            if (pad_ar_parse(data, length, &a) == PadArBad) continue;
            gAudio.answers = gAudio.answers + 1;
            gAudio.lastOpcode = a.opcode;
            return true;
        }
        const uint64_t now = nowMs();
        if (now >= end) return false;
        uint64_t deadline = 0;
        clock_interval_to_deadline(static_cast<uint32_t>(end - now), kMillisecondScale, &deadline);
        IOLockLock(gAudio.lock);
        if (!gAudio.ringCount) IOLockSleepDeadline(gAudio.lock, &gAudio.ringCount, deadline, THREAD_UNINT);
        IOLockUnlock(gAudio.lock);
    }
}

bool sendPacket(const uint8_t *packet, uint32_t length)
{
    return length && opd2404_adsp_audio_send && opd2404_adsp_audio_send(packet, length) == 0;
}

void handleAnswer(const PadArAnswer &a);

bool runCommand(uint32_t length, const uint8_t *packet, uint32_t opcode)
{
    if (!sendPacket(packet, length)) return false;
    PadArAnswer a{};
    const uint64_t end = nowMs() + 2500;
    while (nowMs() < end) {
        if (!nextAnswer(a, 2500)) break;
        if (a.opcode == PAD_AR_OP_MEM_MAP_DONE && opcode == PAD_AR_OP_MEM_MAP) {
            gAudio.handle = a.handle;
            return true;
        }
        if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == opcode) {
            gAudio.lastStatus = static_cast<int32_t>(a.status);
            return a.status == 0;
        }
        if (gAudio.serving && a.opcode == PAD_AR_OP_WRITE_DONE) {
            handleAnswer(a);
        }
    }
    gAudio.lastStatus = -60;
    return false;
}

// GENI I2C Hub 16-bit big-endian register helpers for AW88261
int geniPollTransfer(GeniI2c &g)
{
    for (int stageLeft = 3; stageLeft > 0; --stageLeft) {
        for (unsigned i = 0; i < 500; ++i) {
            const int r = geni_i2c_poll(&g);
            if (r == GeniDone) return 0;
            if (r == GeniFailed) { gAudio.i2cFail = gAudio.i2cFail + 1; return -1; }
            IODelay(20);
        }
        const int r = geni_i2c_timeout(&g);
        if (r != GeniPending) break;
    }
    gAudio.i2cFail = gAudio.i2cFail + 1;
    return -2;
}

int awRead16(void *, uint8_t bus, uint8_t addr, uint8_t reg, uint16_t *out)
{
    if (bus >= 2 || !out) return -1;
    GeniI2c &g = gAudio.bus[bus];
    g.address = addr;
    if (geni_i2c_start_read_bytes(&g, &reg, 1, 2) != 0) return -2;
    if (geniPollTransfer(g) != 0) return -3;
    const uint8_t hi = static_cast<uint8_t>(g.rx & 0xffu);
    const uint8_t lo = static_cast<uint8_t>((g.rx >> 8) & 0xffu);
    *out = static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8) | lo);
    return 0;
}

int awWrite16(void *, uint8_t bus, uint8_t addr, uint8_t reg, uint16_t val)
{
    if (bus >= 2) return -1;
    GeniI2c &g = gAudio.bus[bus];
    g.address = addr;
    const uint8_t bytes[3] = { reg, static_cast<uint8_t>(val >> 8), static_cast<uint8_t>(val & 0xffu) };
    if (geni_i2c_start_write_bytes(&g, bytes, 3) != 0) return -2;
    return geniPollTransfer(g);
}

void awSleepMs(void *, uint32_t ms) { IOSleep(ms); }

const PadAwIo kAwIo = { nullptr, awRead16, awWrite16, awSleepMs };

bool setupBuffer()
{
    // OPD2404 MemoryMapLib.c reserves 0xA8000000..0xB8000000 (256 MiB) as UEFI "Kernel" (never
    // adopted by XNU and idle after ExitBootServices). Use 128 KiB at 0xB7000000 (<4 GiB HLOS DDR)
    // mapped write-combined (normal non-cacheable) for the ADSP 32-bit IOVA period buffers.
    uint64_t pa = 0xB7000000ULL;
    PE_parse_boot_argn("audio-pa", &pa, sizeof(pa));
    if ((pa & 0x3fffULL) || pa + kBufferBytes > 0x100000000ULL) return false;
    if (!mapRegion(pa, kBufferBytes, gAudio.lowBuf, kIOMapWriteCombineCache)) return false;
    gAudio.bufferPa = pa;
    gAudio.dspAddr = pa | (1ULL << 32); // stream index 1 (0x1001 & 0xf)
    gAudio.bufferVa = reinterpret_cast<uint8_t *>(gAudio.lowBuf.va);
    memset(gAudio.bufferVa, 0, kBufferBytes);
    cacheClean(gAudio.bufferVa, kBufferBytes);
    return true;
}

bool setupShared()
{
    const IOOptionBits shared = static_cast<IOOptionBits>(kIODirectionInOut) |
                                static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    gAudio.control = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, 4096, 4096), OSNoRetain);
    gAudio.outRing = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, kRingFrames * kOutChannels * 2u, 4096), OSNoRetain);
    gAudio.inRing = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, kRingFrames * SHENG_AUDIO_IN_CHANNELS * 2u, 4096), OSNoRetain);
    if (!gAudio.control || !gAudio.outRing || !gAudio.inRing) return false;
    gAudio.ctl = static_cast<ShengAudioControl *>(gAudio.control->getBytesNoCopy());
    gAudio.out = static_cast<int16_t *>(gAudio.outRing->getBytesNoCopy());
    gAudio.in = static_cast<int16_t *>(gAudio.inRing->getBytesNoCopy());
    memset(gAudio.ctl, 0, 4096);
    memset(gAudio.out, 0, kRingFrames * kOutChannels * 2u);
    memset(gAudio.in, 0, kRingFrames * SHENG_AUDIO_IN_CHANNELS * 2u);

    mach_timebase_info_data_t tb{};
    clock_timebase_info(&tb);
    const uint64_t timerHz = (tb.numer && tb.denom) ? (1000000000ULL * tb.denom) / tb.numer : 19200000ULL;
    ShengAudioControl *c = gAudio.ctl;
    c->rate = kRate;
    c->out_channels = kOutChannels;
    c->in_channels = SHENG_AUDIO_IN_CHANNELS;
    c->period_frames = kPeriodFrames;
    c->ring_frames = kRingFrames;
    c->lead_frames = kLeadFrames;
    // timerHz << 32 fits in uint64_t up to 4 GHz; for 19.2 MHz / 48 kHz this is exact (400 << 32).
    c->ticks_per_frame_q32 = (timerHz << 32) / kRate;
    c->out_anchor_host = mach_absolute_time();
    c->in_anchor_host = c->out_anchor_host;
    c->version = SHENG_AUDIO_VERSION;
    __atomic_store_n(&c->magic, SHENG_AUDIO_MAGIC, __ATOMIC_RELEASE);
    return true;
}

bool setupSmmu()
{
    if (!mapRegion(kSmmu, kSmmuSize, gAudio.smmu)) return false;
    PadPlatformGuard guard(PadPlatformResource::AppsSmmu);
    if (!guard) return false;
    const uintptr_t base = gAudio.smmu.va;
    const uint32_t idr0 = rd32(base, 0x20);
    const uint32_t idr1 = rd32(base, 0x24);
    const uint32_t idr2 = rd32(base, 0x28);
    const unsigned count = (idr0 & 255u) > 128u ? 128u : (idr0 & 255u);
    const unsigned banks = idr1 & 255u;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || (idr1 >> 31) ||
        !count || banks < 2 || banks > 128 || (pages + banks) * 4096u > kSmmuSize) {
        gAudio.smmuMask = 0x010000u;
        return false;
    }

    // Track which context banks are already referenced by valid SMRs.
    bool usedBank[128]{};
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t smr = rd32(base, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        const uint32_t s2cr = rd32(base, 0xc00u + 4u * i);
        if (((s2cr >> 16) & 3u) == 0 && (s2cr & 255u) < banks) usedBank[s2cr & 255u] = true;
    }

    // Pick a free context bank (searching downward from banks - 2 so we never collide with
    // Wi-Fi on banks - 1 or Iris33/DPU at the low end) and program it for S1-bypass / S2-bypass.
    unsigned bank = banks;
    for (int b = static_cast<int>(banks) - 2; b >= 1; --b) {
        const unsigned ub = static_cast<unsigned>(b);
        if (usedBank[ub]) continue;
        const uint32_t cb = (pages + ub) * 4096u;
        const uint32_t sctlr = rd32(base, cb);
        const uint32_t cbar = rd32(base, 0x1000u + 4u * ub);
        const uint32_t cba2r = rd32(base, 0x1800u + 4u * ub);
        if (!(sctlr & 1u) && cbar == 0 && cba2r == 0) {
            bank = ub;
            break;
        }
    }
    if (bank >= banks) {
        gAudio.smmuMask = 0x020000u;
        return false;
    }

    const uint32_t cb = (pages + bank) * 4096u;
    wr32(base, cb, 0u);
    wr32(base, 0x1800u + 4u * bank, 1u);       // CBA2R.VA64 = 1
    wr32(base, 0x1000u + 4u * bank, 0x10000u); // CBAR.TYPE = S1_TRANS_S2_BYPASS
    if (rd32(base, cb) != 0u || rd32(base, 0x1800u + 4u * bank) != 1u ||
        rd32(base, 0x1000u + 4u * bank) != 0x10000u) {
        gAudio.smmuMask = 0x030000u | (bank << 8);
        return false;
    }

    uint32_t mask = 0;
    for (unsigned s = 0; s < 3; ++s) {
        const uint16_t sid = kAudioStreams[s];
        unsigned freeSlot = count;
        bool conflict = false, reused = false;
        for (unsigned i = 0; i < count; ++i) {
            const uint32_t smr = rd32(base, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (freeSlot == count) freeSlot = i;
                continue;
            }
            const uint32_t smrMask = (smr >> 16) & 0x7fffu;
            if (((smr ^ sid) & 0x7fffu & ~smrMask) == 0) {
                const uint32_t s2cr = rd32(base, 0xc00u + 4u * i);
                if (!smrMask && ((s2cr >> 16) & 3u) == 0 && (s2cr & 255u) == bank) {
                    reused = true;
                } else {
                    conflict = true;
                }
                break;
            }
        }
        if (conflict || (!reused && freeSlot >= count)) {
            gAudio.smmuMask = ((conflict ? 4u : 5u) << 16) | (bank << 8) | mask;
            continue;
        }
        if (!reused) {
            wr32(base, 0xc00u + 4u * freeSlot, bank);
            if (rd32(base, 0xc00u + 4u * freeSlot) != bank) continue;
            wr32(base, 0x800u + 4u * freeSlot, 0x80000000u | sid);
            if (rd32(base, 0x800u + 4u * freeSlot) != (0x80000000u | sid)) continue;
        }
        mask |= (1u << s);
    }
    gAudio.smmuMask = (bank << 8) | mask;
    return (mask & 1u) != 0;
}

bool setupPins()
{
    auto mapPin = [](unsigned gpio) -> uintptr_t {
        if (gAudio.pinCount >= 8 || !mapRegion(kTlmm + static_cast<uint64_t>(gpio) * 0x1000ULL, 0x1000, gAudio.pins[gAudio.pinCount]))
            return 0;
        return gAudio.pins[gAudio.pinCount++].va;
    };
    // QUP I2C Hub SE4 (gpio72/73) and SE7 (gpio78/79): func 1, 2 mA, pull-up (bits: pull=3, mux=1<<2, drv=0<<6)
    const unsigned i2cPins[4] = { 72, 73, 78, 79 };
    for (unsigned pin : i2cPins) {
        uintptr_t p = mapPin(pin);
        if (!p) return false;
        wr32(p, 0, (1u << 2) | 3u);
    }
    // Secondary TDM (gpio121..124): func 1, 6 mA (drv=2<<6); gpio124 has pull-down (pull=1)
    const unsigned tdmPins[4] = { 121, 122, 123, 124 };
    for (unsigned pin : tdmPins) {
        uintptr_t p = mapPin(pin);
        if (!p) return false;
        const uint32_t pull = (pin == 124) ? 1u : 0u;
        wr32(p, 0, (1u << 2) | (2u << 6) | pull);
    }
    return true;
}

bool setupClocks()
{
    if (!mapRegion(kGcc + 0x17000ULL, 0x1000, gAudio.gcc17) ||
        !mapRegion(kGcc + 0x23000ULL, 0x1000, gAudio.gcc23) ||
        !mapRegion(kGcc + 0x52000ULL, 0x1000, gAudio.gccVote))
        return false;

    // Configure SE4 and SE7 RCGs to 19.2 MHz BI_TCXO (parent 0, hid_div 0)
    for (uint32_t rcg : kGccRcg) {
        const uint32_t off = rcg & 0xfffu;
        wr32(gAudio.gcc17.va, off + 4u, 0u);
        wr32(gAudio.gcc17.va, off, rd32(gAudio.gcc17.va, off) | 1u);
        for (unsigned i = 0; i < 1000 && (rd32(gAudio.gcc17.va, off) & 1u); ++i) IODelay(5);
    }

    // Vote AHB, Core, SE4, SE7 clocks under the shared board QUP clock vote lock
    auto *voteReg = reinterpret_cast<volatile uint32_t *>(gAudio.gccVote.va + (kGccVoteOff & 0xfffu));
    if (padUpdateQupSerialVotes(voteReg, kGccVoteBits, kGccVoteBits) == UINT32_MAX) return false;

    bool ok = false;
    for (unsigned i = 0; i < 2000 && !ok; ++i) {
        ok = true;
        for (uint32_t reg : kGccHalts) {
            const uintptr_t page = ((reg >> 12) == 0x23u) ? gAudio.gcc23.va : gAudio.gcc17.va;
            const uint32_t v = rd32(page, reg & 0xfffu);
            if ((v & (1u << 31)) && !(v & 2u)) ok = false;
        }
        if (!ok) IODelay(10);
    }
    return ok;
}

bool setupBus(unsigned b)
{
    if (!mapRegion(kSe[b], kSeSize, gAudio.se[b])) return false;
    const uintptr_t se = gAudio.se[b].va;
    const uint32_t proto = (rd32(se, GENI_FW_REVISION) >> 8) & 0xffu;
    gAudio.busCfg[b] = (proto << 24) | (rd32(se, GENI_CLK_CFG) & 0xffffffu);
    if (proto != GENI_PROTO_I2C) return false;

    // QUP I2C Hub RTL-based SE setup (from stock i2c-msm-geni.ko geni_se_init + geni_i2c_prepare):
    // Enable SE clock gating/outputs, keep external IRQ line masked, and program 400 kHz hub timing.
    wr32(se, 0x28u, rd32(se, 0x28u) | 0x7fu);   // GENI_CGC_CTRL
    wr32(se, 0xe30u, rd32(se, 0xe30u) | 0xfu);  // SE_DMA_GENERAL_CFG
    wr32(se, 0x24u, 0x7fu);                     // GENI_OUTPUT_CTRL
    wr32(se, 0x20u, 1u);                        // GENI_FORCE_DEFAULT_REG
    wr32(se, 0xe18u, 0u);                       // SE_GSI_EVENT_EN
    wr32(se, GENI_SE_IRQ_EN, rd32(se, GENI_SE_IRQ_EN) & ~GENI_SE_M_IRQ_EN);
    wr32(se, GENI_CLK_CFG, kHubClkCfg);
    wr32(se, GENI_SCL_COUNTERS, kHubSclCounters);

    const GeniIo io = { ioRd, ioWr, reinterpret_cast<void *>(se) };
    uint32_t cfg = 0;
    if (geni_i2c_prepare(&gAudio.bus[b], &io, 0x34, &cfg) != 0) return false;
    gAudio.busCfg[b] = cfg;
    return true;
}

bool setupAmps()
{
    uint32_t found = 0;
    for (unsigned i = 0; i < PAD_AW_AMPS; ++i) {
        uint16_t id = 0;
        if (pad_aw_init_amp(&kAwIo, i, &id) == 0) {
            gAudio.ampIds[i] = id;
            found |= (1u << i);
        } else {
            gAudio.ampIds[i] = id;
        }
    }
    gAudio.ampsFound = found;
    return found != 0;
}

void powerUpAmps()
{
    uint32_t locked = 0;
    for (unsigned i = 0; i < PAD_AW_AMPS; ++i) {
        if (!(gAudio.ampsFound & (1u << i))) continue;
        uint16_t st = 0;
        if (pad_aw_power_up_amp(&kAwIo, i, &st) == 0) locked |= (1u << i);
        gAudio.ampSysst[i] = st;
    }
    gAudio.ampsLocked = locked;
}

void powerDownAmps()
{
    for (unsigned i = 0; i < PAD_AW_AMPS; ++i) {
        if (!(gAudio.ampsFound & (1u << i))) continue;
        (void)pad_aw_power_down_amp(&kAwIo, i);
    }
}

void refreshAmpStatus()
{
    uint32_t locked = 0;
    for (unsigned i = 0; i < PAD_AW_AMPS; ++i) {
        if (!(gAudio.ampsFound & (1u << i))) continue;
        uint16_t st = 0, irq = 0;
        if (pad_aw_read_status(&kAwIo, i, &st, &irq) == 0) {
            gAudio.ampSysst[i] = st;
            if ((st & PAD_AW_SYSST_PLL_MASK) == PAD_AW_SYSST_PLL_MASK) locked |= (1u << i);
        }
    }
    gAudio.ampsLocked = locked;
}

bool openGraphs()
{
    uint8_t b[GPR_MAX_PACKET];
    const PadArFormat fmt = { kRate, 32u, kTdmChannels };
    if (!runCommand(pad_ar_open_speaker_device(b, sizeof(b), kPort, ++gAudio.token), b, PAD_AR_OP_GRAPH_OPEN)) { setStage(-54); return false; }
    if (!runCommand(pad_ar_config_speaker_device(b, sizeof(b), kPort, ++gAudio.token, &fmt), b, PAD_AR_OP_SET_CFG)) { setStage(-55); return false; }
    if (!runCommand(pad_ar_open_playback_stream(b, sizeof(b), kPort, ++gAudio.token), b, PAD_AR_OP_GRAPH_OPEN)) { setStage(-56); return false; }
    if (!runCommand(pad_ar_config_playback_stream(b, sizeof(b), kPort, ++gAudio.token, &fmt), b, PAD_AR_OP_SET_CFG)) { setStage(-57); return false; }
    if (!runCommand(pad_ar_config_playback_shmem(b, sizeof(b), kPort, ++gAudio.token, &fmt), b, PAD_AR_OP_SET_CFG)) { setStage(-58); return false; }
    if (!runCommand(pad_ar_map(b, sizeof(b), kPort, ++gAudio.token, gAudio.dspAddr, kBufferBytes), b, PAD_AR_OP_MEM_MAP)) { setStage(-53); return false; }
    return true;
}

bool graphLifecycle(uint32_t opcode)
{
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t first = (opcode == PAD_AR_OP_GRAPH_STOP) ? PAD_AR_SG_PLAY : PAD_AR_SG_SPEAKER;
    const uint32_t second = (first == PAD_AR_SG_PLAY) ? PAD_AR_SG_SPEAKER : PAD_AR_SG_PLAY;
    const bool a = runCommand(pad_ar_graph_command(b, sizeof(b), kPort, ++gAudio.token, opcode, first), b, opcode);
    const bool c = runCommand(pad_ar_graph_command(b, sizeof(b), kPort, ++gAudio.token, opcode, second), b, opcode);
    return a && c;
}

uint64_t framesNow()
{
    const uint64_t now = mach_absolute_time();
    const uint64_t anchor = gAudio.ctl->out_anchor_host;
    if (now <= anchor) return 0;
    const uint64_t dt = now - anchor;
    const uint64_t q32 = gAudio.ctl->ticks_per_frame_q32;
    if ((q32 & 0xffffffffULL) == 0 && (q32 >> 32) != 0) {
        return dt / (q32 >> 32);
    }
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(dt, &ns);
    return (ns / 1000000ULL) * (kRate / 1000ULL) + ((ns % 1000000ULL) * (kRate / 1000ULL)) / 1000000ULL;
}

void syncPlayback()
{
    const uint64_t now = framesNow();
    const uint64_t played = gAudio.done - gAudio.first;
    const int64_t lead = static_cast<int64_t>(gAudio.next * kPeriodFrames) - static_cast<int64_t>(now);
    if (played < 2u * kInFlight) return;
    if (played == 2u * kInFlight) {
        gAudio.baseLead = lead;
        const int64_t want = lead + 2 * static_cast<int64_t>(kPeriodFrames);
        gAudio.ctl->lead_frames = static_cast<uint32_t>(want < static_cast<int64_t>(kLeadFrames) ? kLeadFrames : (want > 24000 ? 24000 : want));
        return;
    }
    const int64_t drift = lead - gAudio.baseLead;
    constexpr int64_t kDriftLimit = 3 * static_cast<int64_t>(kPeriodFrames);
    if (drift > kDriftLimit || drift < -kDriftLimit) {
        gAudio.next = static_cast<uint64_t>(static_cast<int64_t>(now) + gAudio.baseLead + static_cast<int64_t>(kPeriodFrames / 2)) / kPeriodFrames;
        gAudio.resyncs = gAudio.resyncs + 1;
    }
}

// Expands 480 stereo S16 frames from the shared ring into 8-slot S32 TDM frames:
//   Left  -> slots 0 (L-Top), 2 (L-Bot), 6 (L-High)
//   Right -> slots 1 (R-Top), 3 (R-Bot), 5 (R-High)
//   Slots 4, 7 -> 0
bool submitPeriod(uint64_t n)
{
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t slot = static_cast<uint32_t>(n % kSlots);
    int32_t *dst = reinterpret_cast<int32_t *>(gAudio.bufferVa + slot * kSlotStride);
    const uint32_t at = static_cast<uint32_t>((n * kPeriodFrames) % kRingFrames);
    int32_t peak = 0;

    for (uint32_t i = 0; i < kPeriodFrames; ++i) {
        const uint32_t idx = (at + i) % kRingFrames;
        const int16_t l16 = gAudio.out[2u * idx];
        const int16_t r16 = gAudio.out[2u * idx + 1u];
        if (!gAudio.tone) {
            gAudio.out[2u * idx] = 0;
            gAudio.out[2u * idx + 1u] = 0;
            const int32_t al = l16 < 0 ? -l16 : l16;
            const int32_t ar = r16 < 0 ? -r16 : r16;
            if (al > peak) peak = al;
            if (ar > peak) peak = ar;
        }
        const int32_t l32 = static_cast<int32_t>(l16) << 16;
        const int32_t r32 = static_cast<int32_t>(r16) << 16;
        int32_t *f = dst + i * kTdmChannels;
        f[0] = l32;
        f[1] = r32;
        f[2] = l32;
        f[3] = r32;
        f[4] = 0;
        f[5] = r32;
        f[6] = l32;
        f[7] = 0;
    }

    if (!gAudio.tone) {
        if (static_cast<uint32_t>(peak) > gAudio.peakOut) gAudio.peakOut = static_cast<uint32_t>(peak);
        uint64_t recent = 0;
        nanoseconds_to_absolutetime(100000000ULL, &recent);
        if ((gAudio.want & ShengAudioOutputRunning) &&
            mach_absolute_time() - gAudio.ctl->out_written_host < recent &&
            gAudio.ctl->out_written < (n + 1) * kPeriodFrames) {
            gAudio.ctl->out_late = gAudio.ctl->out_late + 1;
        }
    }

    cacheClean(dst, kTdmPeriodBytes);
    if (!sendPacket(b, pad_ar_write(b, sizeof(b), kPort, static_cast<uint32_t>(n),
                                    gAudio.dspAddr + slot * kSlotStride, gAudio.handle, kTdmPeriodBytes)))
        return false;
    gAudio.sentPeriods = gAudio.sentPeriods + 1;
    gAudio.inFlight++;
    return true;
}

void startOutput()
{
    if (gAudio.running) return;
    if (opd2404_adsp_audio_set_active) opd2404_adsp_audio_set_active(true);

    // Prepare & start AudioReach TDM graphs first so LPAIF Secondary TDM BCLK/WS are live for AW88261 PLL lock!
    if (!graphLifecycle(PAD_AR_OP_GRAPH_PREPARE) || !graphLifecycle(PAD_AR_OP_GRAPH_START)) {
        if (opd2404_adsp_audio_set_active) opd2404_adsp_audio_set_active(false);
        return;
    }
    IOSleep(5);
    powerUpAmps();

    ShengAudioControl *c = gAudio.ctl;
    if (!gAudio.tone) memset(gAudio.out, 0, kRingFrames * kOutChannels * 2u);
    gAudio.next = gAudio.done = gAudio.first = (framesNow() + kPeriodFrames - 1u) / kPeriodFrames;
    c->out_frames = 0;
    gAudio.inFlight = 0;
    gAudio.statusRead = false;
    gAudio.running = true;
    while (gAudio.inFlight < kInFlight && submitPeriod(gAudio.next)) gAudio.next++;
    __atomic_or_fetch(&c->state, ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
    gAudio.starts = gAudio.starts + 1;
}

void stopOutput()
{
    if (!gAudio.running) return;
    gAudio.running = false;
    powerDownAmps();
    graphLifecycle(PAD_AR_OP_GRAPH_STOP);
    __atomic_and_fetch(&gAudio.ctl->state, ~ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
    gAudio.stops = gAudio.stops + 1;
    if (opd2404_adsp_audio_set_active) opd2404_adsp_audio_set_active(false);
}

void handleAnswer(const PadArAnswer &a)
{
    if (a.opcode == PAD_AR_OP_WRITE_DONE) {
        gAudio.donePeriods = gAudio.donePeriods + 1;
        if (a.status) gAudio.lastStatus = static_cast<int32_t>(a.status);
        if (gAudio.inFlight) gAudio.inFlight--;
        gAudio.done++;
        gAudio.ctl->out_frames = (gAudio.done - gAudio.first) * kPeriodFrames;
        if (gAudio.running) {
            if (!gAudio.tone) syncPlayback();
            while (gAudio.inFlight < kInFlight && submitPeriod(gAudio.next)) gAudio.next++;
            if (!gAudio.statusRead && gAudio.done - gAudio.first == 10) {
                refreshAmpStatus();
                gAudio.statusRead = true;
            }
        }
    } else if (a.opcode == GPR_OP_BASIC_RESULT && a.status) {
        gAudio.lastStatus = static_cast<int32_t>(a.status);
    }
}

void serveLoop(uint32_t ms)
{
    const uint64_t end = ms ? nowMs() + ms : 0;
    for (;;) {
        const uint32_t want = __atomic_load_n(&gAudio.want, __ATOMIC_ACQUIRE);
        if (!ms) {
            if (want & ShengAudioOutputRunning) {
                gAudio.stopAsked = 0;
                if (!gAudio.running) startOutput();
            } else if (gAudio.running && !gAudio.stopAsked) {
                gAudio.stopAsked = nowMs();
            } else if (gAudio.running && nowMs() - gAudio.stopAsked >= kKeepMs) {
                gAudio.stopAsked = 0;
                stopOutput();
            }
        }
        PadArAnswer a{};
        if (nextAnswer(a, gAudio.running ? 50 : 500)) handleAnswer(a);
        if (end && nowMs() >= end) return;
    }
}

void playStartupTone()
{
    const unsigned shift = gAudio.attenDb / 6u > 15u ? 15u : gAudio.attenDb / 6u;
    for (uint32_t i = 0; i < kRingFrames; ++i) {
        const int16_t s = static_cast<int16_t>(kSine[i % 64u] >> shift);
        gAudio.out[2u * i] = s;
        gAudio.out[2u * i + 1u] = s;
    }
    gAudio.tone = true;
    startOutput();
    serveLoop(gAudio.toneMs);
    memset(gAudio.out, 0, kRingFrames * kOutChannels * 2u);
    serveLoop(80);
    stopOutput();
    gAudio.tone = false;
    memset(gAudio.out, 0, kRingFrames * kOutChannels * 2u);
}

bool publishService()
{
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    opd2404_audio_service_static_init();
    if (OSMetaClass::postModLoad(handle)) return false;
    opd2404_audio_service_start();
    return opd2404_audio_service_stats[0] == 1;
}

void audioThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "opd2404-audio");
    const uint64_t start = nowMs();

    setStage(10);
    if (!setupBuffer() || !setupShared()) { setStage(-10); return; }
    if (!setupSmmu()) { setStage(-11); return; }

    setStage(20);
    if (!setupPins()) { setStage(-20); return; }

    setStage(30);
    if (!setupClocks()) { setStage(-30); return; }
    if (!setupBus(0) || !setupBus(1)) { setStage(-31); return; }

    setStage(40);
    if (!setupAmps()) { setStage(-40); return; }

    setStage(50);
    if (!opd2404_adsp_audio_attach || !opd2404_adsp_audio_is_ready || !opd2404_adsp_audio_send) {
        setStage(-50);
        return;
    }
    opd2404_adsp_audio_attach(dspReceive, nullptr);
    const uint64_t waitEnd = nowMs() + 60000ULL;
    while (!opd2404_adsp_audio_is_ready()) {
        if (nowMs() >= waitEnd) { setStage(-51); return; }
        IOSleep(50);
    }
    setStage(52);
    if (opd2404_adsp_audio_set_active) opd2404_adsp_audio_set_active(true);
    if (!openGraphs()) {
        if (opd2404_adsp_audio_set_active) opd2404_adsp_audio_set_active(false);
        return;
    }
    if (opd2404_adsp_audio_set_active) opd2404_adsp_audio_set_active(false);

    setStage(56);
    if (gAudio.toneMs) playStartupTone();

    if (!publishService()) { setStage(-58); return; }
    __atomic_or_fetch(&gAudio.ctl->state, ShengAudioOutputReady, __ATOMIC_RELEASE);
    __atomic_store_n(&gAudio.serving, 1u, __ATOMIC_RELEASE);
    gAudio.bootMs = static_cast<uint32_t>(nowMs() - start);
    setStage(60);
    serveLoop(0);
}
} // namespace

extern "C" IOBufferMemoryDescriptor *opd2404_audio_memory(uint32_t type)
{
    if (!__atomic_load_n(&gAudio.serving, __ATOMIC_ACQUIRE)) return nullptr;
    IOBufferMemoryDescriptor *m = (type == ShengAudioMemoryControl) ? gAudio.control.get() :
                                  (type == ShengAudioMemoryOutput)  ? gAudio.outRing.get() :
                                  (type == ShengAudioMemoryInput)   ? gAudio.inRing.get()  : nullptr;
    if (m) m->retain();
    return m;
}

extern "C" int opd2404_audio_request(uint32_t selector)
{
    if (!__atomic_load_n(&gAudio.serving, __ATOMIC_ACQUIRE)) return -1;
    switch (selector) {
    case ShengAudioStartOutput: __atomic_or_fetch(&gAudio.want, ShengAudioOutputRunning, __ATOMIC_ACQ_REL); break;
    case ShengAudioStopOutput:  __atomic_and_fetch(&gAudio.want, ~ShengAudioOutputRunning, __ATOMIC_ACQ_REL); break;
    case ShengAudioStartInput:
    case ShengAudioStopInput:   return 0;
    default:                    return -1;
    }
    IOLockWakeup(gAudio.lock, &gAudio.ringCount, false);
    return 0;
}

extern "C" void opd2404_audio_start(void)
{
    unsigned initial = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &initial, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    PE_parse_boot_argn("opd2404-audio-tone", &gAudio.toneMs, sizeof(gAudio.toneMs));
    PE_parse_boot_argn("opd2404-audio-atten", &gAudio.attenDb, sizeof(gAudio.attenDb));
    gAudio.lock = IOLockAlloc();
    gAudio.ringLock = IOSimpleLockAlloc();
    if (!gAudio.lock || !gAudio.ringLock) { setStage(-2); return; }
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(audioThread, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    else
        setStage(-3);
}

extern "C" unsigned opd2404_audio_driver_report(char *out, size_t room)
{
    const int32_t st = __atomic_load_n(&gAudio.stage, __ATOMIC_ACQUIRE);
    if (!st) return 0;
    const ShengAudioDiag *diag = gAudio.ctl
        ? reinterpret_cast<const ShengAudioDiag *>(reinterpret_cast<const uint8_t *>(gAudio.ctl) + SHENG_AUDIO_DIAG_OFFSET)
        : nullptr;
    const int n = snprintf(
        out, room,
        "driver: stage=%d pa=0x%llx smmu=0x%x bus0=0x%x bus1=0x%x i2c_fail=%u amps=0x%x lock=0x%x "
        "sysst=%04x,%04x,%04x,%04x,%04x,%04x handle=0x%x status=%d ans=%u sent=%u done=%u "
        "starts=%u stops=%u resync=%u peak=%u svc=%d opens=%d reqs=%d clk=%llu/%u writes=%u vol=%u boot_ms=%u\n",
        st, static_cast<unsigned long long>(gAudio.bufferPa), gAudio.smmuMask,
        gAudio.busCfg[0], gAudio.busCfg[1], gAudio.i2cFail, gAudio.ampsFound, gAudio.ampsLocked,
        gAudio.ampSysst[0], gAudio.ampSysst[1], gAudio.ampSysst[2],
        gAudio.ampSysst[3], gAudio.ampSysst[4], gAudio.ampSysst[5],
        gAudio.handle, gAudio.lastStatus, gAudio.answers, gAudio.sentPeriods, gAudio.donePeriods,
        gAudio.starts, gAudio.stops, gAudio.resyncs, gAudio.peakOut,
        opd2404_audio_service_stats[0], opd2404_audio_service_stats[1], opd2404_audio_service_stats[3],
        static_cast<unsigned long long>(opd2404_audio_clock_stats[0]),
        diag ? diag->host_clock : 0u,
        diag ? diag->writes : 0u,
        diag ? diag->volume_milli : 0u,
        gAudio.bootMs);
    return n > 0 && static_cast<size_t>(n) < room ? static_cast<unsigned>(n) : 0;
}
