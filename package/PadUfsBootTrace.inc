// SPDX-License-Identifier: BSD-2-Clause-Patent
// Optional boot trace in the diagnostic Boot image's reserved tail.
#include <stdarg.h>
#include <arm/pmap_public.h>
#include <kern/backtrace.h>
#include <sys/msgbuf.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include "PadGunyahWatchdog.h"

extern "C" struct msgbuf *msgbufp;
extern "C" volatile uint32_t native_legacy_stage __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_frame_count __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_retirement_calls __attribute__((weak_import));
extern "C" volatile uint64_t native_legacy_copy_n __attribute__((weak_import));
extern "C" volatile uint64_t native_legacy_copy_last __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_formats[10] __attribute__((weak_import));
extern "C" volatile int native_legacy_client_pid __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_swap_validation_calls __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_swap_validation_reason __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_prepare_calls __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_transfer_calls __attribute__((weak_import));
extern "C" volatile int native_legacy_transfer_status __attribute__((weak_import));
extern "C" int opd2404_timesync_interface_state __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_core_timer[8], armcpu_core_sgi[8];
extern "C" volatile uint32_t armcpu_gic_boot[8], armcpu_smp_running, armcpu_smp_requested;
extern "C" volatile uint32_t armcpu_pad_spi_ipi_config;
extern "C" volatile uint32_t armcpu_smp_step[8], armcpu_smp_fail[8];
extern "C" volatile uint32_t armcpu_cpu_init_completed;
extern "C" bool sched_is_cpu_init_completed(void);
extern "C" uint64_t opd2404_cpu_idle_mach(int) __attribute__((weak_import));
extern "C" volatile int32_t armcpu_smp_psci_rc[8];
extern "C" volatile uint64_t armcpu_ipi_sent;
extern "C" uint32_t ml_outside_memory_pages, ml_outside_memory_refused, processor_avail_count;
extern "C" uint32_t processor_avail_count_user;
extern "C" bool arm_vm_outside_range(unsigned int, pmap_paddr_t *, pmap_paddr_t *);
extern "C" unsigned int real_ncpus;
extern "C" uint64_t opd2404_shared_va_size();
extern "C" int desiredvnodes;
extern "C" long numvnodes, freevnodes, deadvnodes;
extern "C" int opd2404_watchdog_service_state;
extern "C" int opd2404_watchdog_boot_stage;
extern "C" void opd2404_start_watchdog_service();
extern "C" void opd2404_display_wait_snapshot(bool);
extern "C" bool opd2404_desktop_processes_running();
extern "C" bool opd2404_probe_desktop_processes();
extern "C" unsigned opd2404_copy_display_wait_samples(char *, size_t);
extern "C" unsigned opd2404_copy_tzinit_file_errors(char *, size_t);
extern "C" unsigned opd2404_framebuffer_mode_report(char *, size_t) __attribute__((weak_import));
extern "C" unsigned opd2404_display_geometry_report(char *, size_t) __attribute__((weak_import));
extern "C" unsigned opd2404_cpufreq_policy_report(char *, size_t) __attribute__((weak_import));
extern "C" unsigned opd2404_thermal_report(char *, size_t) __attribute__((weak_import));
extern "C" unsigned opd2404_display_power_report(char *, size_t) __attribute__((weak_import));
extern "C" int opd2404_capture_console_state(uint32_t *) __attribute__((weak_import));
extern "C" uint32_t opd2404_pack_workers[2] __attribute__((weak_import));
extern "C" uint32_t opd2404_bgra_workers[2] __attribute__((weak_import));
extern "C" bool opd2404_capture_scanout(uint16_t *, size_t, uint16_t, uint16_t *, uint32_t *) __attribute__((weak_import));
extern "C" uint32_t opd2404_panel_mode[4] __attribute__((weak_import));
extern "C" uint32_t opd2404_flip_stats[5] __attribute__((weak_import));
extern "C" uint32_t opd2404_latch_poll[2] __attribute__((weak_import));
extern "C" uint32_t opd2404_gpu_fence_wakeups[2] __attribute__((weak_import));
extern "C" uint32_t opd2404_gpu_fence_snapshots __attribute__((weak_import));
extern "C" uint64_t opd2404_fence_dispatch[3] __attribute__((weak_import));
extern "C" uint32_t opd2404_fence_gate[2] __attribute__((weak_import));
extern "C" uint32_t opd2404_scanout_clean_frames[3] __attribute__((weak_import));
extern "C" uint64_t opd2404_swap_queue[5] __attribute__((weak_import));
extern "C" uint64_t opd2404_swap_history_skipped __attribute__((weak_import));
extern "C" uint64_t opd2404_committed_swaps[3] __attribute__((weak_import));
extern "C" uint64_t opd2404_dpu_retire_stats[3] __attribute__((weak_import));
extern "C" uint64_t opd2404_dpu_recovery_stats[4] __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_ring_cap __attribute__((weak_import));
extern "C" uint64_t opd2404_cache_ranges[4] __attribute__((weak_import));
extern "C" uint64_t opd2404_read_worker[2] __attribute__((weak_import));
extern "C" uint32_t opd2404_direct_latches __attribute__((weak_import));
extern "C" uint32_t opd2404_display_cadence[11] __attribute__((weak_import));
extern "C" unsigned opd2404_display_queue_events[3] __attribute__((weak_import));
extern "C" uint64_t opd2404_present_us[2] __attribute__((weak_import));
extern "C" uint64_t opd2404_scanout_clean_bytes __attribute__((weak_import));
extern "C" uint32_t opd2404_dpu_interrupts[5] __attribute__((weak_import));
extern "C" uint32_t opd2404_vblank_stats[6] __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_direct[14] __attribute__((weak_import));
extern "C" uint32_t opd2404_source_views[4] __attribute__((weak_import));
extern "C" uint64_t opd2404_gop_flush_stats[5] __attribute__((weak_import));
extern "C" uint32_t cs_text_fixup_parsed, cs_text_fixup_applied;

#if defined(XNU_PAD_A750_GRAPHICS)
extern "C" volatile uint64_t native_adreno_import_diag[10], native_adreno_maint_kind[8][3];
extern "C" volatile uint32_t native_adreno_bo_memory[8], native_adreno_import_memory[4];
extern "C" volatile uint32_t native_adreno_import_owners[24][4];
extern "C" volatile uint32_t native_adreno_job_time[8];
#ifdef XNU_PAD_A750_SCOPED_IMPORTS
extern "C" uint64_t opd2404_scoped_maintenance[4];
#endif
#ifdef XNU_PAD_A750_BATCH_RETIRE
extern "C" uint64_t opd2404_gpu_retire_groups[2];
#endif
extern "C" volatile uint64_t native_adreno_submit_us[8];
#endif

static constexpr uint32_t kPadTraceBlocks = 256;
static constexpr uint64_t kPadTraceFirst = kPadBootLast + 1 - kPadTraceBlocks;
static constexpr uint32_t kPadPanicSector = kPadTraceBlocks - 1;
static constexpr uint32_t kPadFrameFirst = 231;
static constexpr uint32_t kPadDesktopFrameFirst = kPadFrameFirst - (kPadPanicSector - kPadFrameFirst);
static constexpr size_t kPadFrameBlockBytes = 4096 - 48;
static constexpr size_t kPadFrameBufferBytes = (kPadPanicSector - kPadFrameFirst) * 4096;
static constexpr size_t kPadFrameCapacity = (kPadPanicSector - kPadFrameFirst) * kPadFrameBlockBytes;
static constexpr uint16_t kPadFrameWidth = 256;

struct PadBootTraceSample {
    char magic[8];
    uint64_t token;
    uint32_t sequence;
    uint32_t textBytes;
    uint32_t displayStage;
    uint32_t ufsStep;
    char text[4096 - 32];
};
static_assert(sizeof(PadBootTraceSample) == 4096, "OPD2404 trace must fit one UFS sector");

struct PadBootFrameChunk {
    char magic[8];
    uint64_t token;
    uint32_t generation;
    uint16_t index, count, width, height;
    uint32_t frame;
    uint64_t elapsedMs;
    uint32_t consoleState, presentedAfterUnlock;
    uint8_t pixels[kPadFrameBlockBytes];
};
static_assert(sizeof(PadBootFrameChunk) == 4096, "OPD2404 scanout chunk must fit one UFS sector");

static PadBootTraceSample padPanicSample;
static uint64_t padTraceToken;
static unsigned padPanicStarted;
static unsigned padWatchdogRefreshes;
static bool padDesktopKeepalive;
static uint64_t padOutsideEligibleBytes;
#if defined(XNU_PAD_A750_GRAPHICS)
static uint32_t padFenceQueries[4];
#endif

extern "C" int opd2404_frame_fences(uint32_t *issued, uint32_t *complete)
{
#if defined(XNU_PAD_A750_GRAPHICS)
    if (__atomic_load_n(&padA750GraphicsReady, __ATOMIC_ACQUIRE)) {
        uint32_t detail[3] = {};
        const bool valid = native_adreno_fences_detail(issued, complete, detail);
        if (detail[2] < 4) __atomic_add_fetch(&padFenceQueries[detail[2]], 1u, __ATOMIC_RELAXED);
        return valid ? 1 : 0;
    }
#endif
    return -1;
}

extern "C" void opd2404_display_fence_wait()
{
#if defined(XNU_PAD_A750_GRAPHICS)
    padSignalDisplayWait();
#endif
}

struct PadDsiLpRegisters {
    uint32_t version, video, dma, fifoControl, trigger, laneStatus, laneControl;
    uint32_t schedule, clockControl, splitLink;
};

struct PadDsiHost {
    uint32_t ready, control, status, fifo, ack, lane, phyError, timeout, clock, misrMode, videoCrc, errorPin, total;
    uint32_t activeH, doubleBuffer;
    PadDsiLpRegisters lp;
};

struct PadPanelVfp {
    unsigned stage, lines, first, attempts, valid, rejected, common, commonFrames, maxSkew;
    uint64_t maxReadNs, commonSpanNs;
};

struct PadPanelRegisters {
    unsigned phase;
    uint32_t ahb, axi, gdsc, domainState, mdpVersion;
    uint32_t timing[2], firstFrame[2], lastFrame[2], source[2], stride[2];
    uint32_t crcStatus[3], crc[3];
    uint32_t railConfig[4], railIo[4];
    PadDsiHost hosts[2];
    uint32_t hsync[2], period[2], vstart[2], vend[2], fetch[2], config[2];
    uint32_t vpulse[2], hctl[2], config2[2], dataHctl[2];
    uint64_t elapsedTicks;
    unsigned timingReady;
    uint32_t mdssAhb[2];
    unsigned mdssAhbSamples;
    PadPanelVfp vfp;
};

static constexpr unsigned kPadPanelSampleCount = 3;
static PadPanelRegisters padPanelRegisters[kPadPanelSampleCount];

#include "PadDpuHandoff.inc"
#include "PadWifiPcie.inc"
#include "PadWifiPower.inc"

// qcom,cpufreq-epss on this board has four adjacent 4 KiB windows.
// Observe the votes left by firmware alongside the actual XO multiplier.
static unsigned padCpuClockReport(char *dest, size_t size)
{
    auto map = padMapA750Mmio(0x17d91000, 0x4000);
    if (!map) return 0;
    uint32_t current[4]{}, vote[4]{};
    for (unsigned d = 0; d < 4; ++d) {
        const uintptr_t base = map->getVirtualAddress() + d * 0x1000;
        const uint32_t enable = read32(base, 0);
        if (enable == UINT32_MAX || !(enable & 1)) continue;
        const uint32_t state = read32(base, 0x20), index = read32(base, 0x320);
        if (state != UINT32_MAX) current[d] = (state & 255) * 19200;
        if (index >= 40) continue;
        const uint32_t row = read32(base, 0x100 + 4 * index);
        if (row != UINT32_MAX) vote[d] = (row >> 30) ? (row & 255) * 19200 : 300000;
    }
    const int n = snprintf(dest, size, "OPD2404 EPSS: running_khz=%u,%u,%u,%u vote_khz=%u,%u,%u,%u\n",
        current[0], current[1], current[2], current[3], vote[0], vote[1], vote[2], vote[3]);
    return n > 0 && size_t(n) < size ? unsigned(n) : 0;
}

static unsigned padCpuLoadReport(char *dest, size_t size)
{
    static constexpr unsigned cores = 8;
    static uint64_t previousTime, previousIdle[cores];
    if (!opd2404_cpu_idle_mach || processor_avail_count != cores || !sched_is_cpu_init_completed()) {
        previousTime = 0;
        return 0;
    }

    const uint64_t now = mach_absolute_time();
    const uint64_t elapsed = now - previousTime;
    bool valid = previousTime && now > previousTime;
    unsigned busy[cores] = {};
    for (unsigned cpu = 0; cpu < cores; ++cpu) {
        const uint64_t idle = opd2404_cpu_idle_mach(cpu);
        if (idle < previousIdle[cpu]) valid = false;
        const uint64_t delta = idle - previousIdle[cpu];
        if (valid && delta < elapsed) busy[cpu] = (elapsed - delta) * 1000 / elapsed;
        previousIdle[cpu] = idle;
    }
    previousTime = now;
    if (!valid) return 0;

    uint64_t elapsedNs;
    absolutetime_to_nanoseconds(elapsed, &elapsedNs);
    const int n = snprintf(dest, size, "OPD2404 CPU load: window_ms=%llu busy_permille=%u,%u,%u,%u,%u,%u,%u,%u\n",
        static_cast<unsigned long long>(elapsedNs / 1000000),
        busy[0], busy[1], busy[2], busy[3], busy[4], busy[5], busy[6], busy[7]);
    return n > 0 && size_t(n) < size ? unsigned(n) : 0;
}

