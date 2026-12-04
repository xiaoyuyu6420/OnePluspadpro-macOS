// SPDX-License-Identifier: BSD-2-Clause-Patent
// One CTL0 owns the four firmware VIGs, each fetching a 750-pixel slice.
// Keep GOP's BGRX frame intact. A second frame in the same FDT reservation
// stores BGR without padding per pixel. Both retain eight bits per colour.
static constexpr uint32_t padBase = 0xd5100000, padTail = padBase + 0x1844000;
static constexpr unsigned padWidth = 3000, padHeight = 2120, padPitch = 9024;
static constexpr unsigned padPipeMask = (1u << 18) | 7;
static_assert(padTail - padBase >= 12000 * padHeight &&
              padTail - padBase + padPitch * padHeight <= 0x2b00000, "stock splash bounds");
static constexpr unsigned padChunkRows = 256, padChunks = (padHeight + padChunkRows - 1) / padChunkRows;
static_assert((padPitch * padChunkRows) % 16384 == 0, "native page-aligned scanout pieces");
IOMemoryMap *padDpuMap = nullptr, *padBacking[padChunks] = {};
uintptr_t padChunkBase[padChunks] = {};
IOTimerEventSource *padTimer = nullptr;
volatile uint32_t *padDpu = nullptr;
const OriginalLegacySwapRequest *padPending = nullptr;
const OriginalLegacySwapRequest *padActiveRequest = nullptr;
bool padCommitDirect = false;
enum class PadSwapPhase { AwaitLatch, Latched, Completing };
PadSwapPhase padSwapPhase = PadSwapPhase::AwaitLatch;
bool padRetirementDeferred = false, padRetirementSlow = false;
unsigned padFrame[2] = {}, padFormat = 0, padPattern = 0;
uint64_t padStart = 0;
uint64_t padLastLatchUs = 0;
bool padTried = false, padQualified = false, padReady = false, padTailShown = false, padLate = false;
bool padCanceled = false;
bool padBlanked = false;
bool padUseSlots = false, padNextTail = false;
bool padDirectSuppressed = false, padStopping = false;
enum class PadBootReplacement { None, Timeout, Blank, Stop };
PadBootReplacement padBootReplacement = PadBootReplacement::None;
uint32_t padBootFrame[2] = {};
uint64_t padBootSince = 0;
bool padBootProgrammed = false, padBootFlushed = false, padBootLate = false;
bool padGopScanlinePoll = false;
bool padGopBulkFlush = false;
bool padSlotUncached[4] = {};
IOMemoryMap *padShownView = nullptr, *padNextView = nullptr;
unsigned padNextStride = 0;
unsigned padLastCounter[2]{};
bool padHaveDirectCounter = false;
enum PadMissStage : unsigned { BeforeFenceQuery, WaitingForFence, PreparingSurface, CleaningToProgram, MissingSample };
const OriginalLegacySwapRequest *padMeasuredSwap = nullptr;
PadMissStage padMissStage = MissingSample;
bool padSawReadyFence = false;
uint64_t padRetryAt = 0;
uint32_t *padHalfRow = nullptr;
uint16_t *padScaleColumns = nullptr;
unsigned padScaleColumnWidth = 0;
struct PadSourceView { IOMemoryDescriptor *descriptor; IOMemoryMap *view; uint64_t lastUse; bool preserveCache; };
PadSourceView padSources[3] = {};
uint64_t padUse = 0;
struct PadFrameCopy {
    const uint8_t *source;
    uint64_t stride;
    const uintptr_t *chunks;
    uint8_t *linear;
    uint64_t linearPitch;
    unsigned sourceWidth, sourceHeight;
    const uint16_t *columns;
};
PadFrameCopy padJob{};
thread_call_t padPackWorker = nullptr;
IOTimerEventSource *padVblankSource = nullptr;
IOInterruptEventSource *padFenceSource = nullptr;
IOCommandGate *padFenceGate = nullptr;
bool padInFenceAction = false;
uint64_t padLastNotify = 0, padLastHwNotify = 0;
uint32_t padVblankMisses = 0;
unsigned padLatchFaultReports = 0;

struct PadTimingFence {
    const OriginalLegacySwapRequest *request;
    uint64_t firstAttemptUs, firstUs, readyUs, dispatchUsPlusOne;
    uint32_t readyFrame[2];
    bool readyCountersValid;
};
struct PadTimingSubmission {
    uint64_t acceptedUs, submittedUs, programmedUs;
    PadTimingFence fence;
    unsigned path;
};
// Keep the original constructor binding: these trivial members use the
// zeroed IOKit object allocation, as does validatedAt.
PadTimingFence padTimingFence;
PadTimingSubmission padTimingSubmission;
uint64_t padTimingEndUs, padTimingLastLatchUs;
unsigned padTimingLastPath;

void padStartFrameTiming() {
    unsigned requested = 0;
    if (!PE_get_default("opd2404-display-frame-timing", &requested, sizeof(requested)) || requested != 1) return;
    OSSharedPtr<OSSerializer> stats(OSSerializer::forTarget(nullptr, padSerializeFrameTiming), OSNoRetain);
    if (!stats || !setProperty("CaihongFrameTiming", stats.get())) return;
    padTimingEndUs = __atomic_load_n(&padFrameTimingStats.endUs, __ATOMIC_RELAXED);
    if (padTimingEndUs) return;
    const uint64_t start = nowUs();
    padTimingEndUs = start + 360000000ull;
    padTimingBeginUpdate();
    __atomic_store_n(&padFrameTimingStats.startUs, start, __ATOMIC_RELAXED);
    __atomic_store_n(&padFrameTimingStats.endUs, padTimingEndUs, __ATOMIC_RELAXED);
    padTimingEndUpdate();
}

uint64_t padTimingStamp() {
    const uint64_t stamp = nowUs();
    if (stamp < padTimingEndUs) return stamp;
    padTimingEndUs = padTimingLastLatchUs = 0;
    padTimingSubmission = {};
    padTimingFence = {};
    return 0;
}

void padRecordKnownFence() {
    if (!padTimingFence.firstUs) {
        const auto stamp = padTimingStamp();
        if (stamp) padTimingFence.firstUs = stamp;
    }
}

void padRecordProgramTiming(const OriginalLegacySwapRequest *request, bool direct, uint64_t submitted) {
    const uint64_t programmed = padTimingStamp();
    if (!programmed) return;
    uint64_t accepted = 0;
    for (unsigned i = 0; i < sizeof(validated) / sizeof(validated[0]); ++i) {
        if (validated[i] != request) continue;
        accepted = validatedAt[i];
        break;
    }
    const auto fence = padTimingFence.request == request ? padTimingFence : PadTimingFence{};
    const unsigned path = direct ? 0 : 1;
    padTimingSubmission = {accepted, submitted, programmed, fence, path};
    padTimingBeginUpdate();
    __atomic_fetch_add(&padFrameTimingStats.path[path].programmed, 1ull, __ATOMIC_RELAXED);
    padTimingEndUpdate();
}

void padRecordLatchTiming(const unsigned (&frame)[2]) {
    const uint64_t latched = padTimingStamp();
    const auto timed = padTimingSubmission;
    if (!latched || !timed.programmedUs) {
        padTimingLastLatchUs = 0;
        return;
    }
    auto &path = padFrameTimingStats.path[timed.path];
    padTimingBeginUpdate();
    __atomic_fetch_add(&path.latched, 1ull, __ATOMIC_RELAXED);
    padTimingBin(path.hist[AcceptToFirstFence], timed.acceptedUs, timed.fence.firstUs);
    padTimingBin(path.hist[FirstFenceToReadyObserved], timed.fence.firstUs, timed.fence.readyUs);
    padTimingBin(path.hist[ReadyObservedToProgram], timed.fence.readyUs, timed.programmedUs);
    padTimingBin(path.hist[SubmitToProgram], timed.submittedUs, timed.programmedUs);
    padTimingBin(path.hist[ProgramToLatchObserved], timed.programmedUs, latched);
    padTimingBin(path.hist[AcceptToLatchObserved], timed.acceptedUs, latched);
    if (padTimingLastPath == timed.path) padTimingBin(path.hist[LatchObservedGap], padTimingLastLatchUs, latched);
    padTimingBin(path.hist[FirstFenceAttemptToKnown], timed.fence.firstAttemptUs, timed.fence.firstUs);
    padTimingBin(path.hist[FenceSnapshotToGate], 1, timed.fence.dispatchUsPlusOne);
    if (!timed.path && timed.fence.readyCountersValid) {
        __atomic_fetch_add(&path.readyFrameObservations, 1ull, __ATOMIC_RELAXED);
        if (frame[0] - timed.fence.readyFrame[0] == 1 && frame[1] - timed.fence.readyFrame[1] == 1)
            __atomic_fetch_add(&path.firstRefreshAfterReady, 1ull, __ATOMIC_RELAXED);
    }
    padTimingEndUpdate();
    padTimingSubmission = {};
    padTimingLastPath = timed.path;
    padTimingLastLatchUs = latched;
}

void padBreakFrameTiming() {
    if (!padTimingEndUs || !padTimingStamp()) return;
    if (padTimingSubmission.programmedUs) {
        padTimingBeginUpdate();
        __atomic_fetch_add(&padFrameTimingStats.path[padTimingSubmission.path].aborted, 1ull, __ATOMIC_RELAXED);
        padTimingEndUpdate();
    }
    padTimingSubmission = {};
    padTimingFence = {};
    padTimingLastLatchUs = 0;
}

static bool padSwapHistoryRequested() {
    unsigned diagnostic = 0, gpuTrace = 0, exportSeconds = 0;
    PE_parse_boot_argn("diag", &diagnostic, sizeof(diagnostic));
    PE_parse_boot_argn("gpu-trace", &gpuTrace, sizeof(gpuTrace));
    PE_parse_boot_argn("diag-export", &exportSeconds, sizeof(exportSeconds));
    return diagnostic == 1 || gpuTrace == 1 || exportSeconds != 0;
}

