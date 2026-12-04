// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLocks.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOCommandGate.h>
#include <libkern/c++/OSArray.h>
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool);
extern "C" uint32_t opd2404_vblank_stats[6];
extern "C" { uint32_t opd2404_gpu_fence_wakeups[2]; }
extern "C" { uint32_t opd2404_gpu_fence_snapshots; }
extern "C" { uint64_t opd2404_fence_dispatch[3]; }
extern "C" { uint32_t opd2404_fence_gate[2]; }
extern "C" { uint64_t opd2404_swap_queue[5]; }
extern "C" { uint64_t opd2404_swap_history_skipped; }
extern "C" { uint64_t opd2404_committed_swaps[3]; }
extern "C" { uint64_t opd2404_dpu_retire_stats[3]; }
extern "C" { uint64_t opd2404_dpu_recovery_stats[4]; }

// The inherited SMMU domain and its IOVA slots outlive any display instance.
// An unresolved translation retains its existing preparation through reboot.
struct PadDpuPinnedSlot { IOMemoryDescriptor *memory; OSObject *surface; };
static PadDpuPinnedSlot padDpuPinnedSlots[4];

#if PAD_DPU_COMMIT_ACTIVE
extern "C" int opd2404_dpu_overlap_mode;
static bool padOverlapEnabled() {
    return __atomic_load_n(&opd2404_dpu_overlap_mode, __ATOMIC_RELAXED) != 0;
}

static bool padSerializeSwapQueue(void *, void *, OSSerialize *serializer) {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const struct { const char *key; uint64_t value; } fields[] = {
        {"UptimeNS", ns},
        {"OverlapEnabled", padOverlapEnabled()},
        {"Activated", __atomic_load_n(&opd2404_committed_swaps[0], __ATOMIC_RELAXED)},
        {"NextQueuedAtLatch", __atomic_load_n(&opd2404_committed_swaps[1], __ATOMIC_RELAXED)},
        {"OwnerChanged", __atomic_load_n(&opd2404_committed_swaps[2], __ATOMIC_RELAXED)},
    };
    OSSharedPtr<OSDictionary> sample(OSDictionary::withCapacity(sizeof(fields) / sizeof(fields[0])), OSNoRetain);
    if (!sample) return false;
    for (const auto &field : fields) {
        OSSharedPtr<OSNumber> value(OSNumber::withNumber(field.value, 64), OSNoRetain);
        if (!value || !sample->setObject(field.key, value.get())) return false;
    }
    return sample->serialize(serializer);
}
#else
static bool padOverlapEnabled() { return false; }
#endif

// Only the primary framebuffer gate publishes classified direct latches.
static uint32_t padScanoutGeneration;

// Bounded, boot-window diagnostics. The primary display workloop is the only
// writer. An IORegistry reader snapshots the aggregates before allocating any
// objects, so reading them never takes the display gate or touches registers.
static constexpr uint32_t padTimingBinUpperUs[] = {
    250, 500, 1000, 2000, 4000, 6000, 8334, 10000, 12500, 16667, 25000, 33334, 50000, 100000, 250000,
};
static constexpr unsigned padTimingBinCount = sizeof(padTimingBinUpperUs) / sizeof(*padTimingBinUpperUs) + 1;
enum PadTimingMetric : unsigned {
    AcceptToFirstFence, FirstFenceToReadyObserved, ReadyObservedToProgram, SubmitToProgram,
    ProgramToLatchObserved, AcceptToLatchObserved, LatchObservedGap, FirstFenceAttemptToKnown,
    FenceSnapshotToGate, PadTimingMetricCount,
};
static constexpr const char *padTimingNames[] = {
    "AcceptToFirstFenceUS", "FirstFenceToReadyObservedUS", "ReadyObservedToProgramUS", "SubmitToProgramUS",
    "ProgramToLatchObservedUS", "AcceptToLatchObservedUS", "LatchObservedGapUS", "FirstFenceAttemptToKnownUS",
    "FenceSnapshotToGateUS",
};
static_assert(sizeof(padTimingNames) / sizeof(*padTimingNames) == PadTimingMetricCount);
struct PadFrameTimingPath {
    uint64_t programmed, latched, aborted;
    uint64_t readyFrameObservations, firstRefreshAfterReady;
    uint64_t hist[PadTimingMetricCount][padTimingBinCount];
};
static struct {
    uint32_t generation;
    uint64_t startUs, endUs;
    PadFrameTimingPath path[2];   // Board DPU direct, then board-owned copied buffers.
} padFrameTimingStats;