extern "C" unsigned opd2404_efi_memory_audit_report(char *dest, size_t size, unsigned sequence)
{
    // Match the board loader's reserved /chosen property. Distribute it over
    // the first 65 trace sectors and preserve the raw descriptor encoding.
    constexpr unsigned propertyBytes = 32 + 256 * 32, chunkBytes = 128;
    static OSData *audit;
    if (sequence == 1) {
        auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
        if (chosen) {
            auto *property = chosen->copyProperty("opd2404-efi-memory-audit");
            audit = OSDynamicCast(OSData, property);
            if (!audit) OSSafeReleaseNULL(property);
            chosen->release();
        }
        if (audit && (audit->getLength() != propertyBytes ||
                      memcmp(audit->getBytesNoCopy(), "OPDEFIM1", 8))) {
            OSSafeReleaseNULL(audit);
            const int n = snprintf(dest, size, "OPD2404 EFI memory audit: unavailable\n");
            return n > 0 && size_t(n) < size ? unsigned(n) : 0;
        }
    }
    if (!audit || !sequence || sequence > (propertyBytes + chunkBytes - 1) / chunkBytes) return 0;
    const unsigned offset = (sequence - 1) * chunkBytes;
    const unsigned bytes = propertyBytes - offset < chunkBytes ? propertyBytes - offset : chunkBytes;
    const auto *source = static_cast<const uint8_t *>(audit->getBytesNoCopy()) + offset;
    constexpr char digits[] = "0123456789abcdef";
    char encoded[chunkBytes * 2 + 1];
    for (unsigned index = 0; index < bytes; ++index) {
        encoded[2 * index] = digits[source[index] >> 4];
        encoded[2 * index + 1] = digits[source[index] & 15];
    }
    encoded[2 * bytes] = '\0';
    if (offset + bytes == propertyBytes) OSSafeReleaseNULL(audit);
    const int n = snprintf(dest, size, "OPD2404 EFI memory audit: offset=%u hex=%s\n", offset, encoded);
    return n > 0 && size_t(n) < size ? unsigned(n) : 0;
}

static void padReadDsiHost(uint64_t physical, unsigned errorGpio, PadDsiHost &state, bool timingOnly)
{
    auto host = padMapA750Mmio(physical, 0x1000, !timingOnly);
    if (!host) return;
    const uintptr_t base = host->getVirtualAddress();
    state.control = read32(base, 0x04);
    if (state.control == UINT32_MAX || (timingOnly && (state.control & 3) != 3)) return;
    state.activeH = read32(base, 0x24);
    state.total = read32(base, 0x2c);
    state.doubleBuffer = read32(base, 0x1e8);
    if (timingOnly) {
        // SM8650 v2.8 inherits the v2.2 command scheduler. Sample only the
        // registers the vendor driver reads, without a clock vote, engine
        // enable, FIFO data access, interrupt acknowledgement or trigger.
        auto &lp = state.lp;
        lp.version = read32(base, 0x000);
        if (lp.version && lp.version != UINT32_MAX) {
            lp.video = read32(base, 0x010);
            lp.dma = read32(base, 0x03c);
            lp.fifoControl = read32(base, 0x050);
            lp.trigger = read32(base, 0x084);
            lp.laneStatus = read32(base, 0x0a8);
            lp.laneControl = read32(base, 0x0ac);
            lp.schedule = read32(base, 0x100);
            lp.clockControl = read32(base, 0x11c);
            lp.splitLink = read32(base, 0x330);
        }
        __atomic_store_n(&state.ready, 1, __ATOMIC_RELEASE);
        return;
    }
    state.status = read32(base, 0x08);
    state.fifo = read32(base, 0x0c);
    state.ack = read32(base, 0x68);
    state.lane = read32(base, 0xa8);
    state.phyError = read32(base, 0xb4);
    state.timeout = read32(base, 0xc0);
    state.clock = read32(base, 0x120);
    auto pin = padMapA750Mmio(0x0f100000 + errorGpio * 0x1000, 0x1000);
    state.errorPin = pin ? (read32(pin->getVirtualAddress(), 4) & 1) : UINT32_MAX;
    // The vendor catalogue dispatches v2.8 to the v2.2 host MISR implementation.
    if ((state.control & 3) == 3) {
        const uint32_t saved = read32(base, 0x364);
        if (saved != UINT32_MAX) {
            if (!(saved & (1u << 8))) {
                write32(base, 0x364, 0);
                __asm__ volatile("dsb sy" ::: "memory");
                write32(base, 0x364, 0x81000101u);
                __asm__ volatile("dsb sy" ::: "memory");
                IOSleep(80);
                state.misrMode = 1;
            } else state.misrMode = 2;
            if (read32(base, 0x364) & (1u << 8)) state.videoCrc = read32(base, 0x368);
            if (state.misrMode == 1) {
                write32(base, 0x364, saved);
                __asm__ volatile("dsb sy" ::: "memory");
            }
        }
    }
    __atomic_store_n(&state.ready, 1, __ATOMIC_RELEASE);
}

static void padObservePanelVfp(PadPanelRegisters &state, uintptr_t base, uintptr_t gcc,
                               uintptr_t power, uintptr_t dispCc)
{
    auto &stats = state.vfp;
    // INTF counts from zero, so the first VFP line is 2330. The stock DSI
    // command schedule expresses that boundary as the one-based line 2331.
    constexpr unsigned horizontal = 738, activeEnd = 1719539, firstVfp = activeEnd / horizontal + 1;
    constexpr uint64_t lineNs = horizontal * 1000000000ull / 208647360;
    constexpr uint64_t budgetNs = 90000000;
    constexpr unsigned leadUs = 100, maxSpinUs = 500, spinReadyUs = leadUs + maxSpinUs;
    const unsigned lines = state.period[0] / horizontal;
    bool known = lines == 2356 || lines == 4712;
    const uint32_t total = known ? ((lines - 1) << 16) | (horizontal - 1) : 0;
    for (unsigned i = 0; i < 2; ++i) {
        known = known && state.hsync[i] == 0x02e20014 && state.period[i] == horizontal * lines &&
            state.vstart[i] == 154980 && state.vend[i] == activeEnd && state.hosts[i].total == total;
    }
    if (!known) {
        __atomic_store_n(&stats.stage, 1u, __ATOMIC_RELEASE);
        return;
    }
    stats.lines = lines;
    stats.first = firstVfp;
    const auto live = [&] {
        const uint32_t ahb = read32(gcc, 4), mdss = read32(dispCc, 0xa4);
        if (ahb == UINT32_MAX || !(ahb & 1) || ((ahb & (1u << 31)) && !(ahb & 2)) ||
            (mdss & 0x80000001u) != 1 || (read32(power, 4) & (3u << 15)) != (1u << 16)) return false;
        return read32(base, 0x36000) == 1 && read32(base, 0x37000) == 1 &&
            read32(base, 0x3600c) == horizontal * lines && read32(base, 0x3700c) == horizontal * lines;
    };
    const auto elapsedNs = [](uint64_t from, uint64_t to) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(to - from, &ns);
        return ns;
    };
    const uint32_t lineMask = lines == 2356 ? 0xffff : UINT32_MAX;
    const unsigned frameMs = (lines * lineNs + 999999) / 1000000;
    const uint64_t started = mach_absolute_time();
    uint32_t commonFrame[2] = {};
    uint64_t firstCommonEnd = 0;
    for (unsigned attempt = 0; attempt < 4 && elapsedNs(started, mach_absolute_time()) < budgetNs; ++attempt) {
        if (attempt) {
            // Give the counters a new frame even during the long 60 Hz VFP.
            if (elapsedNs(started, mach_absolute_time()) + frameMs * 1000000ull >= budgetNs) break;
            IOSleep(frameMs);
            if (elapsedNs(started, mach_absolute_time()) >= budgetNs) break;
        }
        ++stats.attempts;
        unsigned untilUs = UINT32_MAX;
        for (unsigned adjust = 0; adjust < 4 && elapsedNs(started, mach_absolute_time()) < budgetNs; ++adjust) {
            if (!live()) {
                __atomic_store_n(&stats.stage, 2u, __ATOMIC_RELEASE);
                return;
            }
            const uint32_t reference = read32(base, 0x360b0);
            const unsigned referenceLine = reference & lineMask;
            if (reference == UINT32_MAX || referenceLine >= lines) {
                ++stats.rejected;
                untilUs = UINT32_MAX;
                break;
            }
            untilUs = referenceLine >= firstVfp ? 0 : (firstVfp - referenceLine) * lineNs / 1000;
            if (untilUs <= spinReadyUs || adjust == 3) break;

            // Sleep most of the time to blanking. Re-read the route and line
            // after any wait, since sleep can miss the target frame entirely.
            if (untilUs >= 1400) {
                const unsigned sleepMs = untilUs >= 2000 ? (untilUs - 1000) / 1000 : 1;
                if (elapsedNs(started, mach_absolute_time()) + sleepMs * 1000000ull >= budgetNs) break;
                IOSleep(sleepMs);
            } else {
                constexpr unsigned adjustUs = 400;
                if (elapsedNs(started, mach_absolute_time()) + adjustUs * 1000ull >= budgetNs) break;
                IODelay(adjustUs);
            }
        }
        if (untilUs > spinReadyUs) continue;
        if (untilUs > leadUs) {
            const unsigned delayUs = untilUs - leadUs;
            if (elapsedNs(started, mach_absolute_time()) + delayUs * 1000ull >= budgetNs) break;
            IODelay(delayUs);
        }
        // Probe near the reference link's VFP. Scheduling jitter may miss a window.
        for (unsigned poll = 0; poll < 48 && elapsedNs(started, mach_absolute_time()) < budgetNs; ++poll) {
            if (!live()) {
                __atomic_store_n(&stats.stage, 2u, __ATOMIC_RELEASE);
                return;
            }
            const uint64_t before = mach_absolute_time();
            const uint32_t leftFrame = read32(base, 0x360ac), rightFrame = read32(base, 0x370ac);
            const uint32_t leftRaw = read32(base, 0x360b0), rightRaw = read32(base, 0x370b0);
            const uint32_t leftEnd = read32(base, 0x360ac), rightEnd = read32(base, 0x370ac);
            const uint64_t after = mach_absolute_time();
            const unsigned left = leftRaw & lineMask, right = rightRaw & lineMask;
            const uint64_t readNs = elapsedNs(before, after);
            if (leftFrame == UINT32_MAX || rightFrame == UINT32_MAX || leftFrame != leftEnd || rightFrame != rightEnd ||
                leftRaw == UINT32_MAX || rightRaw == UINT32_MAX || left >= lines || right >= lines || readNs > 40000) {
                ++stats.rejected;
            } else {
                ++stats.valid;
                const unsigned delta = left > right ? left - right : right - left;
                const unsigned skew = delta < lines - delta ? delta : lines - delta;
                if (skew > stats.maxSkew) stats.maxSkew = skew;
                if (readNs > stats.maxReadNs) stats.maxReadNs = readNs;
                if (left >= firstVfp && right >= firstVfp) {
                    if (!stats.common || leftFrame != commonFrame[0] || rightFrame != commonFrame[1]) {
                        commonFrame[0] = leftFrame;
                        commonFrame[1] = rightFrame;
                        firstCommonEnd = after;
                        ++stats.commonFrames;
                    } else if (before >= firstCommonEnd) {
                        const uint64_t span = elapsedNs(firstCommonEnd, before);
                        if (span > stats.commonSpanNs) stats.commonSpanNs = span;
                    }
                    ++stats.common;
                }
            }
            IODelay(5);
        }
    }
    __atomic_store_n(&stats.stage, 3u, __ATOMIC_RELEASE);
}