void padArmVblank() {
    if (!padVblankSource) return;
    const bool awaitingLatch = padBootReplacement == PadBootReplacement::None && padPending &&
        padSwapPhase == PadSwapPhase::AwaitLatch;
    const auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    if (padVblank.source == padVblankSource && !padVblank.failed)
        padSetVblankLocked(!padBlanked && (awaitingLatch || (vsyncTimer && vsyncWanted())));
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
}
static void padVblankFired(OSObject *owner, IOTimerEventSource *sender) {
    auto *self = static_cast<NativeLegacyDisplay *>(owner);
    ++opd2404_vblank_stats[2];
    const auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    const bool valid = padVblank.source == sender && padVblank.active && !padVblank.failed;
    const uint64_t edge = padVblank.absolute, continuous = padVblank.continuous;
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
    if (!valid) return;
    self->padVblankMisses = 0;
    // Retiring a latch can synchronously prepare the next swap. Dispatch a
    // fresh edge before that work and keep the timer fallback on until an edge
    // has actually been passed to the native notification path.
    if (self->vsyncTimer && !self->padBlanked && self->vsyncWanted() &&
        mach_absolute_time() - edge < self->vsyncInterval &&
        edge > self->padLastNotify && edge - self->padLastNotify >= self->vsyncInterval * 3 / 4) {
        self->padLastNotify = self->padLastHwNotify = edge;
        native_legacy_vsync_notify(self, edge, continuous, self->vsyncInterval);
        native_legacy_vsync_observed(1, self->vsyncHz);
        ++opd2404_vblank_stats[3];
    }
    if (self->padBootReplacement == PadBootReplacement::None && self->padSwapPhase == PadSwapPhase::AwaitLatch)
        self->padLatch();
    self->padArmVblank();
}
static bool padEnsureVblankLock() {
    if (__atomic_load_n(&padVblank.lock, __ATOMIC_ACQUIRE)) return true;
    auto *lock = IOSimpleLockAlloc();
    if (!lock) return false;
    IOSimpleLock *empty = nullptr;
    if (!__atomic_compare_exchange_n(&padVblank.lock, &empty, lock, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        IOSimpleLockFree(lock);
    return true;
}

bool padUsesFenceNotifications() const {
    return padVblankSource || padFenceSource;
}

void padStartFenceSource(IOWorkLoop *loop) {
    auto *completion = IOInterruptEventSource::interruptEventSource(this, &NativeLegacyDisplay::padFenceReady);
    if (!completion) return;
    if (loop->addEventSource(completion) != kIOReturnSuccess) {
        completion->release();
        return;
    }
    if (loop->getThread()) {
        completion->enable();
        const auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
        const bool available = !padVblank.fenceSource && (!padVblank.source || padVblank.source == padVblankSource);
        if (available) padVblank.fenceSource = padFenceSource = completion;
        IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
        if (available) return;
        completion->disable();
    }
    loop->removeEventSource(completion);
    completion->release();
}

void padInitVblank(IOWorkLoop *loop) {
    if (opd2404_display_fence_wake_requested()) {
        if (padEnsureVblankLock()) padStartFenceSource(loop);
        return;
    }
    unsigned enabled = 0;
    if (!PE_get_default("opd2404-dpu-vblank", &enabled, sizeof(enabled)) || enabled != 1 ||
        opd2404_panel_mode[1] != 120 || !padUseSlots) return;
    opd2404_vblank_stats[0] = 1;
    // Acquire only an idle MDSS summary and an unclaimed INTF1 enable bit.
    if (padRead(0x10) || (padRead(0x1010) & padLeftVblank) || !padEnsureVblankLock()) return;
    auto *source = IOTimerEventSource::timerEventSource(this, &NativeLegacyDisplay::padVblankFired);
    if (!source) return;
    if (loop->addEventSource(source) != kIOReturnSuccess) { source->release(); return; }
    source->enable();
    auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    if (padVblank.source || padVblank.fenceSource || padVblank.failed) {
        IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
        loop->removeEventSource(source); source->release(); return;
    }
    padVblank.source = padVblankSource = source;
    padVblank.regs = padDpu;
    const bool registered = padVblank.registered;
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
    uint32_t readback = 0;
    if (!registered) {
        const IOReturn result = armcpu_spi_attach(padDisplayIntid, false, padDisplayIrq, nullptr, &readback, nullptr);
        if (result != kIOReturnSuccess) { padStopVblank(); return; }
        state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
        padVblank.registered = true;
        if ((readback & 7) != 3) padVblank.failed = true;
        IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
    }
    state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    const bool usable = !padVblank.failed && (!registered || !armcpu_spi_mask(padDisplayIntid, false));
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
    if (!usable) { padStopVblank(); return; }
    if (PAD_DPU_FENCE_GATE) {
        auto *gate = IOCommandGate::commandGate(this, &NativeLegacyDisplay::padRetiredFence);
        if (gate && loop->addEventSource(gate) == kIOReturnSuccess) {
            // IOEventSource keeps a non-owning owner. Pin the registered
            // consumer until stop removes the gate and joins active actions.
            retain();
            state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
            padVblank.fenceLoop = loop;
            padVblank.fenceDisplay = this;
            padVblank.fenceGate = padFenceGate = gate;
            IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
        } else OSSafeReleaseNULL(gate);
    }
    padStartFenceSource(loop);
    opd2404_vblank_stats[0] = 2;
    padArmVblank();
}
void padStopVblank() {
    if (!padUsesFenceNotifications()) return;
    auto *loop = getWorkLoop();
    const auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    if (padVblankSource) {
        if (padVblank.registered) armcpu_spi_mask(padDisplayIntid, true);
        padSetVblankLocked(false);
        padVblank.source = nullptr;
        padVblank.regs = nullptr;
        padVblank.absolute = padVblank.continuous = 0;
    }
    padClearGpuWaitLocked();
    padVblank.fenceSource = nullptr;
    padVblank.fenceGate = nullptr;
    padVblank.fenceLoop = nullptr;
    padVblank.fenceDisplay = nullptr;
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
    if (padFenceGate) {
        if (loop) loop->removeEventSource(padFenceGate);
        OSSafeReleaseNULL(padFenceGate);
        release();
    }
    if (padFenceSource) {
        padFenceSource->disable();
        if (loop) loop->removeEventSource(padFenceSource);
        OSSafeReleaseNULL(padFenceSource);
    }
    if (padVblankSource) {
        padVblankSource->cancelTimeout();
        if (loop) loop->removeEventSource(padVblankSource);
        OSSafeReleaseNULL(padVblankSource);
        padLastNotify = padLastHwNotify = 0;
    }
}

static IOReturn padRetiredFence(OSObject *owner, void *value, void *gate, void *, void *) {
    auto *self = static_cast<NativeLegacyDisplay *>(owner);
    const auto flags = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    const bool ready = padVblank.fenceGate == gate && padVblank.nextWait == uintptr_t(value) &&
                       padVblank.snapshotReady && padVblank.fenceOwner == self->fenceFor;
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, flags);
    if (!ready) return kIOReturnNotReady;
    self->fenceTimer->cancelTimeout();
    __atomic_fetch_add(&opd2404_fence_gate[0], 1u, __ATOMIC_RELAXED);
    self->fenceTick();
    return kIOReturnSuccess;
}

static void padFenceReady(OSObject *owner, IOInterruptEventSource *sender, int) {
    auto *self = static_cast<NativeLegacyDisplay *>(owner);
    const auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    const bool ready = padVblank.fenceSource == sender && padVblank.snapshotReady &&
                       padVblank.fenceOwner == self->fenceFor;
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
    if (!ready) return;
    // The software event and the bounded timer share the framebuffer gate.
    self->fenceTimer->cancelTimeout();
    self->padInFenceAction = true;
    self->fenceTick();
    self->padInFenceAction = false;
}

void padWaitForGpu(const OriginalLegacySwapRequest *request, bool captured, uint32_t target) {
    const unsigned pollUs = padDirectAllowed() ? 200 : 1000;
    if (!padUsesFenceNotifications()) {
        fenceTimer->setTimeoutUS(pollUs);
        return;
    }
    const unsigned fallbackUs = padVblankSource ? (captured ? 1000 : 200) : pollUs;
    const auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    if (padVblank.fenceOwner == request && padVblank.targetKnown == captured &&
        (!captured || padVblank.fenceTarget == target)) {
        // The timer may have fired while the GPU worker was reading both
        // rings. Let it finish the same wait through a busy polling retry.
        fenceTimer->setTimeoutUS(padVblank.snapshotReady ? 1 : fallbackUs);
        IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
        return;
    }
    // Program the bounded fallback before publishing the target. A GPU
    // completion can then only move the deadline earlier.
    fenceTimer->setTimeoutUS(fallbackUs);
    padVblank.fenceTimer = fenceTimer;
    padVblank.fenceOwner = request;
    padVblank.targetKnown = captured;
    padVblank.fenceTarget = target;
    padVblank.snapshotReady = false;
    ++padVblank.nextWait;
    if (!padVblank.nextWait) ++padVblank.nextWait;
    __atomic_add_fetch(&opd2404_gpu_fence_wakeups[0], 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&padVblank.activeWait, padVblank.nextWait, __ATOMIC_RELEASE);
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
}

void padEndGpuWait() {
    if (!padUsesFenceNotifications()) return;
    const auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
    padClearGpuWaitLocked();
    IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
}

int padQuerySwapFences(const OriginalLegacySwapRequest *request, uint32_t *issued, uint32_t *retired) {
    if (padTimingEndUs && padTimingFence.request != request) {
        if (const auto stamp = padTimingStamp()) padTimingFence = {request, stamp, 0, 0, 0, {}, false};
    }
    // The family gate keeps the previous latch and this queue head stable
    // across retries. Only sample the panel when starting a new fence wait.
    if (!fenceSince) {
        padMeasuredSwap = padHaveDirectCounter && padUseSlots && !padBlanked ? request : nullptr;
        padSawReadyFence = false;
        if (padMeasuredSwap) {
            padMissStage = padRead(0x360ac) != padLastCounter[0] || padRead(0x370ac) != padLastCounter[1]
                ? BeforeFenceQuery : CleaningToProgram;
        }
    }
    if (padUsesFenceNotifications() && fenceSince) {
        uint64_t dispatchUsPlusOne = 0;
        const auto state = IOSimpleLockLockDisableInterrupt(padVblank.lock);
        const bool ready = padVblank.fenceOwner == request && padVblank.snapshotReady;
        if (ready) {
            *issued = padVblank.issued;
            *retired = padVblank.retired;
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time() - padVblank.readyAt, &ns);
            if (padVblank.targetKnown) dispatchUsPlusOne = 1 + ns / 1000;
            const bool crossed = padVblankSource && (padRead(0x360ac) != padVblank.readyFrame[0] ||
                                                     padRead(0x370ac) != padVblank.readyFrame[1]);
            if (padInFenceAction) __atomic_fetch_add(&opd2404_fence_dispatch[0], 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&opd2404_fence_dispatch[1], ns / 1000, __ATOMIC_RELAXED);
            if (crossed) __atomic_fetch_add(&opd2404_fence_dispatch[2], 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&opd2404_gpu_fence_snapshots, 1u, __ATOMIC_RELAXED);
            padVblank.snapshotReady = false;
        }
        IOSimpleLockUnlockEnableInterrupt(padVblank.lock, state);
        if (ready) {
            if (padTimingEndUs) {
                padRecordKnownFence();
                if (padTimingEndUs && dispatchUsPlusOne) padTimingFence.dispatchUsPlusOne = dispatchUsPlusOne;
            }
            return 1;
        }
    }
    const int status = opd2404_frame_fences(issued, retired);
    if (padTimingEndUs && status == 1) padRecordKnownFence();
    return status;
}