static void padTimingBeginUpdate() {
    __atomic_fetch_add(&padFrameTimingStats.generation, 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static void padTimingEndUpdate() {
    __atomic_fetch_add(&padFrameTimingStats.generation, 1u, __ATOMIC_RELEASE);
}

static void padTimingBin(uint64_t (&hist)[padTimingBinCount], uint64_t start, uint64_t end) {
    if (!start || end < start) return;
    const uint64_t us = end - start;
    unsigned low = 0, high = padTimingBinCount - 1;
    while (low < high) {
        const unsigned mid = (low + high) / 2;
        if (us > padTimingBinUpperUs[mid]) low = mid + 1;
        else high = mid;
    }
    __atomic_fetch_add(&hist[low], 1ull, __ATOMIC_RELAXED);
}

static bool padSerializeFrameTiming(void *, void *, OSSerialize *serializer) {
    uint64_t uptime = 0, startUs = 0, endUs = 0;
    PadFrameTimingPath paths[2];
    bool stable = false;
    for (unsigned attempt = 0; attempt < 3 && !stable; ++attempt) {
        const auto generation = __atomic_load_n(&padFrameTimingStats.generation, __ATOMIC_ACQUIRE);
        if (generation & 1) continue;
        absolutetime_to_nanoseconds(mach_absolute_time(), &uptime);
        startUs = __atomic_load_n(&padFrameTimingStats.startUs, __ATOMIC_RELAXED);
        endUs = __atomic_load_n(&padFrameTimingStats.endUs, __ATOMIC_RELAXED);
        for (unsigned p = 0; p < 2; ++p) {
            const auto &source = padFrameTimingStats.path[p];
            auto &dest = paths[p];
            dest.programmed = __atomic_load_n(&source.programmed, __ATOMIC_RELAXED);
            dest.latched = __atomic_load_n(&source.latched, __ATOMIC_RELAXED);
            dest.aborted = __atomic_load_n(&source.aborted, __ATOMIC_RELAXED);
            dest.readyFrameObservations = __atomic_load_n(&source.readyFrameObservations, __ATOMIC_RELAXED);
            dest.firstRefreshAfterReady = __atomic_load_n(&source.firstRefreshAfterReady, __ATOMIC_RELAXED);
            for (unsigned h = 0; h < PadTimingMetricCount; ++h)
                for (unsigned b = 0; b < padTimingBinCount; ++b)
                    dest.hist[h][b] = __atomic_load_n(&source.hist[h][b], __ATOMIC_RELAXED);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        stable = __atomic_load_n(&padFrameTimingStats.generation, __ATOMIC_RELAXED) == generation;
    }
    if (!stable || !startUs) return false;
    auto setNumber = [](OSDictionary *dict, const char *key, uint64_t value) {
        OSSharedPtr<OSNumber> number(OSNumber::withNumber(value, 64), OSNoRetain);
        return number && dict->setObject(key, number.get());
    };
    auto appendNumber = [](OSArray *array, uint64_t value) {
        OSSharedPtr<OSNumber> number(OSNumber::withNumber(value, 64), OSNoRetain);
        return number && array->setObject(number.get());
    };
    OSSharedPtr<OSDictionary> sample(OSDictionary::withCapacity(7), OSNoRetain);
    OSSharedPtr<OSArray> bounds(OSArray::withCapacity(padTimingBinCount - 1), OSNoRetain);
    if (!sample || !bounds || !setNumber(sample.get(), "Version", 1) ||
        !setNumber(sample.get(), "UptimeNS", uptime) || !setNumber(sample.get(), "StartedUptimeNS", startUs * 1000) ||
        !setNumber(sample.get(), "WindowEndUptimeNS", endUs * 1000)) return false;
    for (const auto upper : padTimingBinUpperUs)
        if (!appendNumber(bounds.get(), upper)) return false;
    if (!sample->setObject("BinUpperUS", bounds.get())) return false;
    for (unsigned p = 0; p < 2; ++p) {
        OSSharedPtr<OSDictionary> path(OSDictionary::withCapacity(5 + PadTimingMetricCount), OSNoRetain);
        const auto &values = paths[p];
        if (!path || !setNumber(path.get(), "Programmed", values.programmed) ||
            !setNumber(path.get(), "Latched", values.latched) || !setNumber(path.get(), "Aborted", values.aborted) ||
            !setNumber(path.get(), "ReadyFrameObservations", values.readyFrameObservations) ||
            !setNumber(path.get(), "FirstRefreshAfterReadyObserved", values.firstRefreshAfterReady)) return false;
        for (unsigned h = 0; h < PadTimingMetricCount; ++h) {
            OSSharedPtr<OSArray> histogram(OSArray::withCapacity(padTimingBinCount), OSNoRetain);
            if (!histogram) return false;
            for (const auto count : values.hist[h])
                if (!appendNumber(histogram.get(), count)) return false;
            if (!path->setObject(padTimingNames[h], histogram.get())) return false;
        }
        if (!sample->setObject(p == 0 ? "Direct" : "Copied", path.get())) return false;
    }
    return sample->serialize(serializer);
}

// The stock display controller has one level summary (SPI 83). Subscribe to
// its left INTF vblank only. CTL completion still requires both DSI links.
static constexpr unsigned padDisplayIntid = 32 + 83, padLeftVblank = 1u << 27;
static struct {
    IOSimpleLock *lock;
    IOTimerEventSource *source;
    IOTimerEventSource *fenceTimer;
    IOInterruptEventSource *fenceSource;
    IOCommandGate *fenceGate;
    IOWorkLoop *fenceLoop;
    OSObject *fenceDisplay;
    const OriginalLegacySwapRequest *fenceOwner;
    uint64_t nextWait, activeWait;
    uint32_t fenceTarget, issued, retired;
    uint64_t readyAt;
    uint32_t readyFrame[2];
    bool targetKnown, snapshotReady;
    volatile uint32_t *regs;
    uint64_t absolute, continuous;
    bool registered, active, failed;
} padVblank;

extern "C" bool opd2404_display_fence_wake_requested()
{
    unsigned enabled = 0;
    return __atomic_load_n(&opd2404_panel_mode[1], __ATOMIC_ACQUIRE) == 60 &&
           PE_get_default("opd2404-display-fence-wake", &enabled, sizeof(enabled)) && enabled == 1;
}

// The GPU worker reads this ticket before it samples both rings under its
// scheduler lock. A canceled or rearmed swap cannot inherit that sample.
extern "C" uint64_t opd2404_display_gpu_wait_ticket()
{
    return __atomic_load_n(&padVblank.activeWait, __ATOMIC_ACQUIRE);
}

static void padClearGpuWaitLocked()
{
    __atomic_store_n(&padVblank.activeWait, uint64_t(0), __ATOMIC_RELEASE);
    padVblank.fenceOwner = nullptr;
    padVblank.fenceTimer = nullptr;
    padVblank.snapshotReady = false;
}

extern "C" void opd2404_display_gpu_completed(uint64_t ticket, uint32_t issued, uint32_t retired)
{
    if (!ticket || ticket != opd2404_display_gpu_wait_ticket()) return;
    IOCommandGate *gate = nullptr;
    IOWorkLoop *loop = nullptr;
    OSObject *display = nullptr;
    const auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    if (ticket == __atomic_load_n(&padVblank.activeWait, __ATOMIC_RELAXED) &&
        (!padVblank.targetKnown || int32_t(retired - padVblank.fenceTarget) >= 0)) {
        padVblank.issued = issued;
        padVblank.retired = retired;
        padVblank.readyAt = mach_absolute_time();
        if (padVblank.regs) {
            padVblank.readyFrame[0] = padVblank.regs[0x360ac / 4];
            padVblank.readyFrame[1] = padVblank.regs[0x370ac / 4];
        }
        padVblank.snapshotReady = true;
        __atomic_store_n(&padVblank.activeWait, uint64_t(0), __ATOMIC_RELEASE);
        __atomic_add_fetch(&opd2404_gpu_fence_wakeups[1], 1u, __ATOMIC_RELAXED);
        if (PAD_DPU_FENCE_GATE && padVblank.fenceGate) {
            gate = padVblank.fenceGate;
            loop = padVblank.fenceLoop;
            display = padVblank.fenceDisplay;
            gate->retain();
            loop->retain();
            display->retain();
        } else if (padVblank.fenceSource)
            padVblank.fenceSource->interruptOccurred(nullptr, nullptr, 0);
        else
            padVblank.fenceTimer->setTimeoutUS(1);
    }
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
    if (gate) {
        // fencePass calls us from thread context after dropping both GPU locks.
        // Never re-enter an existing display transaction or wait for its gate.
        const auto result = loop->inGate() ? kIOReturnCannotLock :
            gate->attemptCommand(reinterpret_cast<void *>(uintptr_t(ticket)), gate);
        if (result != kIOReturnSuccess) {
            const auto flags = IOSimpleLockLockDisableInterrupt(padVblank.lock);
            if (padVblank.fenceGate == gate && padVblank.nextWait == ticket && padVblank.snapshotReady) {
                __atomic_fetch_add(&opd2404_fence_gate[1], 1u, __ATOMIC_RELAXED);
                padVblank.fenceTimer->setTimeoutUS(1);
            }
            IOSimpleLockUnlockEnableInterrupt(padVblank.lock, flags);
        }
        gate->release();
        loop->release();
        display->release();
    }
}

static void padSetVblankLocked(bool on)
{
    if (!padVblank.regs || padVblank.active == on) return;
    auto *regs = padVblank.regs;
    const uint32_t mask = regs[0x1010 / 4];
    if (!on) regs[0x1010 / 4] = mask & ~padLeftVblank;
    regs[0x1018 / 4] = padLeftVblank;
    __asm__ volatile("dsb sy" ::: "memory");
    if (on) {
        regs[0x1010 / 4] = mask | padLeftVblank;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    padVblank.active = on;
}

static void padDisplayIrq(void *)
{
    const auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    auto *regs = padVblank.regs;
    if (regs && padVblank.source && padVblank.active &&
        (regs[0x1014 / 4] & regs[0x1010 / 4] & padLeftVblank)) {
        padVblank.absolute = mach_absolute_time();
        padVblank.continuous = mach_continuous_time();
        regs[0x1018 / 4] = padLeftVblank;
        __asm__ volatile("dsb sy" ::: "memory");
        ++opd2404_vblank_stats[1];
        // The framebuffer gate also services passive timer callouts when its
        // workloop has no active event-source thread. Dispatch through the
        // same gated callout used for normal latch completion.
        padVblank.source->setTimeoutUS(1);
    } else if (regs && regs[0x10 / 4]) {
        // An unhandled subcontroller owns this assertion. Mask our exclusive
        // GIC route without acknowledging another peripheral's status.
        padVblank.failed = true;
        padSetVblankLocked(false);
        armcpu_spi_mask(padDisplayIntid, true);
        ++opd2404_vblank_stats[4];
    }
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
}