static void padReadPanelRegisters(PadPanelRegisters &state, bool timingOnly = false)
{
    __atomic_store_n(&state.phase, 1, __ATOMIC_RELEASE);
    const auto gcc = padMapA750Mmio(0x00127000, 0x1000);
    if (!gcc)
        return;
    state.ahb = read32(gcc->getVirtualAddress(), 4);
    state.axi = read32(gcc->getVirtualAddress(), 0xc);
    __atomic_store_n(&state.phase, 2, __ATOMIC_RELEASE);
    // Match the handoff checks for the AHB branch and the display GDSC.
    if (state.ahb == UINT32_MAX || !(state.ahb & 1) ||
        ((state.ahb & (1U << 31)) && !(state.ahb & 2)))
        return;
    const auto power = padMapA750Mmio(0x0af09000, 0x1000);
    if (!power)
        return;
    state.gdsc = read32(power->getVirtualAddress(), 0);
    state.domainState = read32(power->getVirtualAddress(), 4);
    __atomic_store_n(&state.phase, 3, __ATOMIC_RELEASE);
    if (state.domainState == UINT32_MAX || !(state.domainState & (1U << 16)) ||
        (state.domainState & (1U << 15)))
        return;

    // DISP_CC is separate from the MDSS aperture. Its CBCR can be read
    // without voting the interface branch or touching a halted DPU or DSI.
    const auto dispCc = timingOnly ? padMapA750Mmio(0x0af08000, 0x1000) : OSSharedPtr<IOMemoryMap>();
    const auto readMdssAhb = [&](unsigned index) {
        const uint32_t cbcr = read32(dispCc->getVirtualAddress(), 0xa4);
        state.mdssAhb[index] = cbcr;
        __atomic_store_n(&state.mdssAhbSamples, index + 1, __ATOMIC_RELEASE);
        return cbcr != UINT32_MAX && (cbcr & 1u) && !(cbcr & (1u << 31));
    };
    const auto waitForPanelFrames = [&]() {
        IOSleep(80);
        const uint32_t ahb = read32(gcc->getVirtualAddress(), 4);
        if (ahb == UINT32_MAX || !(ahb & 1) || ((ahb & (1U << 31)) && !(ahb & 2))) return false;
        if (dispCc && !readMdssAhb(1)) return false;
        return (read32(power->getVirtualAddress(), 4) & (3U << 15)) == (1U << 16);
    };
    if (timingOnly && !dispCc) return;
    if (timingOnly && !readMdssAhb(0)) {
        waitForPanelFrames();
        return;
    }

    const auto mdp = padMapA750Mmio(0x0ae00000, 0x46000, !timingOnly);
    if (!mdp) {
        if (timingOnly) waitForPanelFrames();
        return;
    }
    __atomic_store_n(&state.phase, 4, __ATOMIC_RELEASE);
    const uintptr_t base = mdp->getVirtualAddress();
    state.mdpVersion = read32(base, 0);
    __atomic_store_n(&state.phase, 5, __ATOMIC_RELEASE);
    if (state.mdpVersion != 0xa0000000) {
        if (timingOnly) waitForPanelFrames();
        return;
    }
    const uint64_t beforeFrames = mach_absolute_time();
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned interface = 0x36000 + 0x1000 * i;
        const unsigned pipe = 0x5000 + 0x2000 * i;
        state.timing[i] = read32(base, interface);
        state.config[i] = read32(base, interface + 4);
        state.hsync[i] = read32(base, interface + 8);
        state.period[i] = read32(base, interface + 0x0c);
        state.vpulse[i] = read32(base, interface + 0x14);
        state.vstart[i] = read32(base, interface + 0x1c);
        state.vend[i] = read32(base, interface + 0x24);
        state.hctl[i] = read32(base, interface + 0x3c);
        state.config2[i] = read32(base, interface + 0x60);
        state.dataHctl[i] = read32(base, interface + 0x64);
        state.fetch[i] = read32(base, interface + 0x170);
        state.firstFrame[i] = read32(base, interface + 0xac);
        state.source[i] = read32(base, pipe + 0x14);
        state.stride[i] = read32(base, pipe + 0x24);
    }
    // SM8650 layer mixer 0 and both video interfaces. The selectors sample
    // pixels reaching the respective hardware stages during this boot.
    constexpr unsigned controls[] = {0x45310, 0x36180, 0x37180};
    uint32_t saved[3];
    const bool active = state.timing[0] == 1 && state.timing[1] == 1;
    for (unsigned i = 0; i < 3; ++i) {
        saved[i] = active && !timingOnly ? read32(base, controls[i]) : UINT32_MAX;
        if (saved[i] & (1u << 8))
            continue;
        write32(base, controls[i], 1u << 10);
        __asm__ volatile("dsb sy" ::: "memory");
        write32(base, controls[i], 0x80000101u | (i ? 1u << 24 : 0));
    }
    if (!waitForPanelFrames()) return;
    for (unsigned i = 0; i < 3; ++i) {
        if (saved[i] & (1u << 8))
            continue;
        state.crcStatus[i] = read32(base, controls[i]);
        state.crc[i] = read32(base, controls[i] + 4);
        write32(base, controls[i], saved[i]);
    }
    for (unsigned i = 0; i < 2; ++i)
        state.lastFrame[i] = read32(base, 0x360ac + 0x1000 * i);
    state.elapsedTicks = mach_absolute_time() - beforeFrames;
    __atomic_store_n(&state.phase, 6, __ATOMIC_RELEASE);
    // The live FDT names KTZ8866 HW_EN, ENP, ENN and the DSI panel reset.
    // The pineapple GPIO bank starts 1 MiB into the TLMM resource.
    if (!timingOnly) {
        const auto bias = padMapA750Mmio(0x0f159000, 3 * 0x1000);
        const auto reset = padMapA750Mmio(0x0f185000, 0x1000);
        if (bias && reset) {
            for (unsigned i = 0; i < 4; ++i) {
                const uintptr_t pin = i < 3 ? bias->getVirtualAddress() + i * 0x1000 :
                                              reset->getVirtualAddress();
                state.railConfig[i] = read32(pin, 0);
                state.railIo[i] = read32(pin, 4);
            }
            __atomic_store_n(&state.phase, 7, __ATOMIC_RELEASE);
        }
    }
    if (active && state.lastFrame[0] != UINT32_MAX && state.lastFrame[1] != UINT32_MAX &&
        state.firstFrame[0] != UINT32_MAX && state.firstFrame[1] != UINT32_MAX &&
        state.lastFrame[0] != state.firstFrame[0] && state.lastFrame[1] != state.firstFrame[1]) {
        padReadDsiHost(0x0ae94000, 86, state.hosts[0], timingOnly);
        padReadDsiHost(0x0ae96000, 43, state.hosts[1], timingOnly);
        if (__atomic_load_n(&state.hosts[0].ready, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&state.hosts[1].ready, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&state.timingReady, 1u, __ATOMIC_RELEASE);
            unsigned vfp = 0;
            if (timingOnly && (PE_get_default("opd2404-panel-vfp-trace", &vfp, sizeof(vfp)) ||
                PE_parse_boot_argn("opd2404-panel-vfp-trace", &vfp, sizeof(vfp))) && vfp == 1) {
                padObservePanelVfp(state, base, gcc->getVirtualAddress(), power->getVirtualAddress(), dispCc->getVirtualAddress());
            }
        }
    }
}

static void padWatchPanelTiming(void *, wait_result_t)
{
    IOSleep(5000);
    padReadPanelRegisters(padPanelRegisters[0], true);
    thread_terminate(current_thread());
}

static void padWatchPanelRegisters(void *, wait_result_t)
{
    IOSleep(5000);
    padReadPanelRegisters(padPanelRegisters[0]);
    if (padPanelRegisters[0].phase == 7) padObserveDpuHandoff();
    const unsigned window = PadGunyahWatchdog::diagnosticWindowSeconds();
    bool desktopSampled = false, lateSampled = false;
    for (unsigned elapsed = 5; elapsed <= window; elapsed += 5) {
        if (!desktopSampled && opd2404_desktop_processes_running() &&
            &native_legacy_copy_n && native_legacy_copy_n) {
            padReadPanelRegisters(padPanelRegisters[2]);
            desktopSampled = true;
        }
        const unsigned lateAt = window > 190 ? 185 : (window > 10 ? window - 5 : window);
        if (!lateSampled && elapsed >= lateAt) {
            padReadPanelRegisters(padPanelRegisters[1]);
            lateSampled = true;
        }
        if (desktopSampled && lateSampled)
            break;
        IOSleep(5000);
    }
    thread_terminate(current_thread());
}

static unsigned padCopyPanelRegisters(char *text, size_t capacity)
{
    unsigned used = padDpuHandoffReport(text, capacity);
    for (unsigned i = 0; i < kPadPanelSampleCount; ++i) {
        const auto &state = padPanelRegisters[i];
        const unsigned phase = __atomic_load_n(&state.phase, __ATOMIC_ACQUIRE);
        if (!phase)
            continue;
        const int bytes = snprintf(text + used, capacity - used,
            "OPD2404 panel registers: sample=%u phase=%u ahb=%08x axi=%08x gdsc=%08x gdsc_state=%08x mdp=%08x "
            "timing=%08x,%08x frame=%u:%u,%u:%u source=%08x,%08x stride=%u,%u "
            "mixer=%08x/%08x dsi0=%08x/%08x dsi1=%08x/%08x "
            "hw_en=%08x/%08x enp=%08x/%08x enn=%08x/%08x panel_reset=%08x/%08x\n",
            i, phase, phase >= 2 ? state.ahb : 0, phase >= 2 ? state.axi : 0,
            phase >= 3 ? state.gdsc : 0, phase >= 3 ? state.domainState : 0,
            phase >= 5 ? state.mdpVersion : 0,
            phase >= 6 ? state.timing[0] : 0, phase >= 6 ? state.timing[1] : 0,
            phase >= 6 ? state.firstFrame[0] : 0, phase >= 6 ? state.lastFrame[0] : 0,
            phase >= 6 ? state.firstFrame[1] : 0, phase >= 6 ? state.lastFrame[1] : 0,
            phase >= 6 ? state.source[0] : 0, phase >= 6 ? state.source[1] : 0,
            phase >= 6 ? state.stride[0] : 0, phase >= 6 ? state.stride[1] : 0,
            phase >= 6 ? state.crcStatus[0] : 0, phase >= 6 ? state.crc[0] : 0,
            phase >= 6 ? state.crcStatus[1] : 0, phase >= 6 ? state.crc[1] : 0,
            phase >= 6 ? state.crcStatus[2] : 0, phase >= 6 ? state.crc[2] : 0,
            phase >= 7 ? state.railConfig[0] : 0, phase >= 7 ? state.railIo[0] : 0,
            phase >= 7 ? state.railConfig[1] : 0, phase >= 7 ? state.railIo[1] : 0,
            phase >= 7 ? state.railConfig[2] : 0, phase >= 7 ? state.railIo[2] : 0,
            phase >= 7 ? state.railConfig[3] : 0, phase >= 7 ? state.railIo[3] : 0);
        if (bytes <= 0 || static_cast<size_t>(bytes) >= capacity - used)
            break;
        used += static_cast<unsigned>(bytes);
        for (unsigned link = 0; link < 2; ++link) {
            const auto &host = state.hosts[link];
            if (!__atomic_load_n(&host.ready, __ATOMIC_ACQUIRE)) continue;
            const int n = snprintf(text + used, capacity - used,
                "OPD2404 DSI host: sample=%u link=%u ctrl=%08x status=%08x fifo=%08x ack=%08x "
                "lane=%08x phy=%08x timeout=%08x clk=%08x misr_mode=%u crc=%08x error_gpio=%u\n",
                i, link, host.control, host.status, host.fifo, host.ack, host.lane,
                host.phyError, host.timeout, host.clock, host.misrMode, host.videoCrc, host.errorPin);
            if (n <= 0 || static_cast<size_t>(n) >= capacity - used) break;
            used += static_cast<unsigned>(n);
        }
    }
    return used;
}

static uint64_t padUplLastError;
static unsigned padUplErrorCount;
extern "C" void opd2404_upl_range_summary(uint64_t [6]);
static uint64_t padUplRange[6];
static unsigned padUplRangeState;