void padMarkReadyFence(const OriginalLegacySwapRequest *request) {
    // This is when the display gate first observes a retired target. It is
    // safe to compare with the first successful query, regardless of wake path.
    if (padTimingEndUs && padTimingFence.request == request && !padTimingFence.readyUs) {
        const auto stamp = padTimingStamp();
        if (stamp) {
            padTimingFence.readyUs = stamp;
            if (padUseSlots && !padBlanked) {
                const uint32_t left = padRead(0x360ac), right = padRead(0x370ac);
                if (left != UINT32_MAX && right != UINT32_MAX) {
                    padTimingFence.readyFrame[0] = left;
                    padTimingFence.readyFrame[1] = right;
                    padTimingFence.readyCountersValid = true;
                }
            }
        }
    }
    if (padMeasuredSwap != request) return;
    padSawReadyFence = true;
    if (padMissStage == CleaningToProgram &&
        (padRead(0x360ac) != padLastCounter[0] || padRead(0x370ac) != padLastCounter[1]))
        padMissStage = WaitingForFence;
}

void padForgetSwapFence(const OriginalLegacySwapRequest *request) {
    if (padTimingEndUs && request && padTimingFence.request == request) padTimingFence = {};
    if (request && fenceFor == request) {
        padEndGpuWait();
        if (fenceSince && !padPending && !gpuRequest && !latchRequest) transferred = false;
        fenceFor = nullptr;
        fenceSince = 0;
        fenceCaptured = false;
    }
}

bool padEnsureFenceTimer() {
    if (fenceTimer) return true;
    auto *loop = getWorkLoop();
    if (!loop) return false;
    auto *timer = IOTimerEventSource::timerEventSource(this, &NativeLegacyDisplay::fenceFired);
    if (!timer) return false;
    if (loop->addEventSource(timer) != kIOReturnSuccess) {
        timer->release();
        return false;
    }
    fenceTimer = timer;
    return true;
}

bool padGpuSourceReady(const OriginalLegacySwapRequest *request) {
    if (gpuWrote(request)) return true;
    // Only a scheduled fence wait owns the transfer gate across callbacks.
    transferred = fenceFor == request && fenceSince;
    return false;
}

void padFlushSource(IOMemoryMap *source, bool gop60) {
    const uintptr_t address = source->getVirtualAddress();
    const auto length = static_cast<unsigned>(source->getLength());
    const bool attempt = gop60 && padGopBulkFlush;
    const uint64_t began = nowUs();
    const bool bulk = attempt && opd2404_try_flush_poc(address, length);
    if (!bulk) flush_dcache64((addr64_t)address, length, false);
    const uint64_t elapsed = nowUs() - began;
    opd2404_source_views[3] = static_cast<uint32_t>(elapsed);
    if (!gop60) return;
    __atomic_fetch_add(&opd2404_gop_flush_stats[bulk ? 0 : 1], 1, __ATOMIC_RELAXED);
    if (attempt && !bulk) __atomic_fetch_add(&opd2404_gop_flush_stats[2], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&opd2404_gop_flush_stats[3], length, __ATOMIC_RELAXED);
    __atomic_fetch_add(&opd2404_gop_flush_stats[4], elapsed, __ATOMIC_RELAXED);
}

IOMemoryMap *padMapSource(IOMemoryDescriptor *descriptor, bool preserveCache) {
    // WindowServer rotates a small set of IOSurfaces. Keep their read-only CPU
    // views while in use. On the direct DPU path use kIOMapDefaultCache
    // (MAP_MEM_NOOP) so write-combined swap surfaces keep their VM_WIMG_WCOMB
    // page attribute instead of being overwritten to VM_WIMG_COPYBACK.
    PadSourceView *oldest = &padSources[0];
    for (auto &entry : padSources) {
        if (entry.descriptor == descriptor && entry.view && entry.preserveCache == preserveCache) {
            entry.lastUse = ++padUse;
            entry.view->retain();
            ++opd2404_source_views[0];
            return entry.view;
        }
        if (entry.lastUse < oldest->lastUse) oldest = &entry;
    }
    OSSafeReleaseNULL(oldest->view);
    oldest->descriptor = nullptr;
    oldest->lastUse = 0;
    oldest->preserveCache = false;
    ++opd2404_source_views[1];
    const IOOptionBits cache = preserveCache ? kIOMapDefaultCache : kIOMapCopybackCache;
    auto *view = descriptor->map(kIOMapAnywhere | kIOMapReadOnly | cache);
    if (view) {
        // IOMemoryMap holds the descriptor. Keep one view reference in this slot.
        view->retain();
        *oldest = {descriptor, view, ++padUse, preserveCache};
    }
    return view;
}

static IOMemoryMap *padMapWindow(uint32_t address, unsigned length, IOOptionBits cache) {
    auto *memory = IODeviceMemory::withRange(address, length);
    auto *map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
    OSSafeReleaseNULL(memory);
    return map;
}
static unsigned padPipe(unsigned i) { return 0x5000 + 0x2000 * i; }
bool padReserveTail() {
    if (!primary || !bootMapping || bootMapping->getPhysicalAddress() != padBase ||
        bootMapping->getLength() != 12000 * padHeight) return false;
    for (unsigned i = 0; i < padChunks; ++i) {
        if (padBacking[i]) continue;
        const unsigned row = i * padChunkRows;
        const unsigned count = padHeight - row < padChunkRows ? padHeight - row : padChunkRows;
        padBacking[i] = padMapWindow(padTail + row * padPitch, count * padPitch, kIOMapWriteCombineCache);
        if (!padBacking[i]) { opd2404_flip_stats[0] = 10 + i; return false; }
        padChunkBase[i] = padBacking[i]->getVirtualAddress();
    }
    return true;
}
// IORegistry reads sample the counter and clock on the tablet. No registry
// allocation or serialization occurs while the display workloop latches a swap.
static bool padSerializeScanout(void *, void *, OSSerialize *serializer) {
    static const char *const keys[] = {"NextRefresh", "BeforeProgramOnly", "AfterProgramOnly",
        "BeforeAndAfterProgram", "BeforeFenceQuery", "UntilFenceReady", "SurfaceSetup", "CleanToProgram", "Unobserved"};
    static_assert(sizeof(opd2404_display_cadence) / sizeof(uint32_t) == 2 + sizeof(keys) / sizeof(*keys));
    uint32_t count = 0, cadence[sizeof(keys) / sizeof(*keys)] = {};
    uint64_t ns = 0;
    bool stable = false;
    for (unsigned attempt = 0; attempt < 3 && !stable; ++attempt) {
        const auto start = __atomic_load_n(&padScanoutGeneration, __ATOMIC_ACQUIRE);
        count = __atomic_load_n(&opd2404_direct_latches, __ATOMIC_RELAXED);
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        if (start & 1) continue;
        for (unsigned i = 0; i < sizeof(keys) / sizeof(*keys); ++i)
            cadence[i] = __atomic_load_n(&opd2404_display_cadence[2 + i], __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        stable = __atomic_load_n(&padScanoutGeneration, __ATOMIC_RELAXED) == start;
    }
    auto *sample = OSDictionary::withCapacity(2 + sizeof(keys) / sizeof(*keys));
    if (!sample) return false;
    auto setNumber = [&](const char *key, uint64_t value, unsigned bits) {
        auto *number = OSNumber::withNumber(value, bits);
        if (!number) return false;
        const bool ok = sample->setObject(key, number);
        number->release();
        return ok;
    };
    bool ok = setNumber("DirectLatches", count, 32) && setNumber("UptimeNS", ns, 64);
    for (unsigned i = 0; stable && ok && i < sizeof(keys) / sizeof(*keys); ++i)
        ok = setNumber(keys[i], cadence[i], 32);
    ok = ok && sample->serialize(serializer);
    sample->release();
    return ok;
}
static bool padDisplayBusLive() {
    auto *gcc = padMapWindow(0x00127000, 0x1000, kIOMapInhibitCache);
    if (!gcc) return false;
    const uint32_t ahb = reinterpret_cast<volatile uint32_t *>(gcc->getVirtualAddress())[1];
    gcc->release();
    if (ahb == UINT32_MAX || !(ahb & 1) || ((ahb & (1u << 31)) && !(ahb & 2))) return false;
    auto *power = padMapWindow(0x0af09000, 0x1000, kIOMapInhibitCache);
    if (!power) return false;
    const uint32_t gdsc = reinterpret_cast<volatile uint32_t *>(power->getVirtualAddress())[1];
    power->release();
    return gdsc != UINT32_MAX && (gdsc & (3u << 15)) == (1u << 16);
}
uint32_t padRead(unsigned offset) const { return padDpu[offset / 4]; }
void padWrite(unsigned offset, uint32_t value) { padDpu[offset / 4] = value; }
bool padQualify() {
    if (padTried) return padQualified;
    if (!primary || !bootMapping || bootMapping->getPhysicalAddress() != padBase ||
        bootMapping->getLength() < 12000 * padHeight) return false;
    opd2404_flip_stats[0] = 1;
    if (!padDisplayBusLive()) return false;
    padDpuMap = padMapWindow(0x0ae00000, 0x38000, kIOMapInhibitCache);
    if (!padDpuMap) return false;
    padTried = true;
    padDpu = reinterpret_cast<volatile uint32_t *>(padDpuMap->getVirtualAddress());
    if (padRead(0) != 0xa0000000 || padRead(0x160f4) != 6 ||
        padRead(0x160fc) != 0xf0000 || padRead(0x160e8) != 15 ||
        padRead(0x36000) != 1 || padRead(0x37000) != 1 || padRead(0x16018)) return false;
    opd2404_flip_stats[0] = 2;
    padFormat = padRead(padPipe(0) + 0x30);
    padPattern = padRead(padPipe(0) + 0x34);
    const unsigned rgbOrder = padPattern & 0xffffff;
    if (padFormat != 0x237ff || (rgbOrder != 0x020001 && rgbOrder != 0x010002)) return false;
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned p = padPipe(i);
        if (padRead(p) != 0x084802ee || padRead(p + 8) != i * 750 ||
            padRead(p + 0x14) != padBase || padRead(p + 0x24) != 12000 ||
            padRead(p + 0x30) != padFormat || padRead(p + 0x34) != padPattern) return false;
    }
    opd2404_flip_stats[0] = 3;
    padQualified = true;
    return true;
}
// The stock CSOT 60/120 Hz pair has identical clocks, active pixels, panel
// commands, and horizontal timing. Only VFP changes (2382 to 26 lines).
// The observed inherited fetch start is in the first two lines after active
// video and fits both modes. Both DSI hosts and both INTFs must agree.
static constexpr unsigned padHTotal = 738, padSlowLines = 4712, padFastLines = 2356;

