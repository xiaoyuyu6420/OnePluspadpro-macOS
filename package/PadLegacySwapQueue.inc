// The macOS family calls this predicate with an active queue as well as from
// its no-client path. Keep the display's existing fixed-mode answer.
    bool are_timings_enabled() const override {
        __atomic_fetch_add(&opd2404_display_queue_events[0], 1u, __ATOMIC_RELAXED);
        return false;
    }

    void clear_up_swap_queue_gated() override {
        __atomic_fetch_add(&opd2404_display_queue_events[1], 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&opd2404_display_queue_events[2], validatedCount(), __ATOMIC_RELAXED);
        if (fenceTimer) fenceTimer->cancelTimeout();
        fenceFor = nullptr;
        fenceTarget = 0;
        fenceSince = 0;
        fenceCaptured = fenceSlow = traceGpuComplete = false;
        for (unsigned i = 0; i < sizeof(validated) / sizeof(validated[0]); ++i) {
            validated[i] = nullptr;
            validatedAt[i] = 0;
            traceRequestIds[i] = 0;
        }
        gpuRequest = nullptr;
        gpuRetired = transferred = false;
        // The family owns the queue references and the notifications to its clients.
        IOMobileFramebufferLegacy::clear_up_swap_queue_gated();
    }