extern "C" void opd2404_record_upl_error(int error, uint32_t bytes)
{
    const uint64_t record = (static_cast<uint64_t>(bytes) << 32) | static_cast<uint32_t>(error);
    __atomic_store_n(&padUplLastError, record, __ATOMIC_RELEASE);
    __atomic_add_fetch(&padUplErrorCount, 1, __ATOMIC_RELAXED);
    unsigned expected = 0;
    if (error == KERN_NO_SPACE && __atomic_compare_exchange_n(&padUplRangeState, &expected, 1,
            false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        opd2404_upl_range_summary(padUplRange);
        __atomic_store_n(&padUplRangeState, 2, __ATOMIC_RELEASE);
    }
}

extern "C" void opd2404_ufs_panic_trace(const char *format, va_list *arguments)
{
    const uint64_t token = __atomic_load_n(&padTraceToken, __ATOMIC_ACQUIRE);
    // The existing panic transport reserves the last command slot when the
    // controller has multiple slots. A single-slot host may have live DMA.
    if (!token || !format || !arguments || !gHost.ready || gSlotCount < 2 ||
        __atomic_exchange_n(&padPanicStarted, 1, __ATOMIC_RELAXED))
        return;

    auto &sample = padPanicSample;
    memcpy(sample.magic, "PADBTPAN", sizeof(sample.magic));
    sample.token = token;
    sample.sequence = kPadPanicSector;
    sample.displayStage = &native_legacy_stage ? native_legacy_stage : 0;
    sample.ufsStep = native_ufs_root_step;
    va_list copy;
    va_copy(copy, *arguments);
    vsnprintf(sample.text, sizeof(sample.text) - 768, format, copy);
    va_end(copy);
    sample.textBytes = static_cast<uint32_t>(strnlen(sample.text, sizeof(sample.text)));
    uintptr_t frames[24];
    const unsigned frameCount = backtrace(frames, sizeof(frames) / sizeof(frames[0]), nullptr, nullptr);
    size_t used = sample.textBytes;
    used += snprintf(sample.text + used, sizeof(sample.text) - used,
        "\nOPD2404 panic stack: slide=0x%llx frames=", static_cast<unsigned long long>(vm_kernel_slide));
    for (unsigned index = 0; index < frameCount; ++index) {
        used += snprintf(sample.text + used, sizeof(sample.text) - used,
            " 0x%llx", static_cast<unsigned long long>(frames[index]));
    }
    const uint64_t uplError = __atomic_load_n(&padUplLastError, __ATOMIC_ACQUIRE);
    used += snprintf(sample.text + used, sizeof(sample.text) - used,
        "\nOPD2404 ubc_upl_map errors=%u last_kr=%u upl_bytes=%u",
        __atomic_load_n(&padUplErrorCount, __ATOMIC_RELAXED),
        static_cast<unsigned>(uplError), static_cast<unsigned>(uplError >> 32));
    if (used + 180 < sizeof(sample.text) && __atomic_load_n(&padUplRangeState, __ATOMIC_ACQUIRE) == 2)
        used += snprintf(sample.text + used, sizeof(sample.text) - used,
            "\nOPD2404 shared VA bytes=%llu free=%llu largest=%llu entries=%llu largest_tag=%llu tag_bytes=%llu",
            padUplRange[0], padUplRange[1], padUplRange[2], padUplRange[3], padUplRange[4], padUplRange[5]);
    sample.text[used++] = '\n';
    used += opd2404_copy_tzinit_file_errors(sample.text + used, sizeof(sample.text) - used);
    sample.textBytes = static_cast<uint32_t>(used);

    gHostPanic = true;
    hostWrite4k(0, kPadTraceFirst + kPadPanicSector, 1, &sample, true);
}

extern "C" unsigned opd2404_pogo_report(char *, size_t);
extern "C" unsigned opd2404_touch_report(char *, size_t, bool);
#ifdef XNU_PAD_IRIS33
extern "C" void opd2404_iris33_start(uintptr_t);
extern "C" unsigned opd2404_iris33_report(char *, size_t);
#endif
extern "C" unsigned opd2404_board_clock_report(char *, size_t) __attribute__((weak_import));
#ifdef XNU_PAD_BLUETOOTH
extern "C" unsigned opd2404_bluetooth_report(char *, size_t);
#endif
extern "C" unsigned opd2404_backlight_report(char *, size_t) __attribute__((weak_import));
extern "C" unsigned opd2404_platform_sleep_report(char *, size_t) __attribute__((weak_import));
extern "C" unsigned opd2404_pmic_report(char *, size_t) __attribute__((weak_import));
extern "C" unsigned opd2404_charger_report(char *, size_t) __attribute__((weak_import));
extern "C" unsigned opd2404_power_button_report(char *, size_t) __attribute__((weak_import));
extern "C" void opd2404_touch_start(void);

static uint32_t padFrameWrites, padFrameBlocks, padCapturedFrames;
static bool padTraceThermal;

extern "C" unsigned opd2404_thermal_trace_report(char *out, size_t room, unsigned sequence)
{
    if (!padTraceThermal || !opd2404_thermal_report || sequence % 8 != 5) return 0;
    char report[768];
    unsigned length = opd2404_thermal_report(report, sizeof(report));
    if (!length) {
        constexpr char pending[] = "OPD2404 thermal: stage=0 sample=pending\n";
        length = sizeof(pending) - 1;
        memcpy(report, pending, length);
    }
    if (length >= sizeof(report) || length > room || report[length - 1] != '\n') return 0;
    memcpy(out, report, length);
    return length;
}

static void padCopyBootMessages(PadBootTraceSample *sample, uint64_t elapsedMs)
{
    const struct msgbuf *messages = msgbufp;
    uint64_t tcr;
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
    memset(sample->text, 0, sizeof(sample->text));
    uint64_t uptimeNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &uptimeNs);
    const int prefix = snprintf(sample->text, sizeof(sample->text),
        "OPD2404 trace TCR_EL1=0x%llx\n"
        "OPD2404 trace elapsed_ms=%llu uptime_ms=%llu\n"
        "OPD2404 CPU online: count=%u registered=%u user=%u stage=%u,%u,%u,%u,%u,%u,%u,%u fail=%u,%u,%u,%u,%u,%u,%u,%u psci=%d,%d,%d,%d,%d,%d,%d,%d driver_done=%u sched_done=%u\n"
        "OPD2404 RAM: actual=%llu maximum=%llu outside_pages=%u outside_refused=%u page_bytes=%llu eligible_outside=%llu shared_va=%llu\n"
        "OPD2404 watchdog: desktop_keepalive=%u\n"
        "OPD2404 vnodes: desired=%d allocated=%ld free=%ld dead=%ld\n"
        "OPD2404 text fixups: parsed=%u applied=%u\n"
        "OPD2404 GOP: client_pid=%d frames=%u copies=%llu retirements=%u swaps=%u swap_reason=%u prepare=%u transfers=%u transfer_status=%08x watchdog_refreshes=%u watchdog_service=%d boot_stage=%d timesync_interface=%d\n"
        "OPD2404 IRQ totals: typer=%08x secondary_requested=%u secondary_running=%u sent=%llu timer=%u,%u,%u,%u,%u,%u,%u,%u ipi=%u,%u,%u,%u,%u,%u,%u,%u spi_config=%08x\n",
        (unsigned long long)tcr, static_cast<unsigned long long>(elapsedMs),
        static_cast<unsigned long long>(uptimeNs / 1000000),
        processor_avail_count, real_ncpus, processor_avail_count_user,
        armcpu_smp_step[0], armcpu_smp_step[1], armcpu_smp_step[2], armcpu_smp_step[3],
        armcpu_smp_step[4], armcpu_smp_step[5], armcpu_smp_step[6], armcpu_smp_step[7],
        armcpu_smp_fail[0], armcpu_smp_fail[1], armcpu_smp_fail[2], armcpu_smp_fail[3],
        armcpu_smp_fail[4], armcpu_smp_fail[5], armcpu_smp_fail[6], armcpu_smp_fail[7],
        armcpu_smp_psci_rc[0], armcpu_smp_psci_rc[1], armcpu_smp_psci_rc[2], armcpu_smp_psci_rc[3],
        armcpu_smp_psci_rc[4], armcpu_smp_psci_rc[5], armcpu_smp_psci_rc[6], armcpu_smp_psci_rc[7],
        armcpu_cpu_init_completed, unsigned(sched_is_cpu_init_completed()),
        static_cast<unsigned long long>(mem_actual), static_cast<unsigned long long>(max_mem_actual),
        ml_outside_memory_pages, ml_outside_memory_refused, static_cast<unsigned long long>(page_size),
        static_cast<unsigned long long>(padOutsideEligibleBytes), static_cast<unsigned long long>(opd2404_shared_va_size()),
        __atomic_load_n(&padDesktopKeepalive, __ATOMIC_ACQUIRE) ? 1u : 0u,
        desiredvnodes, numvnodes, freevnodes, deadvnodes,
        __atomic_load_n(&cs_text_fixup_parsed, __ATOMIC_RELAXED),
        __atomic_load_n(&cs_text_fixup_applied, __ATOMIC_RELAXED),
        &native_legacy_client_pid ? native_legacy_client_pid : 0,
        &native_legacy_frame_count ? native_legacy_frame_count : 0,
        &native_legacy_copy_n ? native_legacy_copy_n : 0,
        &native_legacy_retirement_calls ? native_legacy_retirement_calls : 0,
        &native_legacy_swap_validation_calls ? native_legacy_swap_validation_calls : 0,
        &native_legacy_swap_validation_reason ? native_legacy_swap_validation_reason : 0,
        &native_legacy_prepare_calls ? native_legacy_prepare_calls : 0,
        &native_legacy_transfer_calls ? native_legacy_transfer_calls : 0,
        &native_legacy_transfer_status ? static_cast<unsigned>(native_legacy_transfer_status) : UINT32_MAX,
        __atomic_load_n(&padWatchdogRefreshes, __ATOMIC_RELAXED),
        __atomic_load_n(&opd2404_watchdog_service_state, __ATOMIC_ACQUIRE),
        __atomic_load_n(&opd2404_watchdog_boot_stage, __ATOMIC_ACQUIRE),
        &opd2404_timesync_interface_state ? __atomic_load_n(&opd2404_timesync_interface_state, __ATOMIC_ACQUIRE) : 0,
        armcpu_gic_boot[3], armcpu_smp_requested, armcpu_smp_running,
        __atomic_load_n(&armcpu_ipi_sent, __ATOMIC_RELAXED),
        armcpu_core_timer[0], armcpu_core_timer[1], armcpu_core_timer[2], armcpu_core_timer[3],
        armcpu_core_timer[4], armcpu_core_timer[5], armcpu_core_timer[6], armcpu_core_timer[7],
        armcpu_core_sgi[0], armcpu_core_sgi[1], armcpu_core_sgi[2], armcpu_core_sgi[3],
        armcpu_core_sgi[4], armcpu_core_sgi[5], armcpu_core_sgi[6], armcpu_core_sgi[7], armcpu_pad_spi_ipi_config);
    sample->textBytes = prefix > 0 && prefix < static_cast<int>(sizeof(sample->text))
        ? static_cast<uint32_t>(prefix) : 0;
    sample->textBytes += opd2404_efi_memory_audit_report(sample->text + sample->textBytes,
        sizeof(sample->text) - sample->textBytes, sample->sequence);
    if (sample->sequence <= 10)
        sample->textBytes += padReportWifiPcie(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    if (sample->sequence % 8 == 5)
        sample->textBytes += padCpuClockReport(sample->text + sample->textBytes, sizeof(sample->text) - sample->textBytes);
    if (sample->sequence > 1 && sample->sequence % 4 == 1)
        sample->textBytes += padCpuLoadReport(sample->text + sample->textBytes, sizeof(sample->text) - sample->textBytes);
    if (opd2404_cpufreq_policy_report && sample->sequence % 8 == 5)
        sample->textBytes += opd2404_cpufreq_policy_report(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    sample->textBytes += opd2404_thermal_trace_report(sample->text + sample->textBytes,
        sizeof(sample->text) - sample->textBytes, sample->sequence);
    if (opd2404_display_geometry_report && sample->sequence % 4 == 1)
        sample->textBytes += opd2404_display_geometry_report(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    if (opd2404_dpu_retire_stats && sample->sequence % 8 == 1) {
        const uint64_t deferred = __atomic_load_n(&opd2404_dpu_retire_stats[0], __ATOMIC_RELAXED);
        const size_t room = sizeof(sample->text) - sample->textBytes;
        if (deferred && room) {
            const int n = snprintf(sample->text + sample->textBytes, room,
                "OPD2404 DPU retire: deferred=%llu recovered=%llu slow=%llu\n",
                static_cast<unsigned long long>(deferred),
                static_cast<unsigned long long>(__atomic_load_n(&opd2404_dpu_retire_stats[1], __ATOMIC_RELAXED)),
                static_cast<unsigned long long>(__atomic_load_n(&opd2404_dpu_retire_stats[2], __ATOMIC_RELAXED)));
            if (n > 0 && static_cast<size_t>(n) < room) sample->textBytes += n;
        }
    }
    if (opd2404_dpu_recovery_stats && sample->sequence % 8 == 3) {
        const uint64_t queued = __atomic_load_n(&opd2404_dpu_recovery_stats[0], __ATOMIC_RELAXED);
        const uint64_t pinned = __atomic_load_n(&opd2404_dpu_recovery_stats[3], __ATOMIC_RELAXED);
        const size_t room = sizeof(sample->text) - sample->textBytes;
        if ((queued || pinned) && room) {
            const int n = snprintf(sample->text + sample->textBytes, room,
                "OPD2404 DPU recovery: queued=%llu switched=%llu late=%llu pinned=%llu\n",
                static_cast<unsigned long long>(queued),
                static_cast<unsigned long long>(__atomic_load_n(&opd2404_dpu_recovery_stats[1], __ATOMIC_RELAXED)),
                static_cast<unsigned long long>(__atomic_load_n(&opd2404_dpu_recovery_stats[2], __ATOMIC_RELAXED)),
                static_cast<unsigned long long>(pinned));
            if (n > 0 && static_cast<size_t>(n) < room) sample->textBytes += n;
        }
    }
    if (opd2404_display_cadence && sample->sequence % 4 == 1) {
        size_t room = sizeof(sample->text) - sample->textBytes;
        int n = snprintf(sample->text + sample->textBytes, room, "OPD2404 direct cadence: consecutive=%u longest=%u adjacent=%u before=%u after=%u both=%u prep=%u,%u,%u,%u,%u\n",
            opd2404_display_cadence[0], opd2404_display_cadence[1], opd2404_display_cadence[2],
            opd2404_display_cadence[3], opd2404_display_cadence[4], opd2404_display_cadence[5],
            opd2404_display_cadence[6], opd2404_display_cadence[7], opd2404_display_cadence[8],
            opd2404_display_cadence[9], opd2404_display_cadence[10]);
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
    }
    if (opd2404_dpu_interrupts && sample->sequence % 16 == 7) {
        size_t room = sizeof(sample->text) - sample->textBytes;
        int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 display IRQ: enable=%08x status=%08x enable2=%08x underrun_pixels=%u,%u\n",
            opd2404_dpu_interrupts[0], opd2404_dpu_interrupts[1], opd2404_dpu_interrupts[2],
            opd2404_dpu_interrupts[3], opd2404_dpu_interrupts[4]);
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
    }
    if (opd2404_present_us && native_legacy_direct && sample->sequence % 4 == 2) {
        size_t room = sizeof(sample->text) - sample->textBytes;
        int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 presentation time: flush_us=%llu latch_us=%llu fence_us=%u waits=%u over_8ms=%u scanout_clean_bytes=%llu\n",
            (unsigned long long)__atomic_load_n(&opd2404_present_us[0], __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&opd2404_present_us[1], __ATOMIC_RELAXED),
            native_legacy_direct[10], native_legacy_direct[9], native_legacy_direct[13],
            &opd2404_scanout_clean_bytes ? __atomic_load_n(&opd2404_scanout_clean_bytes, __ATOMIC_RELAXED) : 0ull);
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
    }
    if (opd2404_vblank_stats && sample->sequence % 8 == 3) {
        size_t room = sizeof(sample->text) - sample->textBytes;
        int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 vblank: stage=%u irqs=%u callbacks=%u notifications=%u stray=%u timer=%u\n",
            opd2404_vblank_stats[0], opd2404_vblank_stats[1], opd2404_vblank_stats[2],
            opd2404_vblank_stats[3], opd2404_vblank_stats[4], opd2404_vblank_stats[5]);
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
    }
#if defined(XNU_PAD_A750_GRAPHICS)
    if (opd2404_cache_ranges && sample->sequence % 8 == 4) {
        uint64_t counters[4], ns = 0;
        for (unsigned i = 0; i < 4; ++i)
            counters[i] = __atomic_load_n(&opd2404_cache_ranges[i], __ATOMIC_RELAXED);
        absolutetime_to_nanoseconds(counters[3], &ns);
        size_t room = sizeof(sample->text) - sample->textBytes;
        int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 A750 cache-ranges: bytes=%llu fragments=%llu batches=%llu elapsed_us=%llu worker_bytes=%llu canceled_bytes=%llu rw_pin_snoop_bytes=%llu warm_limited=%u cooling=%u tsens_retry_ok=%u tsens_invalid=%u busy_invalid=%u hot=%u\n",
            counters[0], counters[1], counters[2], ns / 1000,
            opd2404_read_worker ? __atomic_load_n(&opd2404_read_worker[0], __ATOMIC_RELAXED) : 0ull,
            opd2404_read_worker ? __atomic_load_n(&opd2404_read_worker[1], __ATOMIC_RELAXED) : 0ull,
            __atomic_load_n(&opd2404_snooped_imports[2], __ATOMIC_RELAXED),
            __atomic_load_n(&padWarmLimitSamples, __ATOMIC_RELAXED),
            __atomic_load_n(&padCoolingSamples, __ATOMIC_RELAXED),
            __atomic_load_n(&padSensorRetriesRecovered, __ATOMIC_RELAXED),
            __atomic_load_n(&padInvalidSensors, __ATOMIC_RELAXED),
            __atomic_load_n(&padInvalidBusySamples, __ATOMIC_RELAXED),
            __atomic_load_n(&padHotSamples, __ATOMIC_RELAXED));
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
#ifdef XNU_PAD_A750_SCOPED_IMPORTS
        room = sizeof(sample->text) - sample->textBytes;
        n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 A750 scoped-imports: submits=%llu skipped_imports=%llu acquires=%llu write_handles=%llu\n",
            __atomic_load_n(&opd2404_scoped_maintenance[0], __ATOMIC_RELAXED),
            __atomic_load_n(&opd2404_scoped_maintenance[1], __ATOMIC_RELAXED),
            __atomic_load_n(&opd2404_scoped_maintenance[2], __ATOMIC_RELAXED),
            __atomic_load_n(&opd2404_scoped_maintenance[3], __ATOMIC_RELAXED));
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
#endif
#ifdef XNU_PAD_A750_BATCH_RETIRE
        room = sizeof(sample->text) - sample->textBytes;
        n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 A750 retire-groups: jobs=%llu vm_acquires=%llu\n",
            __atomic_load_n(&opd2404_gpu_retire_groups[0], __ATOMIC_RELAXED),
            __atomic_load_n(&opd2404_gpu_retire_groups[1], __ATOMIC_RELAXED));
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
#endif
    }
    if (opd2404_swap_queue && opd2404_display_queue_events && sample->sequence % 8 == 1) {
        size_t room = sizeof(sample->text) - sample->textBytes;
        int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 A750 swap-queue: sampled=%llu overlapping=%llu after_latch_us=%llu validated_to_submit_us=%llu max_depth=%llu timing_queries=%u queue_clears=%u discarded=%u history_capacity=%u history_skipped=%llu committed=%llu next_queued=%llu current_changed=%llu\n",
            opd2404_swap_queue[0], opd2404_swap_queue[1], opd2404_swap_queue[2],
            opd2404_swap_queue[3], opd2404_swap_queue[4],
            __atomic_load_n(&opd2404_display_queue_events[0], __ATOMIC_RELAXED),
            __atomic_load_n(&opd2404_display_queue_events[1], __ATOMIC_RELAXED),
            __atomic_load_n(&opd2404_display_queue_events[2], __ATOMIC_RELAXED),
            &native_legacy_ring_cap ? native_legacy_ring_cap : 0,
            &opd2404_swap_history_skipped ? __atomic_load_n(&opd2404_swap_history_skipped, __ATOMIC_RELAXED) : 0,
            opd2404_committed_swaps ? opd2404_committed_swaps[0] : 0,
            opd2404_committed_swaps ? opd2404_committed_swaps[1] : 0,
            opd2404_committed_swaps ? opd2404_committed_swaps[2] : 0);
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
    }
    if (sample->sequence % 8 == 4) {
        size_t room = sizeof(sample->text) - sample->textBytes;
        int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 A750 table-switch: aperture=%u scm=%08x check=%08x mode=%u cp=%u cpu=%u steps=%x,%x,%x,%x,%x fence=%u sleeps=%u timeouts=%u\n",
            native_adreno_cp_aperture[0], native_adreno_cp_aperture[1], native_adreno_cp_aperture[2],
            native_adreno_cp_aperture[3], native_adreno_table_switches[0], native_adreno_table_switches[1],
            native_adreno_cp_check[0], native_adreno_cp_check[1], native_adreno_cp_check[2],
            native_adreno_cp_check[3], native_adreno_cp_check[4], native_adreno_cp_check[5],
            __atomic_load_n(&padGpuIdleSleeps, __ATOMIC_RELAXED), __atomic_load_n(&padGpuIdleTimeouts, __ATOMIC_RELAXED));
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
    }
    if (sample->sequence % 8 == 7) {
        size_t room = sizeof(sample->text) - sample->textBytes;
        int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 fence queries: unavailable=%u busy_lock=%u sampled=%u unknown=%u\n"
            "OPD2404 A750 display-wake: armed=%u delivered=%u consumed=%u clean_worker=%u clean_inline=%u clean_crossed=%u soft_consumed=%llu dispatch_us=%llu dispatch_crossed=%llu gate_ready=%u gate_retry=%u\n",
            padFenceQueries[0], padFenceQueries[1], padFenceQueries[2], padFenceQueries[3],
            opd2404_gpu_fence_wakeups ? __atomic_load_n(&opd2404_gpu_fence_wakeups[0], __ATOMIC_RELAXED) : 0,
            opd2404_gpu_fence_wakeups ? __atomic_load_n(&opd2404_gpu_fence_wakeups[1], __ATOMIC_RELAXED) : 0,
            &opd2404_gpu_fence_snapshots ? __atomic_load_n(&opd2404_gpu_fence_snapshots, __ATOMIC_RELAXED) : 0,
            opd2404_scanout_clean_frames ? __atomic_load_n(&opd2404_scanout_clean_frames[0], __ATOMIC_RELAXED) : 0,
            opd2404_scanout_clean_frames ? __atomic_load_n(&opd2404_scanout_clean_frames[1], __ATOMIC_RELAXED) : 0,
            opd2404_scanout_clean_frames ? __atomic_load_n(&opd2404_scanout_clean_frames[2], __ATOMIC_RELAXED) : 0,
            opd2404_fence_dispatch ? __atomic_load_n(&opd2404_fence_dispatch[0], __ATOMIC_RELAXED) : 0,
            opd2404_fence_dispatch ? __atomic_load_n(&opd2404_fence_dispatch[1], __ATOMIC_RELAXED) : 0,
            opd2404_fence_dispatch ? __atomic_load_n(&opd2404_fence_dispatch[2], __ATOMIC_RELAXED) : 0,
            opd2404_fence_gate ? __atomic_load_n(&opd2404_fence_gate[0], __ATOMIC_RELAXED) : 0,
            opd2404_fence_gate ? __atomic_load_n(&opd2404_fence_gate[1], __ATOMIC_RELAXED) : 0);
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
    }