bool padPanelRouteActive(const volatile uint32_t *interfaceClock = nullptr) const {
    if (!padDisplayBusLive()) return false;
    // Resume also checks the independent DISP_CC MDSS AHB clock gate.
    if (interfaceClock && (*interfaceClock & 0x80000001u) != 1u) return false;
    return padRead(0) == 0xa0000000 && padRead(0x160f4) == 6 &&
        padRead(0x160fc) == 0xf0000 && padRead(0x160e8) == 15 && padRead(0x36000) == 1 && padRead(0x37000) == 1;
}
bool padWaitPanelFlush(const volatile uint32_t *interfaceClock = nullptr) const {
    const uint64_t start = nowUs();
    do {
        if (!padPanelRouteActive(interfaceClock)) return false;
        if (!padRead(0x16018)) return true;
        IOSleep(1);
    } while (nowUs() - start < 60000);
    return false;
}
bool padWaitPanelBoundary(const volatile uint32_t *interfaceClock = nullptr) const {
    if (!padWaitPanelFlush(interfaceClock)) return false;
    const uint32_t first[] = {padRead(0x360ac), padRead(0x370ac)};
    if (first[0] == UINT32_MAX || first[1] == UINT32_MAX) return false;
    const uint64_t start = nowUs();
    do {
        if (!padPanelRouteActive(interfaceClock) || padRead(0x16018)) return false;
        const uint32_t left = padRead(0x360ac), right = padRead(0x370ac);
        if (left == UINT32_MAX || right == UINT32_MAX) return false;
        if (left != first[0] && right != first[1]) return true;
        IOSleep(1);
    } while (nowUs() - start < 60000);
    return false;
}
bool padEnablePanelDb(volatile uint32_t *host[2]) const {
    if (!padWaitPanelFlush()) return false;
    for (unsigned i = 0; i < 2; ++i) {
        if ((host[i][1] & 3) != 3 || host[i][0x1e8 / 4] > 1) return false;
    }
    for (unsigned i = 0; i < 2; ++i) host[i][0x1e8 / 4] = 1;
    __asm__ volatile("dsb sy" ::: "memory");
    return host[0][0x1e8 / 4] == 1 && host[1][0x1e8 / 4] == 1;
}
bool padSetPeriods(volatile uint32_t *host[2], unsigned lines) {
    if (!padWaitPanelFlush()) return false;
    for (unsigned i = 0; i < 2; ++i) {
        if ((host[i][1] & 3) != 3 || host[i][0x1e8 / 4] != 1) return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        host[i][0x2c / 4] = ((lines - 1) << 16) | (padHTotal - 1);
        padWrite(0x3600c + 0x1000 * i, lines * padHTotal);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < 2; ++i) host[i][0x1e4 / 4] = 1;
    __asm__ volatile("dsb sy" ::: "memory");
    padWrite(0x16110, 6);  // CTL0 drives INTF1 and INTF2.
    __asm__ volatile("dsb sy" ::: "memory");
    padWrite(0x16018, 1u << 31);
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}