#endif
#if defined(XNU_PAD_A750_GMU_FIRMWARE)
    if (padGpuCache.stage && sample->sequence % 16 == 9) {
        const auto &s = padGpuCache;
        size_t room = sizeof(sample->text) - sample->textBytes;
        int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 A750 system-cache: stage=%u version=%08x banks=%u config=%08x ways=%08x writes=%08x before=%08x after=%08x gbif=%08x,%08x bank=%u offset=%03x observed=%08x htw_stage=%u htw_config=%08x htw_after=%08x htw_bank=%u htw_offset=%x htw_observed=%08x\n",
            s.stage, s.version, s.banks, s.config, s.ways, s.writeMask, s.before, s.after, s.route[0], s.route[1],
            s.bank, s.offset, s.observed, padGpuHtwCache.stage, padGpuHtwCache.config, padGpuHtwCache.after,
            padGpuHtwCache.bank, padGpuHtwCache.offset, padGpuHtwCache.observed);
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
    }
#endif
    if (__atomic_load_n(&padWifiPowerReady, __ATOMIC_ACQUIRE) && sample->sequence % 8 == 4) {
        const auto &w = padWifiPower;
        size_t room = sizeof(sample->text) - sample->textBytes;
        int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 WiFi power: step=%u rails=%u gdsc=%08x,%08x clocks=%x phy=%x root=%08x ltssm=%x ep=%08x bar=%08x mhi=%08x bhi=%x ee=%x bank=%u slot=%u sid=%08x,%08x,%08x\n",
            w.step, w.rails, w.core, w.domain, w.clocks, w.phy, w.root, w.ltssm, w.endpoint, w.bar, w.version, w.bhi, w.ee, w.bank, w.slot, w.sidRoot, w.sidRadio, w.sidConfig);
        if (n > 0 && static_cast<size_t>(n) < room) sample->textBytes += n;
    }
#if defined(XNU_PAD_WIFI_STACK)
    if (sample->sequence % 4 == 2)
        sample->textBytes += opd2404_wifi_report(sample->text + sample->textBytes, sizeof(sample->text) - sample->textBytes);
#endif
    if (opd2404_panel_mode && sample->sequence % 8 == 3) {
        const unsigned stage = __atomic_load_n(&opd2404_panel_mode[0], __ATOMIC_ACQUIRE);
        const unsigned hz = stage == 4 || stage == 5 ? __atomic_load_n(&opd2404_panel_mode[1], __ATOMIC_RELAXED) : 0;
        const unsigned left = __atomic_load_n(&opd2404_panel_mode[2], __ATOMIC_RELAXED);
        const unsigned right = __atomic_load_n(&opd2404_panel_mode[3], __ATOMIC_RELAXED);
        size_t room = sizeof(sample->text) - sample->textBytes;
        if (stage && stage == __atomic_load_n(&opd2404_panel_mode[0], __ATOMIC_ACQUIRE)) {
            int n = snprintf(sample->text + sample->textBytes, room,
                "OPD2404 panel mode: stage=%u hz=%u counters=%u,%u\n", stage, hz, left, right);
            if (n > 0 && static_cast<size_t>(n) < room) sample->textBytes += n;
        }
    }
    // One link per sample keeps the boot trace within its sector budget.
    // Repeat the observation so sequential sectors that wrap retain timing.
    if ((sample->sequence % 12) < 2) {
        unsigned i = sample->sequence % 2;
        const auto &panel = padPanelRegisters[0];
        const unsigned mdssSamples = __atomic_load_n(&panel.mdssAhbSamples, __ATOMIC_ACQUIRE);
        if (mdssSamples) {
            const size_t room = sizeof(sample->text) - sample->textBytes;
            const int n = snprintf(sample->text + sample->textBytes, room,
                "OPD2404 panel AHB: samples=%u before=%08x after=%08x\n",
                mdssSamples, panel.mdssAhb[0], mdssSamples == 2 ? panel.mdssAhb[1] : 0);
            if (n > 0 && static_cast<size_t>(n) < room) sample->textBytes += n;
        }
        if (__atomic_load_n(&panel.timingReady, __ATOMIC_ACQUIRE)) {
            size_t room = sizeof(sample->text) - sample->textBytes;
            int n = snprintf(sample->text + sample->textBytes, room,
                "OPD2404 timing: link=%u h=%08x period=%u vstart=%u vend=%u fetch=%u config=%08x dsi=%08x frames=%u ticks=%llu"
                " vpulse=%08x hctl=%08x config2=%08x data_hctl=%08x active_h=%08x db=%u\n",
                i, panel.hsync[i], panel.period[i], panel.vstart[i], panel.vend[i], panel.fetch[i],
                panel.config[i], panel.hosts[i].total, panel.lastFrame[i] - panel.firstFrame[i], panel.elapsedTicks,
                panel.vpulse[i], panel.hctl[i], panel.config2[i], panel.dataHctl[i], panel.hosts[i].activeH, panel.hosts[i].doubleBuffer);
            if (n > 0 && static_cast<size_t>(n) < room) sample->textBytes += n;
        }
    }
    // Use distinct sectors for the command-host registers so the existing
    // timing record and the IRQ/presentation evidence still have space.
    const unsigned panelSlot = sample->sequence % 12;
    if (panelSlot == 2 || panelSlot == 3) {
        const unsigned i = panelSlot - 2;
        const auto &panel = padPanelRegisters[0];
        if (__atomic_load_n(&panel.timingReady, __ATOMIC_ACQUIRE)) {
            const auto &host = panel.hosts[i];
            const auto &lp = host.lp;
            if (lp.version && lp.version != UINT32_MAX) {
                const size_t room = sizeof(sample->text) - sample->textBytes;
                const int n = snprintf(sample->text + sample->textBytes, room,
                    "OPD2404 DSI LP: link=%u hw=%08x ctrl=%08x video=%08x dma=%08x fifo_ctrl=%08x trig=%08x"
                    " lane_status=%08x lane_ctrl=%08x schedule=%08x clk_ctrl=%08x split=%08x\n",
                    i, lp.version, host.control, lp.video, lp.dma, lp.fifoControl, lp.trigger,
                    lp.laneStatus, lp.laneControl, lp.schedule, lp.clockControl, lp.splitLink);
                if (n > 0 && static_cast<size_t>(n) < room) sample->textBytes += n;
            }
        }
    }
    if (panelSlot == 4) {
        const auto &vfp = padPanelRegisters[0].vfp;
        const unsigned stage = __atomic_load_n(&vfp.stage, __ATOMIC_ACQUIRE);
        if (stage) {
            const size_t room = sizeof(sample->text) - sample->textBytes;
            const int n = snprintf(sample->text + sample->textBytes, room,
                "OPD2404 VFP: stage=%u lines=%u first=%u attempts=%u valid=%u rejected=%u common=%u"
                " common_frames=%u max_skew=%u max_read_ns=%llu common_span_ns=%llu\n",
                stage, vfp.lines, vfp.first, vfp.attempts, vfp.valid, vfp.rejected, vfp.common,
                vfp.commonFrames, vfp.maxSkew, vfp.maxReadNs, vfp.commonSpanNs);
            if (n > 0 && static_cast<size_t>(n) < room) sample->textBytes += n;
        }
    }
    sample->textBytes += opd2404_pogo_report(sample->text + sample->textBytes,
        sizeof(sample->text) - sample->textBytes);