bool padPanelPeriodsMatch(volatile uint32_t *host[2], unsigned lines,
                          const volatile uint32_t *interfaceClock = nullptr) const {
    if (!padPanelRouteActive(interfaceClock) || padRead(0x16018)) return false;
    const uint32_t totals = ((lines - 1) << 16) | (padHTotal - 1);
    for (unsigned i = 0; i < 2; ++i) {
        if ((host[i][1] & 3) != 3 || host[i][0x2c / 4] != totals ||
            padRead(0x3600c + 0x1000 * i) != lines * padHTotal) return false;
    }
    return true;
}
bool padConfirmPanelRate(volatile uint32_t *host[2], unsigned lines, unsigned expected) const {
    __atomic_store_n(&opd2404_panel_mode[2], 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&opd2404_panel_mode[3], 0u, __ATOMIC_RELAXED);
    if (!padWaitPanelFlush() || !padPanelPeriodsMatch(host, lines)) return false;
    const uint32_t first[] = {padRead(0x360ac), padRead(0x370ac)};
    const uint64_t start = mach_absolute_time();
    IOSleep(200);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
    if (!ns || !padPanelPeriodsMatch(host, lines)) return false;
    bool match = true;
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t last = padRead(0x360ac + 0x1000 * i);
        if (first[i] == UINT32_MAX || last == UINT32_MAX) {
            match = false;
            continue;
        }
        const uint64_t frames = uint32_t(last - first[i]);
        const uint64_t hz = (frames * 1000000000ull + ns / 2) / ns;
        __atomic_store_n(&opd2404_panel_mode[2 + i], static_cast<uint32_t>(hz), __ATOMIC_RELAXED);
        if (hz < expected * 9 / 10 || hz > expected * 11 / 10) match = false;
    }
    return match;
}
bool padRestorePanelDb(volatile uint32_t *host[2], const uint32_t savedDb[2], unsigned lines) const {
    if (!padPanelPeriodsMatch(host, lines)) return false;
    for (unsigned i = 0; i < 2; ++i) host[i][0x1e8 / 4] = savedDb[i];
    __asm__ volatile("dsb sy" ::: "memory");
    return host[0][0x1e8 / 4] == savedDb[0] && host[1][0x1e8 / 4] == savedDb[1] &&
        padPanelPeriodsMatch(host, lines);
}
bool padSelectRefresh() {
    if (!padRequestsPanel120()) return true;
    unsigned idle = 0;
    if (!__atomic_compare_exchange_n(&opd2404_panel_mode[0], &idle, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return native_legacy_refresh_hz() != 0;
    __atomic_store_n(&opd2404_panel_mode[1], 0u, __ATOMIC_RELEASE);
    if (!padQualify()) {
        __atomic_store_n(&opd2404_panel_mode[0], 6u, __ATOMIC_RELEASE);
        return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned base = 0x36000 + 0x1000 * i;
        if (padRead(base + 8) != 0x02e20014 || padRead(base + 0xc) != padSlowLines * padHTotal ||
            padRead(base + 0x1c) != 154980 || padRead(base + 0x24) != 1719539 ||
            padRead(base + 4) != 0x80800000 || padRead(base + 0x170) != 1720279) {
            __atomic_store_n(&opd2404_panel_mode[0], 6u, __ATOMIC_RELEASE);
            return false;
        }
    }
    IOMemoryMap *maps[] = {padMapWindow(0x0ae94000, 0x1000, kIOMapInhibitCache),
                           padMapWindow(0x0ae96000, 0x1000, kIOMapInhibitCache)};
    volatile uint32_t *host[2] = {};
    uint32_t savedDb[2] = {};
    bool match = true;
    for (unsigned i = 0; i < 2; ++i) {
        if (!maps[i]) { match = false; continue; }
        host[i] = reinterpret_cast<volatile uint32_t *>(maps[i]->getVirtualAddress());
        savedDb[i] = host[i][0x1e8 / 4];
        if ((host[i][1] & 3) != 3 || host[i][0x2c / 4] != 0x126702e1 || savedDb[i] > 1) match = false;
    }
    unsigned verified = 0;
    unsigned stage = 6;
    if (match && padConfirmPanelRate(host, padSlowLines, 60)) {
        __atomic_store_n(&opd2404_panel_mode[0], 2u, __ATOMIC_RELEASE);
        if (padEnablePanelDb(host) && padSetPeriods(host, padFastLines)) {
            __atomic_store_n(&opd2404_panel_mode[0], 3u, __ATOMIC_RELEASE);
            if (padWaitPanelBoundary() && padConfirmPanelRate(host, padFastLines, 120) &&
                padRestorePanelDb(host, savedDb, padFastLines)) {
                verified = 120;
                stage = 4;
            } else if (padWaitPanelBoundary() && padEnablePanelDb(host) &&
                       padSetPeriods(host, padSlowLines) && padWaitPanelBoundary() &&
                       padConfirmPanelRate(host, padSlowLines, 60) && padRestorePanelDb(host, savedDb, padSlowLines)) {
                verified = 60;
                stage = 5;
            }
        } else if (padWaitPanelBoundary() && padConfirmPanelRate(host, padSlowLines, 60) &&
                   padRestorePanelDb(host, savedDb, padSlowLines)) {
            verified = 60;
            stage = 5;
        }
    }
    for (auto &map : maps) OSSafeReleaseNULL(map);
    __atomic_store_n(&opd2404_panel_mode[1], verified, __ATOMIC_RELEASE);
    __atomic_store_n(&opd2404_panel_mode[0], stage, __ATOMIC_RELEASE);
    return verified != 0;
}
bool padInitialize() {
    if (!__atomic_load_n(&opd2404_panel_mode[1], __ATOMIC_ACQUIRE)) return false;
    if (padReady) return true;
    if (!padQualify()) return false;
    const uint64_t now = nowUs();
    if (now < padRetryAt) return false;
    padRetryAt = now + 500000;
    if (!padReserveTail()) return false;
    opd2404_flip_stats[0] = 20;
    auto *loop = getWorkLoop();
    padTimer = loop ? IOTimerEventSource::timerEventSource(this, &NativeLegacyDisplay::padPoll) : nullptr;
    if (!padTimer) return false;
    opd2404_flip_stats[0] = 21;
    if (loop->addEventSource(padTimer) != kIOReturnSuccess) {
        OSSafeReleaseNULL(padTimer);
        return false;
    }
    padPackWorker = thread_call_allocate_with_priority(padFrameWorker, &padJob, THREAD_CALL_PRIORITY_USER);
    unsigned mode = 0;
    const bool panelRolledBack = __atomic_load_n(&opd2404_panel_mode[0], __ATOMIC_ACQUIRE) == 5;
    if (!panelRolledBack && PE_get_default("opd2404-dpu-scanout", &mode, sizeof(mode)) && mode == 2 &&
        &native_ufs_dpu_state && __atomic_load_n(&native_ufs_dpu_state, __ATOMIC_ACQUIRE) == 0x80000004 &&
        opd2404_dpu_domain_ready()) {
        directPages = static_cast<uint64_t *>(IOMallocData(8192 * sizeof(uint64_t)));
        padUseSlots = directPages != nullptr;
    }
    unsigned scanlinePoll = 0;
    padGopScanlinePoll = !padUseSlots && PE_get_default("opd2404-gop-scanline-poll", &scanlinePoll,
                                                     sizeof(scanlinePoll)) && scanlinePoll == 1;
    unsigned bulkFlush = 0;
    padGopBulkFlush = mode != 2 && !padUseSlots && opd2404_panel_mode[1] == 60 && opd2404_try_flush_poc &&
        PE_get_default("opd2404-gop-bulk-flush", &bulkFlush, sizeof(bulkFlush)) && bulkFlush == 1;
    padReady = true;
    unsigned cpuPresent = 0;
    padCommitDirect = PAD_DPU_COMMIT_ACTIVE &&
                      PE_parse_boot_argn("offline-legacy-cpu-present", &cpuPresent, sizeof(cpuPresent)) &&
                      cpuPresent == 1;
#if PAD_DPU_COMMIT_ACTIVE
    if (padUseSlots && padCommitDirect && opd2404_panel_mode[1] == 60 && opd2404_dpu_overlap_disabled_for_boot()) {
        __atomic_store_n(&opd2404_dpu_overlap_mode, 0, __ATOMIC_RELAXED);
        IOLog("OPD2404 DPU: early swap overlap disabled at boot\n");
    }
#endif
    padInitVblank(loop);
    auto *stats = OSSerializer::forTarget(nullptr, padSerializeScanout);
    if (stats) {
        setProperty("CaihongScanout", stats);
        stats->release();
    }
    padStartFrameTiming();
#if PAD_DPU_COMMIT_ACTIVE
    if (padCommitDirect) {
        OSSharedPtr<OSSerializer> queue(OSSerializer::forTarget(nullptr, padSerializeSwapQueue), OSNoRetain);
        if (queue) setProperty("CaihongSwapQueue", queue.get());
        OSSharedPtr<OSSerializer> clean(OSSerializer::forTarget(nullptr, padSerializeClean), OSNoRetain);
        if (clean) setProperty("CaihongScanoutClean", clean.get());
    }
#endif
    opd2404_flip_stats[0] = 4;
    return true;
}
static bool padSwapSourceDimensions(const OriginalLegacySwapRequest *request, uint32_t width, uint32_t height,
                                    uint32_t &sourceWidth, uint32_t &sourceHeight) {
    const auto *bytes = reinterpret_cast<const uint8_t *>(request);
    uint32_t source[4], destination[4];
    memcpy(source, bytes + kRequestRect0, sizeof(source));
    memcpy(destination, bytes + kRequestRect1, sizeof(destination));
    sourceWidth = source[2];
    sourceHeight = source[3];
    return !source[0] && !source[1] && !destination[0] && !destination[1] &&
        destination[2] == width && destination[3] == height &&
        sourceWidth && sourceWidth <= width && sourceHeight && sourceHeight <= height &&
        ((sourceWidth == width && sourceHeight == height) || (width == padWidth && height == padHeight));
}
template <typename Pixel>
static void padPackPixels(uint8_t *dest, Pixel pixel) {
    // Eight little-endian BGRX pixels fill three 64-bit WC stores. The
    // secondary base and each row are 8-byte aligned. Never read the scanout.
    static_assert(padWidth % 8 == 0 && padPitch % 8 == 0 && padTail % 8 == 0, "packed scanout alignment");
    auto *out = reinterpret_cast<uint64_t *>(dest);
    constexpr uint64_t rgb = 0x00ffffff;
    for (unsigned x = 0; x < padWidth; x += 8) {
        const uint64_t a = pixel(x), b = pixel(x + 1), c = pixel(x + 2), d = pixel(x + 3);
        const uint64_t e = pixel(x + 4), f = pixel(x + 5), g = pixel(x + 6), h = pixel(x + 7);
        *out++ = (a & rgb) | ((b & rgb) << 24) | (c << 48);
        *out++ = ((c & rgb) >> 16) | ((d & rgb) << 8) | ((e & rgb) << 32) | (f << 56);
        *out++ = ((f & rgb) >> 8) | ((g & rgb) << 16) | (h << 40);
    }
}
static void padPackRow(uint8_t *dest, const uint32_t *source) {
    padPackPixels(dest, [source](unsigned x) { return source[x]; });
}
static constexpr unsigned padSplitRow = (padChunks / 2) * padChunkRows;
static constexpr unsigned padLinearPitch = padWidth * 4;
static_assert(padLinearPitch * padSplitRow % 16384 == 0, "separate destination pages for each copy worker");
static_assert(padWidth <= UINT16_MAX, "scaled source columns fit in the lookup table");
template <typename Column>
static void padCopyScaledRows(const PadFrameCopy &job, unsigned first, unsigned end, Column column) {
    for (unsigned y = first; y < end; ++y) {
        const auto *row = reinterpret_cast<const uint32_t *>(job.source + job.stride * (y * job.sourceHeight / padHeight));
        const auto pixel = [row, &column](unsigned x) { return row[column(x)]; };
        if (job.linear) {
            auto *out = reinterpret_cast<volatile uint32_t *>(job.linear + job.linearPitch * y);
            for (unsigned x = 0; x < padWidth; ++x) out[x] = pixel(x);
        } else {
            auto *base = reinterpret_cast<uint8_t *>(job.chunks[y / padChunkRows]);
            padPackPixels(base + (y % padChunkRows) * padPitch, pixel);
        }
    }
}
static void padCopyRows(const PadFrameCopy &job, unsigned first, unsigned end) {
    if (job.sourceWidth != padWidth || job.sourceHeight != padHeight) {
        if (const auto *columns = job.columns) {
            padCopyScaledRows(job, first, end, [columns](unsigned x) { return columns[x]; });
        } else if (job.sourceWidth == padWidth) {
            padCopyScaledRows(job, first, end, [](unsigned x) { return x; });
        } else {
            const unsigned width = job.sourceWidth;
            padCopyScaledRows(job, first, end, [width](unsigned x) { return x * width / padWidth; });
        }
        return;
    }
    if (job.linear) {
        if (job.stride == padLinearPitch) {
            const size_t offset = padLinearPitch * first;
            memcpy(job.linear + offset, job.source + offset, padLinearPitch * (end - first));
        } else {
            for (unsigned y = first; y < end; ++y)
                memcpy(job.linear + padLinearPitch * y, job.source + job.stride * y, padLinearPitch);
        }
        return;
    }
    for (unsigned y = first; y < end; ++y) {
        const auto *row = reinterpret_cast<const uint32_t *>(job.source + job.stride * y);
        auto *base = reinterpret_cast<uint8_t *>(job.chunks[y / padChunkRows]);
        padPackRow(base + (y % padChunkRows) * padPitch, row);
    }
}
struct PadScanoutCleanRange {
    uintptr_t address;
    unsigned bytes, next, workerChunks;
    bool shared;
};
// Each 2 MiB boundary is a native-page boundary. The first and final ranges
// are clipped to the retained mapping. Both participants finish their clean
// to PoC before this workloop allows the DPU to read the frame.
static unsigned padDrainScanoutRanges(PadScanoutCleanRange &job) {
    constexpr uintptr_t grain = 2u << 20;
    constexpr uintptr_t pageMask = 16383;
    const uintptr_t base = job.address & ~pageMask;
    const uintptr_t end = job.address + job.bytes;
    unsigned completed = 0;
    for (;;) {
        const unsigned index = __atomic_fetch_add(&job.next, 1u, __ATOMIC_RELAXED);
        const uintptr_t start = index ? base + index * grain : job.address;
        if (start >= end) return completed;
        const uintptr_t limit = base + (index + 1) * grain;
        opd2404_clean_scanout(start, static_cast<unsigned>((limit < end ? limit : end) - start));
        ++completed;
    }
}
#if PAD_DPU_COMMIT_ACTIVE
static bool padSerializeClean(void *, void *, OSSerialize *serializer) {
    const auto get = [](uint64_t *p) { return __atomic_load_n(p, __ATOMIC_RELAXED); };
    const struct { const char *name; uint64_t value; } fields[] = {
        {"FixedFrames", get(&opd2404_clean_frames[0])}, {"FixedNS", get(&opd2404_clean_ns[0])},
        {"SharedFrames", get(&opd2404_clean_frames[1])}, {"SharedNS", get(&opd2404_clean_ns[1])},
        {"WorkerChunks", get(&opd2404_clean_worker_chunks)}, {"TotalChunks", get(&opd2404_clean_total_chunks)},
        {"SkippedGpuFrames", get(&opd2404_clean_skipped_gpu)},
        {"SkippedUncachedFrames", get(&opd2404_clean_skipped_uncached)},
        {"LastDirectAttr", get(&opd2404_direct_page_attr)}
    };
    OSSharedPtr<OSDictionary> data(OSDictionary::withCapacity(9), OSNoRetain);
    if (!data) return false;
    for (const auto &field : fields) {
        OSSharedPtr<OSNumber> n(OSNumber::withNumber(field.value, 64), OSNoRetain);
        if (!n || !data->setObject(field.name, n.get())) return false;
    }
    return data->serialize(serializer);
}
#endif
static void padFrameWorker(thread_call_param_t context, thread_call_param_t directRange) {
    if (directRange) {
        auto &tail = *static_cast<PadScanoutCleanRange *>(directRange);
        if (tail.shared) tail.workerChunks = padDrainScanoutRanges(tail);
        else opd2404_clean_scanout(tail.address, tail.bytes);
        return;
    }
    const auto &job = *static_cast<const PadFrameCopy *>(context);
    padCopyRows(job, padSplitRow, padHeight);
    // Complete this CPU's write-combined stores before the workloop latches the frame.
    __asm__ volatile("dsb st" ::: "memory");
}
void padCleanDirectScanout(const OriginalLegacySwapRequest *request, int slot, uint64_t physical, uintptr_t address, unsigned bytes) {
    const unsigned before[] = {padRead(0x360ac), padRead(0x370ac)};
    if (request == padMeasuredSwap && padSawReadyFence && padMissStage == CleaningToProgram &&
        (before[0] != padLastCounter[0] || before[1] != padLastCounter[1]))
        padMissStage = PreparingSurface;
#if PAD_DPU_COMMIT_ACTIVE
    if (__atomic_load_n(&opd2404_dpu_skip_gpu_clean, __ATOMIC_RELAXED)) {
        const bool uncached = slot >= 0 && unsigned(slot) < sizeof(padSlotUncached) / sizeof(padSlotUncached[0]) && padSlotUncached[slot];
        if (uncached || (&opd2404_consume_gpu_cleaned_import && opd2404_consume_gpu_cleaned_import(physical, bytes))) {
            __asm__ volatile("dsb sy" ::: "memory");
            __atomic_fetch_add(uncached ? &opd2404_clean_skipped_uncached : &opd2404_clean_skipped_gpu, uint64_t(1), __ATOMIC_RELAXED);
            if (padRead(0x360ac) != before[0] || padRead(0x370ac) != before[1])
                __atomic_fetch_add(&opd2404_scanout_clean_frames[2], 1u, __ATOMIC_RELAXED);
            return;
        }
    }
#else
    (void)slot; (void)physical;
#endif
    // The validated pitched BGRA view stays retained until both ranges reach
    // PoC. Split at a native page boundary so no cache line has two owners.
    const uintptr_t midpoint = (address + bytes / 2) & ~uintptr_t(16383);
    bool onWorker = false;
#if PAD_DPU_COMMIT_ACTIVE
    const uint64_t start = mach_absolute_time();
    const bool shared = padPackWorker && __atomic_load_n(&opd2404_dpu_shared_clean, __ATOMIC_RELAXED);
    if (shared) {
        PadScanoutCleanRange job{address, bytes, 0, 0, true};
        thread_call_enter1(padPackWorker, &job);
        const unsigned local = padDrainScanoutRanges(job);
        thread_call_cancel_wait(padPackWorker);
        onWorker = job.workerChunks != 0;
        __atomic_fetch_add(&opd2404_clean_worker_chunks, uint64_t(job.workerChunks), __ATOMIC_RELAXED);
        __atomic_fetch_add(&opd2404_clean_total_chunks, uint64_t(job.workerChunks + local), __ATOMIC_RELAXED);
    } else
#endif
    if (padPackWorker && midpoint > address && midpoint - address < bytes) {
        const unsigned first = static_cast<unsigned>(midpoint - address);
        PadScanoutCleanRange tail{midpoint, bytes - first, 0, 0, false};
        thread_call_enter1(padPackWorker, &tail);
        opd2404_clean_scanout(address, first);
        // The pack and direct paths run under the same gate. A canceled tail
        // is ours to finish. Otherwise the worker has completed its barrier.
        if (thread_call_cancel_wait(padPackWorker))
            opd2404_clean_scanout(tail.address, tail.bytes);
        else onWorker = true;
    } else opd2404_clean_scanout(address, bytes);
#if PAD_DPU_COMMIT_ACTIVE
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
    __atomic_fetch_add(&opd2404_clean_ns[shared], ns, __ATOMIC_RELAXED);
    __atomic_fetch_add(&opd2404_clean_frames[shared], uint64_t(1), __ATOMIC_RELAXED);
#endif
    __atomic_fetch_add(&opd2404_scanout_clean_frames[onWorker ? 0 : 1], 1u, __ATOMIC_RELAXED);
    if (padRead(0x360ac) != before[0] || padRead(0x370ac) != before[1])
        __atomic_fetch_add(&opd2404_scanout_clean_frames[2], 1u, __ATOMIC_RELAXED);
}
void padCopyFrame(const uint8_t *source, uint64_t stride, uint8_t *linear, uint64_t linearPitch,
                  unsigned sourceWidth, unsigned sourceHeight) {
    const uint16_t *columns = nullptr;
    if (sourceWidth != padWidth) {
        // The workloop owns the table, and workers only read it until joined.
        // A failed allocation uses the same coordinates and can retry on a mode change.
        if (padScaleColumnWidth != sourceWidth) {
            if (!padScaleColumns)
                padScaleColumns = static_cast<uint16_t *>(IOMallocData(padWidth * sizeof(uint16_t)));
            if (padScaleColumns) {
                for (unsigned x = 0; x < padWidth; ++x)
                    padScaleColumns[x] = static_cast<uint16_t>(x * sourceWidth / padWidth);
            }
            padScaleColumnWidth = sourceWidth;
        }
        columns = padScaleColumns;
    }
    padJob = {source, stride, padChunkBase, linear, linearPitch, sourceWidth, sourceHeight, columns};
    auto *workers = linear ? opd2404_bgra_workers : opd2404_pack_workers;
    if (!padPackWorker) {
        padCopyRows(padJob, 0, padHeight);
        __atomic_fetch_add(&workers[1], 1u, __ATOMIC_RELAXED);
        padJob = {};
        return;
    }
    thread_call_enter(padPackWorker);
    padCopyRows(padJob, 0, padSplitRow);
    // Cancel a still-queued job and finish inline. For a running job this
    // waits for its stores before either the source mapping or job goes away.
    if (thread_call_cancel_wait(padPackWorker)) {
        padCopyRows(padJob, padSplitRow, padHeight);
        __atomic_fetch_add(&workers[1], 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&workers[0], 1u, __ATOMIC_RELAXED);
    }
    padJob = {};
}
bool padDraw(const uint8_t *source, uint64_t stride, uint64_t length, bool half,
             unsigned sourceWidth = padWidth, unsigned sourceHeight = padHeight) {
    if (padBlanked) return false;
    const bool packed = !padTailShown;
    auto *boot = reinterpret_cast<uint8_t *>(bootMapping->getVirtualAddress());
    const unsigned pitch = packed ? padPitch : padLinearPitch;
    if (!source) {
        if (packed) {
            for (unsigned i = 0; i < padChunks; ++i)
                bzero(reinterpret_cast<void *>(padChunkBase[i]), padBacking[i]->getLength());
        } else return native_legacy_fill_pixels(boot, pitch * padHeight, pitch, padWidth, padHeight, 0xff000000u);
        return true;
    }
    if (!sourceWidth || sourceWidth > padWidth || !sourceHeight || sourceHeight > padHeight ||
        (half && (sourceWidth != padWidth || sourceHeight != padHeight))) return false;
    const unsigned rowBytes = sourceWidth * (half ? 8 : 4);
    if (length < rowBytes || stride < rowBytes ||
        (sourceHeight > 1 && stride > (length - rowBytes) / (sourceHeight - 1)) ||
        (reinterpret_cast<uintptr_t>(source) & 3) || (stride & 3)) return false;
    if (!half) {
        padCopyFrame(source, stride, packed ? nullptr : boot, padLinearPitch, sourceWidth, sourceHeight);
        return true;
    }
    if (packed && !padHalfRow)
        padHalfRow = static_cast<uint32_t *>(IOMallocData(12000));
    if (packed && !padHalfRow) return false;
    for (unsigned y = 0; y < padHeight; ++y) {
        const auto *row = source + stride * y;
        auto *out = packed ? reinterpret_cast<uint8_t *>(padChunkBase[y / padChunkRows]) + (y % padChunkRows) * pitch :
                             boot + pitch * y;
        auto *converted = packed ? padHalfRow : reinterpret_cast<uint32_t *>(out);
        if (!convertHalfRows(converted, padLinearPitch, padLinearPitch, row, rowBytes, rowBytes, padWidth, 1)) return false;
        if (packed) padPackRow(out, converted);
    }
    return true;
}
bool padDrawScaledGop(const uint8_t *source, uint64_t stride, uint64_t length, unsigned sourceWidth,
                      unsigned sourceHeight, uint64_t destinationStride) {
    auto *boot = reinterpret_cast<uint8_t *>(bootMapping->getVirtualAddress());
    const auto destinationLength = bootMapping->getLength();
    if (padBlanked || !native_legacy_copy_layout(boot, destinationLength, destinationStride, source, length,
                                               stride, sourceWidth, sourceHeight) ||
        ((reinterpret_cast<uintptr_t>(source) | stride) & 3) ||
        !native_legacy_surface_bounds(padWidth, padHeight, destinationStride, destinationLength, destinationLength))
        return false;
    padCopyFrame(source, stride, boot, destinationStride, sourceWidth, sourceHeight);
    return true;
}
bool padBlankForSleep() {
    if (padStopping) return false;
    if (padBlanked) return true;
    if (!padInitialize() || !padScanoutDomainReady()) return false;
    // Both targets remain owned by this display. A previously scheduled latch
    // can still occur while macOS finishes the sleep transition.
    for (unsigned i = 0; i < padChunks; ++i)
        bzero(reinterpret_cast<void *>(padChunkBase[i]), padBacking[i]->getLength());
    if (!padClearBoot()) return false;
    if (padPending || padTailShown || shownSlot >= 0 || pendingSlot >= 0 ||
        padBootReplacement != PadBootReplacement::None) {
        padStartBootReplacement(PadBootReplacement::Blank);
        if (!padWaitBootReplacement()) {
            padDirectSuppressed = true;
            padTimer->setTimeoutUS(16000);
            return false;
        }
        padBlanked = true;
        padFinishBootReplacement(true);
    }
    padBlanked = true;
    if (padTimingEndUs) padBreakFrameTiming();
    if (fenceTimer) fenceTimer->cancelTimeout();
    padForgetSwapFence(fenceFor);
    if (vsyncTimer) vsyncTimer->cancelTimeout();
    vsyncArmed = false;
    padArmVblank();
    return true;
}
bool padBootPipesMatch() const {
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned p = padPipe(i);
        if (padRead(p) != 0x084802ee || padRead(p + 8) != i * 750 ||
            padRead(p + 0x14) != padBase || padRead(p + 0x24) != 12000 ||
            padRead(p + 0x30) != padFormat || padRead(p + 0x34) != padPattern) return false;
    }
    return true;
}
bool padRevalidateWake() {
    if (padStopping || !padReady || padPending || padBootReplacement != PadBootReplacement::None) return false;
    const unsigned hz = __atomic_load_n(&opd2404_panel_mode[1], __ATOMIC_ACQUIRE);
    if (hz != 60 && hz != 120) return false;
    auto *clock = padMapWindow(0x0af08000, 0x1000, kIOMapInhibitCache | kIOMapReadOnly);
    if (!clock) return false;
    const auto *cbcr = reinterpret_cast<const volatile uint32_t *>(clock->getVirtualAddress()) + 0xa4 / 4;
    const bool frames = padWaitPanelBoundary(cbcr);
    bool timing = false;
    bool domain = false;
    if (frames && padPanelRouteActive(cbcr) && padBootPipesMatch() &&
        padRead(0x36008) == 0x02e20014 && padRead(0x37008) == 0x02e20014) {
        IOMemoryMap *maps[] = {padMapWindow(0x0ae94000, 0x1000, kIOMapInhibitCache | kIOMapReadOnly),
                               padMapWindow(0x0ae96000, 0x1000, kIOMapInhibitCache | kIOMapReadOnly)};
        if (maps[0] && maps[1]) {
            volatile uint32_t *host[] = {reinterpret_cast<volatile uint32_t *>(maps[0]->getVirtualAddress()),
                                         reinterpret_cast<volatile uint32_t *>(maps[1]->getVirtualAddress())};
            timing = padPanelPeriodsMatch(host, hz == 120 ? padFastLines : padSlowLines, cbcr);
        }
        for (auto &map : maps) OSSafeReleaseNULL(map);
        if (timing) {
            const bool ownsDomain = padUseSlots || (&native_ufs_dpu_state &&
                __atomic_load_n(&native_ufs_dpu_state, __ATOMIC_ACQUIRE) == 0x80000004);
            unsigned platformSleep = 0;
            PE_parse_boot_argn("platform-sleep", &platformSleep, sizeof(platformSleep));
            // The retained bank can be checked after logical blanking. Deep
            // sleep would also require requalifying global stream routing.
            domain = !ownsDomain || (platformSleep != 1 && opd2404_dpu_domain_revalidate());
        }
    }
    clock->release();
    if (!domain)
        IOLog("OPD2404 display resume deferred: frames=%u timing=%u\n", unsigned(frames), unsigned(timing));
    return domain;
}
void padProgram(bool tail, uint32_t directAddress = 0, unsigned directStride = 0) {
    const unsigned address = directAddress ? directAddress : (tail ? padTail : padBase);
    for (unsigned i = 0; i < 4; ++i) {
        unsigned p = padPipe(i);
        padWrite(p + 0x14, address);
        padWrite(p + 0x24, directAddress ? directStride : (tail ? padPitch : 12000));
        // sde_hw_sspp_setup_format, interleaved RGB888: tight, three 8-bit components.
        padWrite(p + 0x30, tail ? 0x2243f : padFormat);
        padWrite(p + 0x34, tail ? (padPattern & 0xffffff) : padPattern);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    padWrite(0x16018, padPipeMask);
    __asm__ volatile("dsb sy" ::: "memory");
}
bool padClearBoot() {
    auto *boot = reinterpret_cast<uint8_t *>(bootMapping->getVirtualAddress());
    if (!native_legacy_fill_pixels(boot, 12000 * padHeight, 12000, padWidth, padHeight, 0xff000000u)) return false;
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}
void padStartBootReplacement(PadBootReplacement reason) {
    if (padBootReplacement != PadBootReplacement::None) return;
    if (padTimingEndUs) padBreakFrameTiming();
    padBootReplacement = reason;
    padBootSince = nowUs();
    padBootProgrammed = padBootFlushed = padBootLate = false;
    __atomic_fetch_add(&opd2404_dpu_recovery_stats[0], 1, __ATOMIC_RELAXED);
}
bool padAdvanceBootReplacement() {
    if (!padScanoutDomainReady() || !padPanelRouteActive()) return false;
    if (!padBootProgrammed) {
        // A second flush is unsafe while the previous transaction is pending.
        if (padRead(0x16018)) return false;
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned p = padPipe(i);
            if (padRead(p) != 0x084802ee || padRead(p + 8) != i * 750) return false;
        }
        padProgram(false);
        padBootProgrammed = true;
    }
    if (padRead(0x16018) || padRead(0x36000) != 1 || padRead(0x37000) != 1) {
        padBootFlushed = false;
        return false;
    }
    const uint32_t frames[] = {padRead(0x360ac), padRead(0x370ac)};
    if (frames[0] == UINT32_MAX || frames[1] == UINT32_MAX) return false;
    if (!padBootFlushed) {
        // Count a fresh frame on each link after the new flush has cleared.
        memcpy(padBootFrame, frames, sizeof(padBootFrame));
        padBootFlushed = true;
        return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (frames[i] == padBootFrame[i]) return false;
    }
    return padBootPipesMatch();
}
bool padWaitBootReplacement() {
    const uint64_t start = nowUs();
    do {
        if (padAdvanceBootReplacement()) return true;
        IOSleep(1);
    } while (nowUs() - start < 60000);
    return false;
}
void padFinishBootReplacement(bool cancelQueue) {
    // Preserve the scheduling barrier while native queue cleanup can reenter.
    if (cancelQueue && padPending && !padCanceled &&
        (padActiveRequest == padPending ? padFamilyCurrent() == padPending :
         pendingSwapRequest() == padPending && isValidated(padPending))) clear_up_swap_queue_gated();
    padPending = padActiveRequest = nullptr;
    padSwapPhase = PadSwapPhase::AwaitLatch;
    padRetirementDeferred = padRetirementSlow = false;
    shownSlot = pendingSlot = -1;
    padTailShown = padNextTail = padHaveDirectCounter = false;
    padMeasuredSwap = nullptr;
    if (!padStopping) opd2404_scanout_latched(nullptr, 0, 0);
    OSSafeReleaseNULL(padShownView);
    OSSafeReleaseNULL(padNextView);
    padBootReplacement = PadBootReplacement::None;
    transferred = false;
    __atomic_fetch_add(&opd2404_dpu_recovery_stats[1], 1, __ATOMIC_RELAXED);
}
bool padDirectAllowed() const {
    return padUseSlots && !padDirectSuppressed && padScanoutDomainReady();
}
bool padScanoutDomainReady() const {
    return !padUseSlots || opd2404_dpu_domain_ready();
}
void padQuarantineSlot(unsigned i) {
    auto &slot = directSlots[i];
    if (!slot.memory) return;
    opd2404_dpu_domain_quarantine();
    // The single qualified display owns all live slots in this boot's domain.
    // Leave a previously quarantined pin owned even if teardown is called twice.
    if (!padDpuPinnedSlots[i].memory) padDpuPinnedSlots[i] = {slot.memory, slot.surface};
    slot = {};
    padSlotUncached[i] = false;
    padDirectSuppressed = true;
    __atomic_fetch_add(&opd2404_dpu_recovery_stats[3], 1, __ATOMIC_RELEASE);
}
bool padReleaseDirectSlot(unsigned i) {
    auto &slot = directSlots[i];
    if (!slot.memory) return true;
    const auto result = opd2404_dpu_map_slot(i, nullptr, 0, nullptr);
    if (result != PadDpuMapOk) {
        if (result == PadDpuMapUnknown) padQuarantineSlot(i);
        return false;
    }
    slot.memory->complete();
    OSSafeReleaseNULL(slot.memory);
    OSSafeReleaseNULL(slot.surface);
    slot = {};
    padSlotUncached[i] = false;
    return true;
}
const OriginalLegacySwapRequest *padFamilyCurrent() const {
    const OriginalLegacySwapRequest *current = nullptr;
    memcpy(&current, reinterpret_cast<const uint8_t *>(this) + kLegacyCurrentSwap, sizeof(current));
    return current;
}
void padSubmit(const OriginalLegacySwapRequest *request, int slot = -1, unsigned stride = 0) {
    const uint64_t submitted = padTimingEndUs ? padTimingStamp() : 0;
    if (slot >= 0 && padLastLatchUs) {
        for (unsigned i = 0; i < sizeof(validated) / sizeof(validated[0]); ++i) {
            if (validated[i] != request || !validatedAt[i]) continue;
            const uint64_t accepted = validatedAt[i];
            ++opd2404_swap_queue[0];
            if (accepted <= padLastLatchUs) ++opd2404_swap_queue[1];
            else opd2404_swap_queue[2] += accepted - padLastLatchUs;
            opd2404_swap_queue[3] += nowUs() - accepted;
            const unsigned depth = validatedCount();
            if (depth > opd2404_swap_queue[4]) opd2404_swap_queue[4] = depth;
            break;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    padStart = mach_absolute_time();
    padPending = request;
    padSwapPhase = PadSwapPhase::AwaitLatch;
    padRetirementDeferred = padRetirementSlow = false;
    padCanceled = false;
    transferred = true;
    shadowValid = false;
    padLate = false;
    pendingSlot = slot;
    padNextTail = slot < 0 && !padTailShown;
    padNextStride = stride;
    // The flush can take effect at the boundary immediately following its
    // write. Snapshot both links first so that boundary is observable.
    for (unsigned i = 0; i < 2; ++i) padFrame[i] = padRead(0x360ac + i * 0x1000);
    if (padFrame[0] == UINT32_MAX || padFrame[1] == UINT32_MAX) {
        // No transaction has been programmed. Keep both buffers owned until
        // the existing boot-surface recovery confirms what is being scanned.
        padDirectSuppressed = true;
        padStartBootReplacement(PadBootReplacement::Timeout);
        padTimer->setTimeoutUS(16000);
        return;
    }
    padProgram(padNextTail, slot >= 0 ? directSlots[slot].iova : 0, stride);
    if (submitted) padRecordProgramTiming(request, slot >= 0, submitted);
    // Move the committed buffer to the family's in-flight slot under the
    // framebuffer gate. The next request can occupy its real queue head
    // while this buffer waits for the two hardware links to latch.
    // A change of policy applies only to a new submission. padLatch still
    // finishes an already activated request according to its recorded owner.
    if (slot >= 0 && padCommitDirect && padOverlapEnabled() && activateOnlyPendingSwap(request)) {
        padActiveRequest = request;
        __atomic_fetch_add(&opd2404_committed_swaps[0], 1, __ATOMIC_RELAXED);
    }
    padArmVblank();
    ++opd2404_flip_stats[1];
    // Allow the hardware event to take the gate first. Keep a bounded timer
    // for missing interrupts, then use the ordinary scanline timer after two
    // consecutive misses. A delivered interrupt restores interrupt timing.
    const bool irqTiming = padVblankSource && padVblankMisses < 2;
    padTimer->setTimeoutUS(irqTiming ? 10000 : 200);
}
static void padPoll(OSObject *owner, IOTimerEventSource *) {
    auto *self = static_cast<NativeLegacyDisplay *>(owner);
    if (!self->padPending && self->padBootReplacement == PadBootReplacement::None) return;
    if (self->padBootReplacement == PadBootReplacement::None && self->padSwapPhase == PadSwapPhase::AwaitLatch) {
        __atomic_fetch_add(&opd2404_latch_poll[0], 1u, __ATOMIC_RELAXED);
        if (self->padVblankSource && self->padVblankMisses < 2) ++self->padVblankMisses;
    }
    self->padLatch();
}
unsigned padLatchPollDelay() const {
    constexpr unsigned pollUs = 200;
    const unsigned hz = __atomic_load_n(&opd2404_panel_mode[1], __ATOMIC_ACQUIRE);
    unsigned lines = padFastLines;
    if (hz != 120) {
        if (hz != 60 || !padGopScanlinePoll ||
            padRead(0x36008) != 0x02e20014 || padRead(0x37008) != 0x02e20014 ||
            padRead(0x3600c) != padSlowLines * padHTotal || padRead(0x3700c) != padSlowLines * padHTotal)
            return pollUs;
        lines = padSlowLines;
    }

    const unsigned lineMask = hz == 120 ? 0xffff : UINT32_MAX;
    const unsigned left = padRead(0x360b0) & lineMask;
    const unsigned right = padRead(0x370b0) & lineMask;
    const unsigned later = left > right ? left : right;
    // A frame may wrap between the caller's frame snapshot and these line reads.
    if (!left || !right || later >= lines || later - (left < right ? left : right) > 16 ||
        padRead(0x360ac) != padFrame[0] || padRead(0x370ac) != padFrame[1])
        return pollUs;

    const unsigned untilUs = static_cast<unsigned>((lines - later) * 1000000ull / (lines * hz));
    if (untilUs <= 1000) return pollUs;
    return untilUs > 4000 ? 3200 : untilUs - 800;
}
void padRetireLatchedSwap() {
    const auto *request = padPending;
    const bool active = padActiveRequest != nullptr;
    const bool owned = !padCanceled && (active ? padActiveRequest == request && padFamilyCurrent() == request :
        isValidated(request) && pendingSwapRequest() == request);
    bool retired = false, deferred = false;
    padSwapPhase = PadSwapPhase::Completing;
    if (owned) {
        retired = retireSwap(request, false, &deferred);
        if (deferred) {
            if (!padRetirementDeferred) {
                padRetirementDeferred = true;
                __atomic_fetch_add(&opd2404_dpu_retire_stats[0], 1, __ATOMIC_RELAXED);
            }
            // Slow down while the family owns a blocked or inconsistent queue.
            // Its own cleanup can then cancel this transfer under the same gate.
            if (!padRetirementSlow && nowUs() - padLastLatchUs >= 5000000) {
                padRetirementSlow = true;
                __atomic_fetch_add(&opd2404_dpu_retire_stats[2], 1, __ATOMIC_RELAXED);
            }
            padSwapPhase = PadSwapPhase::Latched;
            padTimer->setTimeoutUS(padRetirementSlow ? 250000 : 16000);
            return;
        } else if (retired && padRetirementDeferred) {
            __atomic_fetch_add(&opd2404_dpu_retire_stats[1], 1, __ATOMIC_RELAXED);
        } else if (!retired) {
            native_legacy_transfer_observed(kIOReturnSuccess, request, 12000 * padHeight);
        }
    } else {
        if (padLatchFaultReports < 8) {
            ++padLatchFaultReports;
            IOLog("OPD2404 DPU latch owner changed active=%d canceled=%d validated=%d current=%d head=%d\n",
                  active, padCanceled, isValidated(request), padFamilyCurrent() == request, pendingSwapRequest() == request);
        }
        if (active) __atomic_fetch_add(&opd2404_committed_swaps[2], 1, __ATOMIC_RELAXED);
    }
    if (padPending != request) return;
    padPending = nullptr;
    padActiveRequest = nullptr;
    padSwapPhase = PadSwapPhase::AwaitLatch;
    if (owned && !retired) return;  // Retirement is off for this profile.
    transferred = false;
    kickSwapQueue();
}

void padLatch() {
    if (padStopping) return;
    if (padBootReplacement != PadBootReplacement::None) {
        if (padAdvanceBootReplacement()) {
            padFinishBootReplacement(true);
            kickSwapQueue();
        } else {
            if (!padBootLate && nowUs() - padBootSince >= 60000) {
                padBootLate = true;
                __atomic_fetch_add(&opd2404_dpu_recovery_stats[2], 1, __ATOMIC_RELAXED);
                IOLog("OPD2404 DPU boot replacement pending reason=%u programmed=%u flushed=%u\n",
                      static_cast<unsigned>(padBootReplacement), unsigned(padBootProgrammed), unsigned(padBootFlushed));
            }
            padTimer->setTimeoutUS(padBootLate ? 250000 : 16000);
        }
        return;
    }
    if (!padPending || padSwapPhase == PadSwapPhase::Completing) return;
    if (padSwapPhase == PadSwapPhase::Latched) {
        padRetireLatchedSwap();
        return;
    }
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - padStart, &ns);
    const unsigned frame[] = {padRead(0x360ac), padRead(0x370ac)};
    const unsigned flush = padRead(0x16018) & padPipeMask;
    const bool framesValid = frame[0] != UINT32_MAX && frame[1] != UINT32_MAX;
    if (!framesValid || flush || frame[0] == padFrame[0] || frame[1] == padFrame[1]) {
        if (ns > 50000000 && !padLate) {
            ++opd2404_flip_stats[3];
            padLate = true;
            if (padLatchFaultReports < 8) {
                ++padLatchFaultReports;
                IOLog("OPD2404 DPU latch stalled flush=%#x frames=%u:%u,%u:%u slot=%d current=%d head=%d\n",
                      flush, padFrame[0], frame[0], padFrame[1], frame[1], pendingSlot,
                      padFamilyCurrent() == padPending, pendingSwapRequest() == padPending);
            }
            if (shownSlot >= 0 || pendingSlot >= 0) {
                padDirectSuppressed = true;
                padStartBootReplacement(PadBootReplacement::Timeout);
                padTimer->setTimeoutUS(16000);
                return;
            }
        }
        unsigned retryUs = padLate ? 16000 : 200;
        if (!padLate && framesValid && frame[0] == padFrame[0] && frame[1] == padFrame[1]) {
            retryUs = padLatchPollDelay();
            if (retryUs > 200)
                __atomic_fetch_add(&opd2404_latch_poll[1], 1u, __ATOMIC_RELAXED);
        }
        padTimer->setTimeoutUS(retryUs);
        return;
    }
    if (padTimingEndUs) padRecordLatchTiming(frame);
    padTailShown = padNextTail;
    shownSlot = pendingSlot;
    pendingSlot = -1;
    OSSafeReleaseNULL(padShownView);
    padShownView = padNextView;
    padNextView = nullptr;
    opd2404_scanout_latched(padTailShown ? padChunkBase : nullptr, padShownView ? padNextStride : padPitch,
                            padShownView ? padShownView->getVirtualAddress() : 0);
    if (shownSlot >= 0) {
        const auto latches = __atomic_load_n(&opd2404_direct_latches, __ATOMIC_RELAXED) + 1u;
        if ((latches & 63) == 1) {
            // Stock qcom,sde-off is 0x1000. Preserve all firmware interrupt
            // masks and sticky status while observing the two active INTFs.
            opd2404_dpu_interrupts[0] = padRead(0x1010);
            opd2404_dpu_interrupts[1] = padRead(0x1014);
            opd2404_dpu_interrupts[2] = padRead(0x1008);
            for (unsigned i = 0; i < 2; ++i) {
                const unsigned pixels = padRead(0x36268 + i * 0x1000);
                if (pixels > opd2404_dpu_interrupts[3 + i]) opd2404_dpu_interrupts[3 + i] = pixels;
            }
        }
        __atomic_fetch_add(&opd2404_present_us[0], opd2404_source_views[3], __ATOMIC_RELAXED);
        __atomic_fetch_add(&opd2404_present_us[1], ns / 1000, __ATOMIC_RELAXED);
    }
    const bool count = shownSlot >= 0 && !padBlanked && opd2404_panel_mode[1] == 120;
    // Keep the registry snapshot coherent without acquiring the framebuffer
    // gate in a property callback. No register I/O happens inside this update.
    const uint32_t generation = __atomic_load_n(&padScanoutGeneration, __ATOMIC_RELAXED);
    if (shownSlot >= 0) {
        __atomic_store_n(&padScanoutGeneration, generation + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_fetch_add(&opd2404_direct_latches, 1u, __ATOMIC_RELAXED);
    }
    if (count) {
        auto record = [](unsigned i) {
            auto *counter = &opd2404_display_cadence[i];
            __atomic_store_n(counter, __atomic_load_n(counter, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
        };
        const bool consecutive = padHaveDirectCounter && frame[0] - padLastCounter[0] == 1 &&
                                 frame[1] - padLastCounter[1] == 1;
        auto &streak = opd2404_display_cadence[0];
        streak = consecutive ? streak + 1 : 1;
        if (streak > opd2404_display_cadence[1]) opd2404_display_cadence[1] = streak;
        if (consecutive) record(2);
        else if (padHaveDirectCounter) {
            // padFrame is the register snapshot just before programming both
            // links. The second interval includes programming and IRQ service.
            const bool before = padFrame[0] != padLastCounter[0] || padFrame[1] != padLastCounter[1];
            const bool after = frame[0] - padFrame[0] > 1 || frame[1] - padFrame[1] > 1;
            if (before) {
                const auto stage = padMeasuredSwap == padPending && padSawReadyFence ? padMissStage : MissingSample;
                record(6 + stage);
            }
            if (before && after) record(5);
            else if (before) record(3);
            else if (after) record(4);
        }
        padLastCounter[0] = frame[0]; padLastCounter[1] = frame[1];
    }
    if (shownSlot >= 0) __atomic_store_n(&padScanoutGeneration, generation + 2u, __ATOMIC_RELEASE);
    padHaveDirectCounter = count;
    padMeasuredSwap = nullptr;
    ++opd2404_flip_stats[2];
    padLastLatchUs = nowUs();
    opd2404_flip_stats[4] = static_cast<uint32_t>(ns / 1000);
    padSwapPhase = PadSwapPhase::Latched;
    padRetireLatchedSwap();
}
void padStopGated() {
    if (padStopping) return;
    padStopping = true;
    if (padTimingEndUs) padBreakFrameTiming();
    opd2404_scanout_unavailable(this);
    padStopVblank();
    if (fenceTimer) {
        fenceTimer->cancelTimeout();
        if (auto *loop = getWorkLoop()) loop->removeEventSource(fenceTimer);
        OSSafeReleaseNULL(fenceTimer);
    }
    if (padTimer) {
        padTimer->cancelTimeout();
        if (padReady) {
            if (auto *loop = getWorkLoop()) loop->removeEventSource(padTimer);
        }
    }
    const bool needsBoot = padReady && (padPending || padTailShown || shownSlot >= 0 || pendingSlot >= 0 ||
                                       padBootReplacement != PadBootReplacement::None);
    if (needsBoot) padStartBootReplacement(PadBootReplacement::Stop);
    const bool idle = !needsBoot || padWaitBootReplacement();
    if (needsBoot && idle) padFinishBootReplacement(false);
    if (padUseSlots) {
        for (unsigned i = 0; i < kDirectSlots; ++i) {
            if (!idle || !padReleaseDirectSlot(i)) padQuarantineSlot(i);
        }
        IOFreeData(directPages, 8192 * sizeof(uint64_t));
        directPages = nullptr;
        padUseSlots = false;
    }
    OSSafeReleaseNULL(padShownView);
    OSSafeReleaseNULL(padNextView);
    padPending = nullptr;
    padActiveRequest = nullptr;
    shownSlot = pendingSlot = -1;
    padBootReplacement = PadBootReplacement::None;
    padSwapPhase = PadSwapPhase::AwaitLatch;
    padRetirementDeferred = padRetirementSlow = false;
    padReady = padQualified = padTried = padTailShown = false;
    padHaveDirectCounter = false;
    padMeasuredSwap = nullptr;
    padBlanked = false;
    padRetryAt = 0;
    OSSafeReleaseNULL(padTimer);
    if (padPackWorker) {
        thread_call_cancel_wait(padPackWorker);
        thread_call_free(padPackWorker);
        padPackWorker = nullptr;
    }
    if (padScaleColumns) {
        IOFreeData(padScaleColumns, padWidth * sizeof(uint16_t));
        padScaleColumns = nullptr;
    }
    padScaleColumnWidth = 0;
    for (auto &map : padBacking) { OSSafeReleaseNULL(map); }
    for (auto &entry : padSources) {
        OSSafeReleaseNULL(entry.view);
        entry = {};
    }
    OSSafeReleaseNULL(padDpuMap);
    padDpu = nullptr;
    if (padHalfRow) { IOFreeData(padHalfRow, 12000); padHalfRow = nullptr; }
}
void padStop() {
    if (auto *loop = getWorkLoop()) {
        loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->padStopGated();
            return kIOReturnSuccess;
        }, this);
    } else {
        padStopGated();
    }
}