#if defined(XNU_PAD_A750_GRAPHICS)
    if (sample->sequence % 16 == 10) {
        unsigned largest = 0;
        for (unsigned i = 1; i < 24; ++i)
            if (native_adreno_import_owners[i][1] > native_adreno_import_owners[largest][1]) largest = i;
        const size_t room = sizeof(sample->text) - sample->textBytes;
        const int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 surface-cache: owner_pid=%u owner_kib=%u owner_count=%u total_imports=%u total_kib=%u created=%u\n",
            native_adreno_import_owners[largest][0], native_adreno_import_owners[largest][1],
            native_adreno_import_owners[largest][2], native_adreno_import_memory[0],
            native_adreno_import_memory[1], native_adreno_import_memory[3]);
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
    }
#endif
    if (sample->sequence % 16 == 6) {
        uint64_t spinTicks = 0, spinNs = 0;
        for (unsigned slot = 0; slot < kSlots; ++slot)
            spinTicks += gSlotSpin[slot].ticks;
        absolutetime_to_nanoseconds(spinTicks, &spinNs);
        const size_t room = sizeof(sample->text) - sample->textBytes;
        const int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 storage-wait: interrupt_mode=%u irqs=%llu sleeps=%llu timeouts=%llu frame_writes=%u frame_blocks=%u frames=%u"
            " spin_budget_us=%u spin_ms=%llu under50=%llu under100=%llu under200=%llu under400=%llu over400=%llu\n",
            native_ufs_irq_mode, native_ufs_irqs, native_ufs_irq_sleeps, gIrqTimeouts, padFrameWrites, padFrameBlocks, padCapturedFrames,
            gSpinUs, spinNs / 1000000, gWaitRange[0], gWaitRange[1], gWaitRange[2], gWaitRange[3], gWaitRange[4]);
        if (n > 0 && size_t(n) < room) sample->textBytes += n;
    }
#ifdef XNU_PAD_IRIS33
    if (sample->sequence % 16 == 1)
        sample->textBytes += opd2404_iris33_report(sample->text + sample->textBytes, sizeof(sample->text) - sample->textBytes);
#endif
    if (opd2404_board_clock_report && sample->sequence % 16 == 2)
        sample->textBytes += opd2404_board_clock_report(sample->text + sample->textBytes, sizeof(sample->text) - sample->textBytes);
#ifdef XNU_PAD_BLUETOOTH
    if (sample->sequence % 4 == 0)
        sample->textBytes += opd2404_bluetooth_report(sample->text + sample->textBytes, sizeof(sample->text) - sample->textBytes);
#endif
    if (opd2404_backlight_report && sample->sequence % 8 == 6)
        sample->textBytes += opd2404_backlight_report(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    if (opd2404_platform_sleep_report && sample->sequence % 8 == 2)
        sample->textBytes += opd2404_platform_sleep_report(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    if (opd2404_pmic_report && sample->sequence % 4 == 1)
        sample->textBytes += opd2404_pmic_report(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    if (opd2404_charger_report && sample->sequence % 8 == 4)
        sample->textBytes += opd2404_charger_report(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    if (opd2404_power_button_report)
        sample->textBytes += opd2404_power_button_report(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    if (opd2404_display_power_report)
        sample->textBytes += opd2404_display_power_report(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    if (opd2404_flip_stats) {
        const size_t room = sizeof(sample->text) - sample->textBytes;
        const int n = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 flip: stage=%u submitted=%u latched=%u slow=%u latch_us=%u views=%u:%u map_us=%u flush_us=%u direct=%u polls=%u scanline_waits=%u\n",
            opd2404_flip_stats[0], opd2404_flip_stats[1], opd2404_flip_stats[2],
            opd2404_flip_stats[3], opd2404_flip_stats[4],
            opd2404_source_views ? opd2404_source_views[0] : 0,
            opd2404_source_views ? opd2404_source_views[1] : 0,
            opd2404_source_views ? opd2404_source_views[2] : 0,
            opd2404_source_views ? opd2404_source_views[3] : 0,
            &opd2404_direct_latches ? __atomic_load_n(&opd2404_direct_latches, __ATOMIC_RELAXED) : 0,
            opd2404_latch_poll ? __atomic_load_n(&opd2404_latch_poll[0], __ATOMIC_RELAXED) : 0,
            opd2404_latch_poll ? __atomic_load_n(&opd2404_latch_poll[1], __ATOMIC_RELAXED) : 0);
        if (n > 0 && static_cast<size_t>(n) < room) sample->textBytes += n;
    }
    if (opd2404_gop_flush_stats && sample->sequence % 4 == 1) {
        const auto bulk = __atomic_load_n(&opd2404_gop_flush_stats[0], __ATOMIC_RELAXED);
        const auto legacy = __atomic_load_n(&opd2404_gop_flush_stats[1], __ATOMIC_RELAXED);
        if (bulk || legacy) {
            const size_t room = sizeof(sample->text) - sample->textBytes;
            const int n = snprintf(sample->text + sample->textBytes, room,
                "OPD2404 GOP source cache: bulk=%llu legacy=%llu declined=%llu bytes=%llu total_us=%llu\n",
                (unsigned long long)bulk, (unsigned long long)legacy,
                (unsigned long long)__atomic_load_n(&opd2404_gop_flush_stats[2], __ATOMIC_RELAXED),
                (unsigned long long)__atomic_load_n(&opd2404_gop_flush_stats[3], __ATOMIC_RELAXED),
                (unsigned long long)__atomic_load_n(&opd2404_gop_flush_stats[4], __ATOMIC_RELAXED));
            if (n > 0 && static_cast<size_t>(n) < room) sample->textBytes += n;
        }
    }
    // SPI handoff registers are fixed after startup. Keep the live finger
    // timestamps every sample and leave room for the GPU submit timings.
    sample->textBytes += opd2404_touch_report(sample->text + sample->textBytes,
        sizeof(sample->text) - sample->textBytes, sample->sequence % 8 == 0);
    // Keep live client fences ahead of the one-time firmware reports in each 4 KiB record.
#if defined(XNU_PAD_A750_GRAPHICS)
    if (__atomic_load_n(&padA750GraphicsReady, __ATOMIC_ACQUIRE) && sample->textBytes) {
        uint32_t closed = 0, issued = 0, completed = 0;
        const uint32_t opened = native_adreno_publish_stats(&closed);
        const bool fence = native_adreno_fences(&issued, &completed);
        const size_t capacity = sizeof(sample->text) - sample->textBytes;
        const unsigned cacheStage = __atomic_load_n(&padCoherenceStage, __ATOMIC_ACQUIRE);
        const uint32_t emptyCounts[2][3] = {};
        const auto *cacheCounts = cacheStage ? padCoherenceCounts : emptyCounts;
        const int bytes = snprintf(sample->text + sample->textBytes, capacity,
            "OPD2404 A750 graphics-progress: clients=%u:%u known_fence=%u fence=%u:%u\n"
            "OPD2404 A750 dvfs: stage=%u level=%u peak_mhz=%u busy_pct=%u temp_deci_c=%d changes=%u errors=%u bcl=%u bcl_error=%x display_boosts=%u gx_active_mhz=%u gx_peak_mhz=%u gx_samples=%u ab_state=%u ab_votes=%u\n"
            "OPD2404 A750 coherence: stage=%u nc=%u:%u:%u wb=%u:%u:%u words=1024 dirty_lines=64 import_nc_old=%u import_wb_fresh=%u imported_read=%u read_maps=%llu read_bytes=%llu\n",
            opened, closed, fence, issued, completed, __atomic_load_n(&padDcvsState, __ATOMIC_RELAXED), native_gpu_dcvs[1],
            __atomic_load_n(&padDcvsPeakMHz, __ATOMIC_RELAXED), __atomic_load_n(&padDcvsBusy, __ATOMIC_RELAXED),
            __atomic_load_n(&padDcvsTemperature, __ATOMIC_RELAXED), native_gpu_dcvs[2], native_gpu_dcvs[3],
            __atomic_load_n(&padDcvsBcl, __ATOMIC_RELAXED), __atomic_load_n(&padDcvsBclError, __ATOMIC_RELAXED),
            __atomic_load_n(&padDisplayBoosts, __ATOMIC_RELAXED),
            __atomic_load_n(&padRbbmCyclesMHz, __ATOMIC_RELAXED), __atomic_load_n(&padRbbmPeakMHz, __ATOMIC_RELAXED),
            __atomic_load_n(&padRbbmActiveSamples, __ATOMIC_RELAXED),
            padGpuAverageBwState, padGpuAverageBwVotes,
            cacheStage, cacheCounts[0][0], cacheCounts[0][1], cacheCounts[0][2],
            cacheCounts[1][0], cacheCounts[1][1], cacheCounts[1][2],
            cacheStage ? padImportObserved[0] : 0, cacheStage ? padImportObserved[1] : 0,
            __atomic_load_n(&opd2404_import_read_snoops, __ATOMIC_ACQUIRE),
            __atomic_load_n(&opd2404_snooped_imports[0], __ATOMIC_RELAXED),
            __atomic_load_n(&opd2404_snooped_imports[1], __ATOMIC_RELAXED));
        if (bytes > 0 && static_cast<size_t>(bytes) < capacity)
            sample->textBytes += static_cast<uint32_t>(bytes);
        const size_t room = sizeof(sample->text) - sample->textBytes;
        const int memoryBytes = snprintf(sample->text + sample->textBytes, room,
            "OPD2404 A750 memory: live_mib=%u peak_mib=%u alloc_failed=%u alloc_status=%08x "
            "imports_kib=%u peak_imports_kib=%u import_failed=%llu import_status=%08x import_stage=%u import_bytes=%llu wc_skip=%llu cached_kib=%llu read_import_kib=%llu write_import_kib=%llu\n",
            native_adreno_bo_memory[4], native_adreno_bo_memory[5], native_adreno_bo_memory[2],
            native_adreno_bo_memory[3], native_adreno_import_memory[1], native_adreno_import_memory[2],
            static_cast<unsigned long long>(native_adreno_import_diag[1]), static_cast<unsigned>(native_adreno_import_diag[2]),
            static_cast<unsigned>(native_adreno_import_diag[3]), static_cast<unsigned long long>(native_adreno_import_diag[4]),
            static_cast<unsigned long long>(native_adreno_maint_kind[1][2]),
            static_cast<unsigned long long>(native_adreno_maint_kind[2][1]),
            static_cast<unsigned long long>(native_adreno_maint_kind[4][1]),
            static_cast<unsigned long long>(native_adreno_maint_kind[5][1]));
        if (memoryBytes > 0 && static_cast<size_t>(memoryBytes) < room) sample->textBytes += memoryBytes;
        if (native_legacy_formats) {
            // Indices follow GopFramebuffer's native_legacy_formats ABI.
            const volatile uint32_t *f = native_legacy_formats;
            const size_t room = sizeof(sample->text) - sample->textBytes;
            const int count = snprintf(sample->text + sample->textBytes, room,
                "OPD2404 A750 scanout-formats: bgra=%u compressed_bgra=%u rgba16f=%u "
                "refused=%u last_refused=%08x direct=%u gpu_offers=%u,%u cpu=%u,%u\n",
                f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9]);
            if (count > 0 && static_cast<size_t>(count) < room)
                sample->textBytes += static_cast<uint32_t>(count);
        }
        // Read the upstream cumulative job and submission counters at the same
        // cadence as presentation_time. The driver already maintains them.
        if (sample->sequence % 4 == 2) {
            const auto *j = native_adreno_job_time;
            const auto *u = native_adreno_submit_us;
            const uint64_t activity = __atomic_load_n(&padGpuObservedBusyMs, __ATOMIC_RELAXED);
            const size_t available = sizeof(sample->text) - sample->textBytes;
            const int bytes = snprintf(sample->text + sample->textBytes, available,
                "OPD2404 A750 job-time: timed=%u cp_stamped=%u over_8ms=%u over_16ms=%u over_33ms=%u over_100ms=%u observed_ms=%u busy_ms=%u\n"
                "OPD2404 A750 submit-time: count=%llu validate_us=%llu audit_us=%llu mappings_us=%llu log_us=%llu ring_us=%llu total_us=%llu pin_ro_bytes=%llu pin_rw_bytes=%llu\n",
                j[0], j[1], j[2], j[3], j[4], j[5], uint32_t(activity >> 32), uint32_t(activity),
                u[0], u[1], u[2], u[3], u[4], u[5], u[6],
                __atomic_load_n(&opd2404_read_clean_bytes[0], __ATOMIC_RELAXED),
                __atomic_load_n(&opd2404_read_clean_bytes[1], __ATOMIC_RELAXED));
            if (bytes > 0 && static_cast<size_t>(bytes) < available)
                sample->textBytes += static_cast<uint32_t>(bytes);
        }
    }
#endif
    sample->textBytes += padCopyPanelRegisters(sample->text + sample->textBytes,
        sizeof(sample->text) - sample->textBytes);
    const uint64_t copyTicks = &native_legacy_copy_last ? native_legacy_copy_last : 0;
    const uint64_t frequency = PadGunyahWatchdog::frequency();
    if (copyTicks && frequency) {
        const size_t capacity = sizeof(sample->text) - sample->textBytes;
        const int bytes = snprintf(sample->text + sample->textBytes, capacity,
            "OPD2404 GOP copy: last_us=%llu parallel=%u inline_tail=%u bgra_parallel=%u bgra_inline_tail=%u\n",
            static_cast<unsigned long long>(copyTicks * 1000000 / frequency),
            opd2404_pack_workers ? __atomic_load_n(&opd2404_pack_workers[0], __ATOMIC_RELAXED) : 0,
            opd2404_pack_workers ? __atomic_load_n(&opd2404_pack_workers[1], __ATOMIC_RELAXED) : 0,
            opd2404_bgra_workers ? __atomic_load_n(&opd2404_bgra_workers[0], __ATOMIC_RELAXED) : 0,
            opd2404_bgra_workers ? __atomic_load_n(&opd2404_bgra_workers[1], __ATOMIC_RELAXED) : 0);
        if (bytes > 0 && static_cast<size_t>(bytes) < capacity)
            sample->textBytes += bytes;
    }
    if (opd2404_framebuffer_mode_report)
        sample->textBytes += opd2404_framebuffer_mode_report(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    if ((sample->sequence & 7) == 2)
        sample->textBytes += opd2404_copy_tzinit_file_errors(sample->text + sample->textBytes,
            sizeof(sample->text) - sample->textBytes);
    sample->textBytes += opd2404_copy_display_wait_samples(sample->text + sample->textBytes,
        sizeof(sample->text) - sample->textBytes);
    const int a750Status = __atomic_load_n(&padA750Clocks.status, __ATOMIC_ACQUIRE);
    if (a750Status == 1 && sample->textBytes) {
        constexpr char pending[] = "OPD2404 A750 clocks: pending\n";
        if (sizeof(pending) <= sizeof(sample->text) - sample->textBytes) {
            memcpy(sample->text + sample->textBytes, pending, sizeof(pending));
            sample->textBytes += sizeof(pending) - 1;
        }
    } else if (a750Status && sample->textBytes) {
        const size_t capacity = sizeof(sample->text) - sample->textBytes;
        const int bytes = snprintf(sample->text + sample->textBytes, capacity,
            "OPD2404 A750 clocks: status=%d cfg_ahb=%08x memnoc_gfx=%08x snoc_dvm_gfx=%08x "
            "cx=%08x cx_hw=%08x gx=%08x ahb=%08x smmu_vote=%08x gmu=%08x\n",
            a750Status, padA750Clocks.cfg, padA750Clocks.memnoc, padA750Clocks.dvm,
            padA750Clocks.cx, padA750Clocks.cxHardware, padA750Clocks.gx, padA750Clocks.ahb,
            padA750Clocks.smmuVote, padA750Clocks.gmu);
        if (bytes > 0 && static_cast<size_t>(bytes) < capacity)
            sample->textBytes += static_cast<uint32_t>(bytes);
    }
    if (sample->textBytes) {
        const char *reports[] = {
            __atomic_load_n(&padA750RpmhReady, __ATOMIC_ACQUIRE) ? padA750RpmhReport : nullptr,
            __atomic_load_n(&padA750CxReady, __ATOMIC_ACQUIRE) ? padA750CxReport : nullptr,
            __atomic_load_n(&padA750SmmuClockReady, __ATOMIC_ACQUIRE) ? padA750SmmuClockReport : nullptr,
            __atomic_load_n(&padA750SmmuReady, __ATOMIC_ACQUIRE) ? padA750SmmuReport : nullptr,
            __atomic_load_n(&padA750DmaRoutesReady, __ATOMIC_ACQUIRE) ? padA750DmaRoutes : nullptr,
            __atomic_load_n(&padA750DmaBanksReady, __ATOMIC_ACQUIRE) ? padA750DmaBanks : nullptr,
            __atomic_load_n(&padA750GmuClockReady, __ATOMIC_ACQUIRE) ? padA750GmuClockReport : nullptr,
#if defined(XNU_PAD_A750_GMU_DMA)
            __atomic_load_n(&padA750GmuDmaReady, __ATOMIC_ACQUIRE) ? padA750GmuDmaReport : nullptr,
#endif
#if defined(XNU_PAD_A750_GMU_FIRMWARE)
            __atomic_load_n(&padA750GmuFirmwareReady, __ATOMIC_ACQUIRE) ? padA750GmuFirmwareReport : nullptr,
            __atomic_load_n(&padA750HfiReady, __ATOMIC_ACQUIRE) ? padA750HfiReport : nullptr,
            __atomic_load_n(&padA750GxReady, __ATOMIC_ACQUIRE) ? padA750GxReport : nullptr,
            __atomic_load_n(&padA750GpuDmaReady, __ATOMIC_ACQUIRE) ? padA750GpuDmaReport : nullptr,
            __atomic_load_n(&padA750CpReady, __ATOMIC_ACQUIRE) ? padA750CpReport : nullptr,
            __atomic_load_n(&padA750ZapReady, __ATOMIC_ACQUIRE) ? padA750ZapReport : nullptr,
            __atomic_load_n(&padA750BoReady, __ATOMIC_ACQUIRE) ? padA750BoReport : nullptr,
#if defined(XNU_PAD_A750_CLIENT_VM)
            __atomic_load_n(&padA750ClientVmReady, __ATOMIC_ACQUIRE) ? padA750ClientVmReport : nullptr,
#endif
#if defined(XNU_PAD_A750_GRAPHICS)
            __atomic_load_n(&padA750GraphicsReady, __ATOMIC_ACQUIRE) ? padA750GraphicsReport : nullptr,
#endif
#endif
        };
        for (const char *report : reports) {
            if (!report)
                continue;
            const size_t length = strlen(report);
            if (length <= sizeof(sample->text) - sample->textBytes) {
                memcpy(sample->text + sample->textBytes, report, length);
                sample->textBytes += static_cast<uint32_t>(length);
            }
        }
    }
#if defined(XNU_PAD_A750_GMU_DMA)
    const unsigned dmaPhase = __atomic_load_n(&padA750GmuDmaPhase, __ATOMIC_ACQUIRE);
    if (dmaPhase && sample->textBytes) {
        const size_t capacity = sizeof(sample->text) - sample->textBytes;
        const int bytes = snprintf(sample->text + sample->textBytes, capacity,
            "OPD2404 A750 GMU-DMA-phase: step=%u gfsr=%08x fsr=%08x\n", dmaPhase,
            __atomic_load_n(&padA750SmmuGlobalFault, __ATOMIC_ACQUIRE),
            __atomic_load_n(&padA750SmmuContextFault, __ATOMIC_ACQUIRE));
        if (bytes > 0 && static_cast<size_t>(bytes) < capacity)
            sample->textBytes += static_cast<uint32_t>(bytes);
    }
#endif
#if defined(XNU_PAD_A750_GMU_FIRMWARE)
    const unsigned cpPhase = __atomic_load_n(&padA750CpPhase, __ATOMIC_ACQUIRE);
    if (cpPhase && sample->textBytes) {
        const size_t capacity = sizeof(sample->text) - sample->textBytes;
        const int bytes = snprintf(sample->text + sample->textBytes, capacity,
            "OPD2404 A750 CP-phase: step=%u cgc=%08x fsr=%08x clocks=%08x,%08x scm=%d,%d,%u,%d\n", cpPhase,
            __atomic_load_n(&padA750CpCgcStatus, __ATOMIC_RELAXED),
            __atomic_load_n(&padA750GpuContextFault, __ATOMIC_ACQUIRE),
            cpPhase >= 2 ? padA750CpGxClock : 0, cpPhase >= 2 ? padA750CpGxGmuClock : 0,
            cpPhase >= 2 ? padA750CpScmInit : 0, cpPhase >= 2 ? padA750CpScmAvailability : 0,
            cpPhase >= 2 ? padA750CpScmApertureSupported : 0, cpPhase >= 2 ? padA750CpScmAperture : 0);
        if (bytes > 0 && static_cast<size_t>(bytes) < capacity)
            sample->textBytes += static_cast<uint32_t>(bytes);
    }
#endif
    if (!messages || messages->msg_magic != MSG_MAGIC || !messages->msg_bufc)
        return;
    const int size = messages->msg_size;
    const int next = __atomic_load_n(&messages->msg_bufx, __ATOMIC_RELAXED);
    if (size <= 0 || size > MAX_MSG_BSIZE || next < 0 || next >= size)
        return;
    const int capacity = static_cast<int>(sizeof(sample->text) - sample->textBytes);
    const int first = size > capacity ? size - capacity : 0;
    for (int i = first; i < size; ++i) {
        const char value = messages->msg_bufc[(next + i) % size];
        if (value)
            sample->text[sample->textBytes++] = value;
    }
}

static bool padSampleBootTrace(PadBootTraceSample *sample, uint32_t sequence, uint64_t elapsedMs = 0)
{
    sample->sequence = sequence;
    sample->displayStage = &native_legacy_stage ? native_legacy_stage : 0;
    sample->ufsStep = native_ufs_root_step;
    padCopyBootMessages(sample, elapsedMs);
    return hostWrite4k(0, kPadTraceFirst + sequence, 1, sample, true) == kIOReturnSuccess;
}

struct PadDesktopCapture {
    size_t savedPixels;
    uint32_t firstUnlockedFrame;
    unsigned captureAtMs;
    bool watchingUnlocked, savedUnlocked;
};

static bool padWriteBootFrame(PadBootFrameChunk *chunk, uint16_t *pixels, uint64_t token,
    uint32_t sequence, uint32_t &lastFrame, bool resample,
    bool desktopRunning, uint64_t elapsedMs, PadDesktopCapture &desktop)
{
    uint32_t beforeFrame = 0;
    const int before = opd2404_capture_console_state ? opd2404_capture_console_state(&beforeFrame) : 0;
    if (before != 2) desktop.watchingUnlocked = false;
    else if (!desktop.watchingUnlocked) {
        desktop.firstUnlockedFrame = beforeFrame;
        desktop.watchingUnlocked = true;
    }
    uint16_t height = 0;
    uint32_t frame = resample ? 0 : lastFrame;
    if (!opd2404_capture_scanout(pixels, kPadFrameCapacity, kPadFrameWidth, &height, &frame))
        return false;
    uint32_t afterFrame = 0;
    const int after = opd2404_capture_console_state ? opd2404_capture_console_state(&afterFrame) : 0;
    const int state = before == after ? after : 0;
    if (after != 2) desktop.watchingUnlocked = false;
    const bool presentedAfterUnlock = desktopRunning && state == 2 && desktop.watchingUnlocked &&
        static_cast<int32_t>(frame - desktop.firstUnlockedFrame) > 0;
    const size_t pixelCount = static_cast<size_t>(kPadFrameWidth) * height;
    size_t litPixels = 0;
    for (size_t index = 0; index < pixelCount; ++index)
        litPixels += pixels[index] != 0;
    const bool hasNonBlackPixels = litPixels != 0;
    // Preserve the first nonblank post-unlock presentation, even if an earlier
    // lock wallpaper occupied more pixels or the display later goes to sleep.
    const bool atRequestedTime = desktop.captureAtMs && elapsedMs >= desktop.captureAtMs &&
        presentedAfterUnlock && hasNonBlackPixels;
    const bool saveDesktop = atRequestedTime || (!desktop.savedUnlocked && desktopRunning &&
        (presentedAfterUnlock ? hasNonBlackPixels : litPixels > pixelCount / 100 &&
          (!desktop.savedPixels || litPixels >= desktop.savedPixels * 2)));
    const size_t bytes = pixelCount * sizeof(*pixels);
    const uint16_t count = static_cast<uint16_t>((bytes + kPadFrameBlockBytes - 1) / kPadFrameBlockBytes);
    if (!count || count > kPadFrameBufferBytes / sizeof(*chunk)) return false;
    size_t consumed = 0;
    for (uint16_t index = 0; index < count; ++index) {
        auto &record = chunk[index];
        memcpy(record.magic, "PADBTFB2", sizeof(record.magic));
        record.token = token;
        record.generation = sequence;
        record.count = count;
        record.width = kPadFrameWidth;
        record.height = height;
        record.frame = frame;
        record.elapsedMs = elapsedMs;
        record.consoleState = state;
        record.presentedAfterUnlock = presentedAfterUnlock;
        const size_t remaining = bytes - consumed;
        const size_t length = remaining < kPadFrameBlockBytes ? remaining : kPadFrameBlockBytes;
        record.index = index;
        memcpy(record.pixels, reinterpret_cast<const uint8_t *>(pixels) + consumed, length);
        memset(record.pixels + length, 0, sizeof(record.pixels) - length);
        consumed += length;
    }
    // Each snapshot occupies contiguous 4 KiB records. Retain FUA and the generation
    // in every record so an incomplete transfer is rejected by the existing reader.
    auto writeFrame = [&](uint32_t sector) {
        if (hostWrite4k(0, kPadTraceFirst + sector, count, chunk, true) != kIOReturnSuccess) return false;
        ++padFrameWrites;
        padFrameBlocks += count;
        return true;
    };
    if (!writeFrame(kPadFrameFirst) || (saveDesktop && !writeFrame(kPadDesktopFrameFirst))) return false;
    ++padCapturedFrames;
    lastFrame = frame;
    if (saveDesktop) {
        if (atRequestedTime) desktop.captureAtMs = 0;
        desktop.savedPixels = litPixels;
        desktop.savedUnlocked = presentedAfterUnlock;
    }
    return true;
}

static void padRefreshBootWatchdog(void *, wait_result_t)
{
    const unsigned window = PadGunyahWatchdog::diagnosticWindowSeconds();
    const bool resident = PadGunyahWatchdog::desktopKeepaliveRequested();
    constexpr unsigned residentStartupSeconds = 300;
    const uint64_t frequency = PadGunyahWatchdog::frequency();
    if ((window || resident) && frequency && frequency <= UINT32_MAX) {
        const uint64_t deadline = PadGunyahWatchdog::counter() +
            (window ? window : residentStartupSeconds) * frequency;
        while (PadGunyahWatchdog::counter() < deadline || __atomic_load_n(&padDesktopKeepalive, __ATOMIC_ACQUIRE)) {
            if (!PadGunyahWatchdog::refresh())
                break;
            __atomic_add_fetch(&padWatchdogRefreshes, 1, __ATOMIC_RELAXED);
            // A resident boot needs an unlocked console with a presented frame and live desktop processes.
            // This check does not depend on taking screenshots, reading user stacks or writing the trace.
            if (resident && !__atomic_load_n(&padDesktopKeepalive, __ATOMIC_RELAXED) && opd2404_capture_console_state) {
                uint32_t generation = 0;
                if (opd2404_capture_console_state(&generation) == 2 && generation && opd2404_probe_desktop_processes())
                    __atomic_store_n(&padDesktopKeepalive, true, __ATOMIC_RELEASE);
            }
            IOSleep(PadGunyahWatchdog::kRefreshIntervalSeconds * 1000);
        }
    }
    thread_terminate(current_thread());
}

static void padWriteBootTrace(void *context, wait_result_t result)
{
    (void)result;
    auto *sample = static_cast<PadBootTraceSample *>(context);
    const unsigned window = PadGunyahWatchdog::diagnosticWindowSeconds();
    const bool stayInMacos = PadGunyahWatchdog::desktopKeepaliveRequested();
    const uint64_t frequency = PadGunyahWatchdog::frequency();
    const uint64_t start = PadGunyahWatchdog::counter();
    unsigned capture = 0;
    const bool captureEnabled = window && opd2404_capture_scanout &&
        PE_parse_boot_argn("opd2404-scanout-capture", &capture, sizeof(capture)) && capture == 1;
    auto *chunk = captureEnabled ? static_cast<PadBootFrameChunk *>(IOMalloc(kPadFrameBufferBytes)) : nullptr;
    auto *pixels = chunk ? static_cast<uint16_t *>(IOMalloc(kPadFrameCapacity)) : nullptr;
    const uint32_t lastSector = window ? (pixels ? kPadDesktopFrameFirst - 1 : kPadPanicSector - 1) : 160;
    const uint32_t last = stayInMacos ? lastSector - 1 : lastSector;
    // Preserve early startup detail and keep recording after the refresh
    // deadline without expanding the fixed UFS trace window.
    constexpr uint32_t earlySamples = 100;
    constexpr unsigned earlyIntervalMs = 250;
    const unsigned lateDurationMs = (window + 40) * 1000 - earlySamples * earlyIntervalMs;
    const unsigned lateInterval = window > 90
        ? lateDurationMs / (last - earlySamples) : 1000;
    uint32_t lastCapture = 0, lastFrame = 0;
    PadDesktopCapture desktop{};
    unsigned captureSecond = 0;
    if (PE_get_default("opd2404-capture-second", &captureSecond, sizeof(captureSecond)) && captureSecond <= window)
        desktop.captureAtMs = captureSecond * 1000;
    uint32_t sequence = 2;
    for (; sequence <= last; ++sequence) {
        IOSleep(window && sequence > earlySamples ? lateInterval : earlyIntervalMs);
        const uint64_t elapsed = PadGunyahWatchdog::counter() - start;
        if (!padSampleBootTrace(sample, sequence, frequency ? elapsed * 1000 / frequency : 0))
            break;
        // Read the framebuffer again near the end even if the compositor
        // submitted no new frame. The panel itself can still be dark.
        const bool lateSample = sequence >= last - 24;
        const uint32_t captureInterval = lateSample ? 3 : 24;
        const bool desktopRunning = opd2404_desktop_processes_running();
        uint32_t generation = 0;
        const bool timedCapture = pixels && desktop.captureAtMs && frequency &&
            elapsed * 1000 / frequency >= desktop.captureAtMs && opd2404_capture_console_state &&
            opd2404_capture_console_state(&generation) == 2 &&
            (!desktop.watchingUnlocked || generation != desktop.firstUnlockedFrame);
        // A requested desktop capture can only succeed after an unlocked presentation.
        // Keep the regular cadence for a locked or sleeping panel, including first light.
        const bool resample = (desktopRunning && timedCapture) ||
            (desktopRunning && !desktop.savedPixels && (!lastCapture || sequence >= lastCapture + captureInterval)) ||
            (lateSample && (last - sequence) % 8 == 0);
        if (pixels && (resample || !lastCapture || sequence >= lastCapture + captureInterval) &&
            padWriteBootFrame(chunk, pixels, sample->token, sequence, lastFrame, resample,
                              desktopRunning, frequency ? elapsed * 1000 / frequency : 0, desktop))
            lastCapture = sequence;
    }
    // Once resident desktop is active, capture at most one post-window unlocked
    // snapshot and then exit instead of issuing FUA UFS writes every 5 seconds.
    if (stayInMacos && sequence > last && __atomic_load_n(&padDesktopKeepalive, __ATOMIC_ACQUIRE)) {
        const uint64_t elapsed = PadGunyahWatchdog::counter() - start;
        if (padSampleBootTrace(sample, lastSector, frequency ? elapsed * 1000 / frequency : 0) &&
            pixels && !desktop.savedUnlocked)
            padWriteBootFrame(chunk, pixels, sample->token, lastSector, lastFrame, false,
                              opd2404_desktop_processes_running(),
                              frequency ? elapsed * 1000 / frequency : 0, desktop);
    }
    if (pixels)
        IOFree(pixels, kPadFrameCapacity);
    if (chunk)
        IOFree(chunk, kPadFrameBufferBytes);
    IOFree(sample, sizeof(*sample));
    thread_terminate(current_thread());
}

static void padWatchDisplayWait(void *, wait_result_t)
{
    // User VM reads may wait for a page. Keep them off the trace writer and
    // watchdog refresh path.
    IOSleep(32000);
    const unsigned window = PadGunyahWatchdog::diagnosticWindowSeconds();
    unsigned capture = 0;
    PE_parse_boot_argn("opd2404-scanout-capture", &capture, sizeof(capture));
    if (capture || window > 90 || PadGunyahWatchdog::desktopKeepaliveRequested()) {
        for (unsigned elapsed = 32; elapsed < window + 25; elapsed += 16) {
            opd2404_display_wait_snapshot(true);
            IOSleep(16000);
        }
    } else if (!&native_legacy_copy_n || !native_legacy_copy_n) {
        opd2404_display_wait_snapshot(false);
        IOSleep(27500);
        if (!&native_legacy_copy_n || !native_legacy_copy_n)
            opd2404_display_wait_snapshot(false);
    }
    thread_terminate(current_thread());
}

extern "C" void native_ufs_pad_start_boot_trace(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("opd2404-boot-trace", &enabled, sizeof(enabled)) || enabled != 1)
        return;
    if (!gStoreGeometry.valid || gPadBootFirst != kPadBootFirst || gPadBootLast != kPadBootLast)
        return;

    pmap_paddr_t base, end;
    padOutsideEligibleBytes = 0;
    for (unsigned index = 0; arm_vm_outside_range(index, &base, &end); ++index)
        padOutsideEligibleBytes += end - base;

    auto *sample = static_cast<PadBootTraceSample *>(IOMallocZero(sizeof(PadBootTraceSample)));
    if (!sample)
        return;
    const auto *sector = reinterpret_cast<const uint8_t *>(sample);
    const bool fatLeavesTail = hostRead4k(0, kPadBootFirst, 1, sample) == kIOReturnSuccess &&
        sector[510] == 0x55 && sector[511] == 0xaa && sector[11] == 0 && sector[12] == 16 &&
        sector[19] == 0 && sector[20] == 0 && le32(sector + 32) != 0 &&
        le32(sector + 32) <= kPadTraceFirst - kPadBootFirst;
    const bool initialized = fatLeavesTail &&
        hostRead4k(0, kPadTraceFirst, 1, sample) == kIOReturnSuccess &&
        !memcmp(sample->magic, "PADBTINI", sizeof(sample->magic)) && sample->token;
    if (!initialized || !hostLogOpen(kPadTraceFirst + 1, kPadTraceBlocks - 1)) {
        IOFree(sample, sizeof(*sample));
        return;
    }

    unsigned thermalTrace = 0;
    padTraceThermal = PE_get_default("opd2404-thermal-trace", &thermalTrace, sizeof(thermalTrace)) && thermalTrace == 1;
    __atomic_store_n(&padTraceToken, sample->token, __ATOMIC_RELEASE);
    memcpy(sample->magic, "PADBTR01", sizeof(sample->magic));
    padSampleBootTrace(sample, 1);
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(padWriteBootTrace, sample, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    else
        IOFree(sample, sizeof(*sample));
    thread = THREAD_NULL;
    unsigned panelTrace = 0;
    if (PE_get_default("opd2404-panel-register-trace", &panelTrace, sizeof(panelTrace)) ||
        PE_parse_boot_argn("opd2404-panel-register-trace", &panelTrace, sizeof(panelTrace))) {
        if ((panelTrace == 1 || panelTrace == 2) &&
            kernel_thread_start(panelTrace == 1 ? padWatchPanelRegisters : padWatchPanelTiming,
                                nullptr, &thread) == KERN_SUCCESS)
            thread_deallocate(thread);
    }
    thread = THREAD_NULL;
    unsigned desktopMetricsOnly = 0;
    PE_get_default("opd2404-desktop-metrics-only", &desktopMetricsOnly, sizeof(desktopMetricsOnly));
    if (desktopMetricsOnly != 1 && PadGunyahWatchdog::diagnosticWindowSeconds() &&
        kernel_thread_start(padWatchDisplayWait, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
}

extern "C" void native_ufs_pad_start_runtime(void)
{
    if (!gStoreGeometry.valid || gPadBootFirst != kPadBootFirst || gPadBootLast != kPadBootLast)
        return;

    thread_t thread = THREAD_NULL;
    if ((PadGunyahWatchdog::diagnosticWindowSeconds() || PadGunyahWatchdog::desktopKeepaliveRequested()) &&
        kernel_thread_start(padRefreshBootWatchdog, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);

    unsigned wifi = 0;
    if (PE_get_default("opd2404-wifi-pcie", &wifi, sizeof(wifi)) && (wifi >= 1 && wifi <= 4))
        padObserveWifiPcie();
    unsigned clocks = 0, activate = 0;
    const bool startGpu = (PE_parse_boot_argn("opd2404-a750-clock-observe", &clocks, sizeof(clocks)) && clocks == 1) ||
        (PE_parse_boot_argn("opd2404-a750-cx-activate", &activate, sizeof(activate)) && activate == 1);
    if (startGpu)
        __atomic_store_n(&padA750Clocks.status, 1, __ATOMIC_RELEASE);
    native_ufs_pad_start_boot_trace();

    opd2404_start_watchdog_service();
    thread = THREAD_NULL;
    if ((wifi >= 2 && wifi <= 4) && padWifiPcie.stage == 1 &&
        kernel_thread_start(padWifiPowerThread, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    opd2404_touch_start();
#ifdef XNU_PAD_IRIS33
    opd2404_iris33_start(gHost.smmu);
#endif
    if (startGpu) {
        thread = THREAD_NULL;
        if (kernel_thread_start(padObserveA750Clocks, nullptr, &thread) == KERN_SUCCESS)
            thread_deallocate(thread);
        else
            __atomic_store_n(&padA750Clocks.status, -3, __ATOMIC_RELEASE);
    }
}
