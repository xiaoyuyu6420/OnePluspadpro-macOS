// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PadA750DcvsSource.h"

// The OnePlus Gen7 driver selects countable 0x20 for XO counter 0. It ticks
// at 19.2 MHz while the GPU is busy, independently of its current GX clock.
static constexpr uint32_t padBusyMask = 0x23b0e, padCounterSelect = 0x1f841;
static constexpr uint32_t padCounterEnable = 0x1f840, padBusyLow = 0x1f844;
static constexpr unsigned padTopLevel = sizeof(padGpuMHz) / sizeof(padGpuMHz[0]) - 1;
static uint32_t padDcvsState, padDcvsPeakMHz, padDcvsBusy;
static uint64_t padGpuObservedBusyMs;
static uint32_t padDcvsBcl, padDcvsBclError;
static uint64_t padLastDisplayWait;
static uint32_t padDisplayBoosts;
extern "C" int opd2404_gpu_display_wake;
extern "C" int opd2404_gpu_measured_bw;
static uint64_t padPendingDisplayWait;
static uint32_t padGovernorArmed, padGovernorEarlyWakes, padGovernorEarlyRaises;
static uint32_t padGovernorHintSamples, padGovernorHintRaises;
static uint64_t padGovernorHintDelayUs;
static uint32_t padRbbmCyclesMHz, padRbbmPeakMHz, padRbbmActiveSamples;
static uint32_t padGpuAverageBwState, padGpuAverageBwVotes;
static uint32_t padBusMeterState, padBusWindows, padBusRejected, padBusMeasuredMBps;
static uint32_t padBusAppliedMBps, padBusOnlyVotes, padBusVoteFailures;
static int padDcvsTemperature;
static uint32_t padWarmLimitSamples, padCoolingSamples;
static uint32_t padSensorRetriesRecovered, padInvalidSensors, padInvalidBusySamples, padHotSamples;
static uint32_t padGpuTemperaturePolls, padGpuIdleTemperatureReuses;

extern "C" volatile uint32_t native_adreno_job_time[8];
extern "C" volatile uint64_t native_adreno_fence_wake[8];

// Only the governor submits HFI votes. The display workloop coalesces retries
// for its current sampling interval and wakes the governor if it can accelerate.
static void padSignalDisplayWait()
{
    const uint64_t now = mach_absolute_time();
    __atomic_store_n(&padLastDisplayWait, now, __ATOMIC_RELAXED);
    uint64_t empty = 0;
    if (__atomic_compare_exchange_n(&padPendingDisplayWait, &empty, now, false,
            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED) && __atomic_load_n(&padGovernorArmed, __ATOMIC_SEQ_CST))
        thread_wakeup(event_t(&padGovernorArmed));
}

static bool padWaitForDisplayDemand(bool eligible, unsigned intervalMs, uint64_t previousTime)
{
    if (!eligible || !__atomic_load_n(&opd2404_gpu_display_wake, __ATOMIC_RELAXED)) {
        IOSleep(intervalMs);
        return false;
    }
    uint64_t deadline;
    clock_interval_to_deadline(intervalMs, kMillisecondScale, &deadline);
    if (assert_wait_deadline(event_t(&padGovernorArmed), THREAD_UNINT, deadline) != THREAD_WAITING)
        return false;
    __atomic_store_n(&padGovernorArmed, 1u, __ATOMIC_SEQ_CST);
    bool early = true;
    if (__atomic_load_n(&padPendingDisplayWait, __ATOMIC_SEQ_CST))
        clear_wait(current_thread(), THREAD_AWAKENED);
    else
        early = thread_block(THREAD_CONTINUE_NULL) == THREAD_AWAKENED;
    __atomic_store_n(&padGovernorArmed, 0u, __ATOMIC_RELEASE);
    if (!early || mach_absolute_time() >= deadline) return false;
    // Preserve a useful integration interval for the 19.2 MHz busy counter.
    uint64_t minimum;
    nanoseconds_to_absolutetime(2000000, &minimum);
    if (mach_absolute_time() - previousTime < minimum &&
        assert_wait_deadline(event_t(&padPendingDisplayWait), THREAD_UNINT, previousTime + minimum) == THREAD_WAITING)
        thread_block(THREAD_CONTINUE_NULL);
    __atomic_add_fetch(&padGovernorEarlyWakes, 1u, __ATOMIC_RELAXED);
    return true;
}

static bool padSerializeGovernor(void *, void *, OSSerialize *serializer)
{
    OSSharedPtr<OSDictionary> sample(OSDictionary::withCapacity(6), OSNoRetain);
    if (!sample) return false;
    const struct { const char *name; uint64_t value; } fields[] = {
        {"DisplayWakeEnabled", uint64_t(__atomic_load_n(&opd2404_gpu_display_wake, __ATOMIC_RELAXED))},
        {"EarlyWakes", __atomic_load_n(&padGovernorEarlyWakes, __ATOMIC_RELAXED)},
        {"EarlyRaises", __atomic_load_n(&padGovernorEarlyRaises, __ATOMIC_RELAXED)},
        {"HintSamples", __atomic_load_n(&padGovernorHintSamples, __ATOMIC_RELAXED)},
        {"HintRaises", __atomic_load_n(&padGovernorHintRaises, __ATOMIC_RELAXED)},
        {"HintDelayUS", __atomic_load_n(&padGovernorHintDelayUs, __ATOMIC_RELAXED)},
        {"MeasuredBandwidthEnabled", uint64_t(__atomic_load_n(&opd2404_gpu_measured_bw, __ATOMIC_RELAXED))},
        {"BusMeterState", __atomic_load_n(&padBusMeterState, __ATOMIC_RELAXED)},
        {"BusWindows", __atomic_load_n(&padBusWindows, __ATOMIC_RELAXED)},
        {"BusRejectedWindows", __atomic_load_n(&padBusRejected, __ATOMIC_RELAXED)},
        {"BusMeasuredMBps", __atomic_load_n(&padBusMeasuredMBps, __ATOMIC_RELAXED)},
        {"BusAppliedMBps", __atomic_load_n(&padBusAppliedMBps, __ATOMIC_RELAXED)},
        {"BusOnlyVotes", __atomic_load_n(&padBusOnlyVotes, __ATOMIC_RELAXED)},
        {"BusVoteFailures", __atomic_load_n(&padBusVoteFailures, __ATOMIC_RELAXED)},
        {"TemperaturePolls", __atomic_load_n(&padGpuTemperaturePolls, __ATOMIC_RELAXED)},
        {"IdleTemperatureReuses", __atomic_load_n(&padGpuIdleTemperatureReuses, __ATOMIC_RELAXED)}
    };
    for (const auto &field : fields) {
        OSSharedPtr<OSNumber> value(OSNumber::withNumber(field.value, 64), OSNoRetain);
        if (!value || !sample->setObject(field.name, value.get())) return false;
    }
    return sample->serialize(serializer);
}

static bool padSerializeFenceTiming(void *, void *, OSSerialize *serializer)
{
    // Sample existing native completion counters on demand, including the
    // periodic recovery pass that may wake a user waiting for a fence.
    uint64_t uptime;
    absolutetime_to_nanoseconds(mach_absolute_time(), &uptime);
    const struct { const char *key; uint64_t value; } fields[] = {
        {"UptimeNS", uptime},
        {"FenceIRQs", native_adreno_fence_wake[1]},
        {"CompletionPasses", native_adreno_fence_wake[2]},
        {"IRQWaitersWoken", native_adreno_fence_wake[3]},
        {"WaitsSlept", native_adreno_fence_wake[4]},
        {"DeadlineExpiries", native_adreno_fence_wake[5]},
        {"PeriodicWaitersWoken", native_adreno_fence_wake[6]},
        {"RingWakeCalls", __atomic_load_n(&padGpuIdleWakeGeneration, __ATOMIC_RELAXED)},
        {"RingSleeps", __atomic_load_n(&padGpuIdleSleeps, __ATOMIC_RELAXED)},
        {"RingTimeouts", __atomic_load_n(&padGpuIdleTimeouts, __ATOMIC_RELAXED)},
    };
    OSSharedPtr<OSDictionary> sample(OSDictionary::withCapacity(sizeof(fields) / sizeof(fields[0])), OSNoRetain);
    if (!sample) return false;
    for (const auto &field : fields) {
        OSSharedPtr<OSNumber> value(OSNumber::withNumber(field.value, 64), OSNoRetain);
        if (!value || !sample->setObject(field.key, value.get())) return false;
    }
    return sample->serialize(serializer);
}

static bool padSerializeGpuTiming(void *, void *, OSSerialize *serializer)
{
    auto *sample = OSDictionary::withCapacity(16);
    if (!sample) return false;
    auto setNumber = [&](const char *key, uint64_t value, unsigned bits) {
        auto *number = OSNumber::withNumber(value, bits);
        if (!number) return false;
        const bool stored = sample->setObject(key, number);
        number->release();
        return stored;
    };
    // The governor publishes validated wall and busy milliseconds in the same word.
    // Retirement counts include software-timed jobs when a CP timestamp is missing.
    const uint64_t activity = __atomic_load_n(&padGpuObservedBusyMs, __ATOMIC_RELAXED);
    const uint32_t currentLevel = native_gpu_dcvs[1];
    const uint32_t currentMHz = currentLevel <= padTopLevel ? padGpuMHz[currentLevel] : 0;
    const int tempDeciC = __atomic_load_n(&padDcvsTemperature, __ATOMIC_RELAXED);
    uint32_t jobs[5];
    for (unsigned i = 0; i < 5; ++i) jobs[i] = native_adreno_job_time[i];
    uint64_t uptime = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &uptime);
    const bool ok = setNumber("UptimeNS", uptime, 64) &&
        setNumber("ObservedMS", uint32_t(activity >> 32), 32) &&
        setNumber("BusyMS", uint32_t(activity), 32) &&
        setNumber("TimedJobs", jobs[0], 32) &&
        setNumber("CPStampedJobs", jobs[1], 32) &&
        setNumber("JobsOver8MS", jobs[2], 32) &&
        setNumber("JobsOver16MS", jobs[3], 32) &&
        setNumber("JobsOver33MS", jobs[4], 32) &&
        setNumber("CoolingSamples", __atomic_load_n(&padCoolingSamples, __ATOMIC_RELAXED), 32) &&
        setNumber("WarmLimitedSamples", __atomic_load_n(&padWarmLimitSamples, __ATOMIC_RELAXED), 32) &&
        setNumber("HotSamples", __atomic_load_n(&padHotSamples, __ATOMIC_RELAXED), 32) &&
        setNumber("CurrentLevel", currentLevel, 32) &&
        setNumber("CurrentMHz", currentMHz, 32) &&
        setNumber("PeakMHz", __atomic_load_n(&padDcvsPeakMHz, __ATOMIC_RELAXED), 32) &&
        setNumber("BusyPct", __atomic_load_n(&padDcvsBusy, __ATOMIC_RELAXED), 32) &&
        setNumber("TempDeciC", uint64_t(int64_t(tempDeciC)), 64) &&
        sample->serialize(serializer);
    sample->release();
    return ok;
}

static bool padGpuTemperature(uintptr_t base, int &hottest)
{
    hottest = -400;
    // Signed deci-Celsius. The bound stock thermal zones use TSENS2 IDs 1..8.
    for (unsigned id = 1; id <= 8; ++id) {
        const unsigned offset = 0xa0 + 4 * id;
        constexpr uint32_t valid = 1u << 21;
        uint32_t value = read32(base, offset);
        // The stock TSENS2 driver can catch a conversion in progress. It
        // samples the same status register up to three times. Require VALID
        // on the accepted sample, including the last attempt.
        const bool retry = !(value & valid);
        for (unsigned attempt = 1; !(value & valid) && attempt < 3; ++attempt)
            value = read32(base, offset);
        if (value == UINT32_MAX || !(value & valid)) return false;
        int temperature = value & 0xfff;
        if (temperature & 0x800) temperature -= 4096;
        if (temperature < -400 || temperature > 1500) return false;
        if (retry) __atomic_fetch_add(&padSensorRetriesRecovered, 1u, __ATOMIC_RELAXED);
        if (temperature > hottest) hottest = temperature;
    }
    __atomic_store_n(&padDcvsTemperature, hottest, __ATOMIC_RELAXED);
    return true;
}

static constexpr unsigned padDdrLevels = sizeof(padGpuDdrKbps) / sizeof(padGpuDdrKbps[0]);
static constexpr uint64_t padFullDdrKbps = uint64_t(padGpuDdrKbps[padDdrLevels - 1]) * 4;

// Gen7.9.1 GBIF PERF slots on this tablet count AXI1/0 writes and AXI1/0
// reads. The separate GBIF power counters share the enable register.
struct PadGpuBusMeter {
    static constexpr unsigned enableReg = 0x3cc0, selectReg = 0x3cc2, low0 = 0x3cc4;
    static constexpr unsigned beatSelectors = 47 | (46u << 8) | (35u << 16) | (34u << 24);
    uint32_t savedSelect = 0, previous[4]{};
    uint64_t start = 0;
    bool owned = false, valid = false;
    uint32_t mbps = 0;

    bool read(unsigned reg, uint32_t &value) {
        auto &io = padA750GmuDevice.io;
        return !io.read32(io.cookie, ShengGmuGpu, reg * 4, &value);
    }
    bool write(unsigned reg, uint32_t value) {
        auto &io = padA750GmuDevice.io;
        return !io.write32(io.cookie, ShengGmuGpu, reg * 4, value) && !io.barrier(io.cookie);
    }
    void release() {
        uint32_t enabled, selection;
        if (owned && read(selectReg, selection) && selection == beatSelectors &&
            read(enableReg, enabled) && enabled != UINT32_MAX && write(enableReg, enabled & ~15u))
            (void)write(selectReg, savedSelect);
        owned = valid = false;
    }
    bool prepare() {
        uint32_t enabled;
        if (!read(enableReg, enabled) || enabled == UINT32_MAX || !read(selectReg, savedSelect))
            return false;
        if (enabled & 15u)
            return (enabled & 15u) == 15u && savedSelect == beatSelectors;
        owned = true;
        // Use deltas from a fresh baseline. No counter reset is needed.
        return write(selectReg, beatSelectors) && write(enableReg, enabled | 15u);
    }
    bool sample(uint64_t now) {
        uint64_t ns = 0;
        if (start) absolutetime_to_nanoseconds(now - start, &ns);
        if (start && ns < 50000000) return true;
        uint32_t enabled, selection;
        if (!read(enableReg, enabled) || enabled == UINT32_MAX || (enabled & 15u) != 15u ||
            !read(selectReg, selection) || selection != beatSelectors) return false;
        uint64_t beats = 0;
        for (unsigned i = 0; i < 4; ++i) {
            uint32_t current;
            if (!read(low0 + i, current)) return false;
            beats += uint32_t(current - previous[i]);
            previous[i] = current;
        }
        start = now;
        // At 66 GB/s even one channel cannot wrap its low word in 200 ms.
        // A domain reset or scheduling gap invalidates the affected window.
        valid = ns && ns <= 200000000 && beats * 32 <= (ns / 1000 + 1) * padFullDdrKbps / 1000;
        if (valid) {
            const uint64_t wholeBeatsPerUs = beats / (ns / 1000);
            const uint32_t measured = uint32_t((wholeBeatsPerUs * 32 * 1000000) >> 20);
            mbps = ((measured + 49) / 50) * 50;
            __atomic_store_n(&padBusMeasuredMBps, mbps, __ATOMIC_RELAXED);
            __atomic_add_fetch(&padBusWindows, 1u, __ATOMIC_RELAXED);
        } else if (ns) __atomic_add_fetch(&padBusRejected, 1u, __ATOMIC_RELAXED);
        return true;
    }
};

static bool padGpuVote(unsigned level, uint32_t measuredMBps = 0)
{
    unsigned bandwidth = 0;
    if (ShengGmuPerfVote(level, &bandwidth) != level || !bandwidth) return false;
    uint32_t busVote = bandwidth;
    if (padGpuAverageBwState == 2) {
        if (bandwidth >= padDdrLevels) return false;
        // kgsl_bus uses 25% of IB for a zero/default measurement.
        if (!measuredMBps) measuredMBps = uint32_t(uint64_t(padGpuDdrKbps[bandwidth]) * 25 / 100000);
        const uint32_t quantized = measuredMBps >= padFullDdrKbps / 1000 ? 0xfffe :
            uint32_t(uint64_t(measuredMBps) * 1000 * 65536 / padFullDdrKbps);
        busVote |= ((quantized ? quantized : 1) << 16) | 0x100;
    }
    const uint32_t vote[] = {1, level, busVote};
    uint32_t header = 0, error = 0;
    if (padA750HfiExchange(30, vote, 3, header, error) != AdrenoHfiSuccess || error) return false;
    if (padGpuAverageBwState == 2) {
        ++padGpuAverageBwVotes;
        __atomic_store_n(&padBusAppliedMBps, measuredMBps, __ATOMIC_RELAXED);
    }
    native_gpu_dcvs[1] = level;
    native_gpu_dcvs[2] = native_gpu_dcvs[2] + 1;
    if (padGpuMHz[level] > __atomic_load_n(&padDcvsPeakMHz, __ATOMIC_RELAXED))
        __atomic_store_n(&padDcvsPeakMHz, padGpuMHz[level], __ATOMIC_RELAXED);
    return true;
}

static void padGovernA750()
{
    auto thermal = padMapA750Mmio(padGpuThermalBase, 0x100);
    int temperature = 0;
    if (!thermal) {
        __atomic_store_n(&padDcvsState, 5u, __ATOMIC_RELAXED);
        return;
    }
    // TSENS may start converting after GX becomes available. Keep the boot
    // vote until all eight stock zones have supplied valid temperatures.
    for (unsigned delayMs = 32; !padGpuTemperature(thermal->getVirtualAddress(), temperature);) {
        IOSleep(delayMs);
        if (delayMs < 1024) delayMs *= 2;
    }
    __atomic_store_n(&padDcvsState, 2u, __ATOMIC_RELAXED);
    uint32_t selected = 0, enabled = 0, mask = 0, previous = 0;
    if (!padA750HfiHealthy() || padReadA750HfiCore(padCounterSelect, selected) ||
        padReadA750HfiCore(padCounterEnable, enabled) || padReadA750HfiCore(padBusyMask, mask) ||
        enabled == UINT32_MAX || selected == UINT32_MAX || mask == UINT32_MAX) return;
    if ((enabled & 1) && ((selected & 0xff) != 0x20 || mask != 0xff000000)) return;
    if (!(enabled & 1) && (padWriteA750HfiCore(padBusyMask, 0xff000000) ||
        padWriteA750HfiCore(padCounterSelect, (selected & ~0xffu) | 0x20) ||
        padWriteA750HfiCore(padCounterEnable, enabled | 1))) return;
    if (padReadA750HfiCore(padBusyLow, previous)) return;
    uint64_t previousTime = mach_absolute_time(), quiet = 0, window = 0, busyWindow = 0;
    uint64_t observedNs = 0, gpuBusyNs = 0;
    uint64_t residency[padTopLevel + 1] = {};
    uint32_t previousCycles = 0;
    unsigned previousLevel = 0;
    bool haveCycles = false;
    bool cooling = false;
    unsigned level = 1;
    unsigned ceiling = 4, extended = 0, average = 0, idleTemperature = 0;
    PE_get_default("opd2404-gpu-stock-dvfs", &extended, sizeof(extended));
    PE_get_default("opd2404-gpu-average-bw", &average, sizeof(average));
    PE_get_default("opd2404-gpu-idle-thermal", &idleTemperature, sizeof(idleTemperature));
    native_gpu_dcvs[0] = 1;
    __atomic_store_n(&padDcvsState, 3u, __ATOMIC_RELAXED);
    __atomic_store_n(&padDcvsPeakMHz, padGpuMHz[level], __ATOMIC_RELAXED);
    bool eligible = false;
    PadGpuBusMeter meter{};
    uint32_t lastMeasured = 0;
    uint64_t nextIdleTemperaturePoll = 0;
    uint64_t idleTemperatureInterval;
    nanoseconds_to_absolutetime(64000000, &idleTemperatureInterval);
    bool temperatureValid = true;
    // Keep the existing trip and resume thresholds for both qualification arms.
    constexpr int coolingTemperature = padGpuTrip - padGpuHysteresis;
    constexpr int resumeTemperature = padGpuTrip - 2 * padGpuHysteresis;
    for (;;) {
        const bool early = padWaitForDisplayDemand(eligible, extended ? 12 : 32, previousTime);
        uint32_t ticks = 0;
        if (!padA750HfiHealthy() || padReadA750HfiCore(padBusyLow, ticks)) break;
        const uint64_t firstHint = __atomic_exchange_n(&padPendingDisplayWait, uint64_t(0), __ATOMIC_ACQ_REL);
        const uint64_t now = mach_absolute_time();
        if (firstHint) {
            uint64_t delay;
            absolutetime_to_nanoseconds(now - firstHint, &delay);
            __atomic_add_fetch(&padGovernorHintDelayUs, delay / 1000, __ATOMIC_RELAXED);
            __atomic_add_fetch(&padGovernorHintSamples, 1u, __ATOMIC_RELAXED);
        }
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(now - previousTime, &ns);
        const uint64_t busyNs = uint64_t(uint32_t(ticks - previous)) * 625 / 12;
        previous = ticks;
        previousTime = now;
        // Drop to the stock floor on a missing sensor or an anomalous counter.
        const bool validBusy = ns && ns <= 1000000000 && busyNs <= ns + 1000000;
        if (validBusy) {
            // Sample again for display demand, more active votes or a warm GPU.
            const bool idleAtFloor = level == 1 && !busyNs && !firstHint && !early;
            if (idleTemperature == 1 && idleAtFloor && !cooling && temperatureValid &&
                temperature <= resumeTemperature && now < nextIdleTemperaturePoll) {
                __atomic_add_fetch(&padGpuIdleTemperatureReuses, 1u, __ATOMIC_RELAXED);
            } else {
                temperatureValid = padGpuTemperature(thermal->getVirtualAddress(), temperature);
                nextIdleTemperaturePoll = now + idleTemperatureInterval;
                __atomic_add_fetch(&padGpuTemperaturePolls, 1u, __ATOMIC_RELAXED);
            }
        }
        const bool observed = validBusy && temperatureValid;
        if (!validBusy) __atomic_fetch_add(&padInvalidBusySamples, 1u, __ATOMIC_RELAXED);
        else if (!observed) __atomic_fetch_add(&padInvalidSensors, 1u, __ATOMIC_RELAXED);
        else if (temperature >= coolingTemperature)
            __atomic_fetch_add(&padHotSamples, 1u, __ATOMIC_RELAXED);
        if (!observed || temperature >= coolingTemperature) cooling = true;
        else if (temperature <= resumeTemperature) cooling = false;
        const uint64_t busy = observed ? (busyNs < ns ? busyNs : ns) : 0;
        const unsigned percent = observed ? unsigned(busy * 100 / ns) : 0;
        __atomic_store_n(&padDcvsBusy, percent, __ATOMIC_RELAXED);
        // A7xx RBBM ALWAYS_COUNT counts GX cycles (slot selector zero).
        // Leave the selectors untouched. A sample can include clock gating,
        // so keep the active peak only under a steady vote and high GPU load.
        auto &io = padA750GmuDevice.io;
        uint32_t selector = UINT32_MAX, cycles = 0;
        const bool counted = extended && percent >= 70 && __atomic_load_n(&padA750GraphicsReady, __ATOMIC_ACQUIRE) &&
            padA750Accelerator && !io.read32(io.cookie, ShengGmuGpu, 0x507 * 4, &selector) &&
            !selector && !io.read32(io.cookie, ShengGmuGpu, 0x31c * 4, &cycles);
        if (counted && haveCycles && previousLevel == level && observed && percent >= 95) {
            const unsigned mhz = uint64_t(uint32_t(cycles - previousCycles)) * 1000 / ns;
            if (mhz && mhz <= 1000) {
                __atomic_store_n(&padRbbmCyclesMHz, mhz, __ATOMIC_RELAXED);
                if (mhz > padRbbmPeakMHz) __atomic_store_n(&padRbbmPeakMHz, mhz, __ATOMIC_RELAXED);
                __atomic_add_fetch(&padRbbmActiveSamples, 1u, __ATOMIC_RELAXED);
            }
        }
        previousCycles = cycles;
        previousLevel = level;
        haveCycles = counted;
        if (extended && !__atomic_load_n(&padDcvsBcl, __ATOMIC_RELAXED) && __atomic_load_n(&padA750GraphicsReady, __ATOMIC_ACQUIRE) &&
            padA750Accelerator && !cooling && observed) {
            // The stock Gen7.9.0 catalog enables BCL with data=1 after the
            // original ZAP authenticates. GPU service publication follows ZAP.
            const uint32_t command[] = {11, 1, 1};
            uint32_t header = 0, error = 0;
            const auto result = padA750HfiExchange(11, command, 3, header, error);
            const bool accepted = result == AdrenoHfiSuccess && !error;
            __atomic_store_n(&padDcvsBclError, result == AdrenoHfiSuccess ? error : uint32_t(result), __ATOMIC_RELAXED);
            __atomic_store_n(&padDcvsBcl, accepted ? 1u : 2u, __ATOMIC_RELAXED);
            if (accepted) ceiling = padTopLevel;
        }
        if (extended && average == 1 && !padGpuAverageBwState && padDcvsBcl == 1) {
            const uint32_t query[] = {122, 0};  // HFI_VALUE_GMU_AB_VOTE
            uint32_t header = 0, error = 0, capability = 0;
            const auto rc = padA750HfiExchange(12, query, 2, header, error, &capability);
            padGpuAverageBwState = rc == AdrenoHfiSuccess && !error && capability == 1 ? 2 : 1;
        }
        const uint64_t wait = __atomic_load_n(&padLastDisplayWait, __ATOMIC_RELAXED);
        uint64_t ageNs = UINT64_MAX;
        if (wait && now >= wait) absolutetime_to_nanoseconds(now - wait, &ageNs);
        // A monitored 120 Hz swap spent at least 2 ms waiting on a real
        // producer fence. Two more refresh periods cover its next render.
        const bool displayBound = extended && ceiling == padTopLevel && observed &&
            percent >= 10 && ageNs <= 16666667;
        unsigned target = level;
        if (cooling) {
            target = 1;
            quiet = 0;
        } else if (percent >= 40 || displayBound) {
            if (displayBound && percent < 40 && level < ceiling)
                __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
            target = ceiling;
            quiet = 0;
        } else if (percent >= 25 && level < ceiling) {
            target = level + 3 <= ceiling ? level + 3 : ceiling;
            quiet = 0;
        } else if (percent < 20) {
            quiet += ns;
            if (quiet >= 400000000) {
                target = percent ? (level > 2 ? level - 2 : 1) : 1;
                quiet = 0;
            }
        } else quiet = 0;
        // Ease into the existing thermal floor across its hysteresis band.
        // Use only approved GMU levels and keep the full cooldown latch.
        if (cooling) {
            __atomic_fetch_add(&padCoolingSamples, 1u, __ATOMIC_RELAXED);
        } else if (extended && observed && temperature > resumeTemperature) {
            const unsigned headroom = unsigned(coolingTemperature - temperature);
            const unsigned limit = 1 + (ceiling - 1) * headroom / padGpuHysteresis;
            if (target > limit) {
                target = limit;
                __atomic_fetch_add(&padWarmLimitSamples, 1u, __ATOMIC_RELAXED);
            }
        }
        if (observed) {
            window += ns;
            residency[level] += ns;
            busyWindow += busy;
            observedNs += ns;
            gpuBusyNs += busy;
            // Publish both millisecond counters in one snapshot. Each wraps after 49 days.
            const uint64_t pair = (observedNs / 1000000 << 32) | uint32_t(gpuBusyNs / 1000000);
            __atomic_store_n(&padGpuObservedBusyMs, pair, __ATOMIC_RELAXED);
        }
        if (window >= 10000000000ull) {
            native_gpu_dcvs[4] = uint32_t(100 * busyWindow / window);
            for (unsigned i = 1; i <= padTopLevel; ++i) {
                if (4+i < sizeof(native_gpu_dcvs) / sizeof(native_gpu_dcvs[0]))
                    native_gpu_dcvs[4+i] = uint32_t(100 * residency[i] / window);
                residency[i] = 0;
            }
            window = busyWindow = 0;
        }
        if (padGpuAverageBwState == 2 && !padBusMeterState) {
            const bool ready = meter.prepare();
            if (!ready) meter.release();
            __atomic_store_n(&padBusMeterState, ready ? 1u : 2u, __ATOMIC_RELAXED);
        }
        if (padBusMeterState == 1 && !meter.sample(now)) {
            meter.release();
            __atomic_store_n(&padBusMeterState, 2u, __ATOMIC_RELAXED);
        }
        uint32_t measured = meter.valid && observed && !cooling && temperature <= resumeTemperature &&
            __atomic_load_n(&opd2404_gpu_measured_bw, __ATOMIC_RELAXED) ? meter.mbps : 0;
        if (level != target || measured != lastMeasured) {
            bool accepted = padGpuVote(target, measured);
            if (!accepted && measured) {
                __atomic_add_fetch(&padBusVoteFailures, 1u, __ATOMIC_RELAXED);
                meter.release();
                __atomic_store_n(&padBusMeterState, 3u, __ATOMIC_RELAXED);
                measured = 0;
                if (padA750HfiHealthy()) accepted = padGpuVote(target);
            }
            if (!accepted) { native_gpu_dcvs[3] = native_gpu_dcvs[3] + 1; break; }
            if (level == target) __atomic_add_fetch(&padBusOnlyVotes, 1u, __ATOMIC_RELAXED);
            lastMeasured = measured;
            if (target > level && firstHint) {
                __atomic_add_fetch(&padGovernorHintRaises, 1u, __ATOMIC_RELAXED);
                if (early) __atomic_add_fetch(&padGovernorEarlyRaises, 1u, __ATOMIC_RELAXED);
            }
            level = target;
        }
        eligible = extended && observed && !cooling && temperature < resumeTemperature &&
                   ceiling == padTopLevel && level < ceiling;
    }
    if (padA750HfiHealthy()) {
        meter.release();
        if (level > 1 || lastMeasured) (void)padGpuVote(1);
    }
    native_gpu_dcvs[0] = 0;
    __atomic_store_n(&padDcvsState, 4u, __ATOMIC_RELAXED);
}

static void padA750DcvsWorker(void *, wait_result_t)
{
    padGovernA750();
    thread_terminate(current_thread());
}

static void padStartA750Dcvs()
{
    unsigned enabled = 1;
    PE_parse_boot_argn("gpu-dcvs", &enabled, sizeof(enabled));
    if (!enabled) return;
    __atomic_store_n(&padDcvsState, 1u, __ATOMIC_RELAXED);
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(padA750DcvsWorker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else __atomic_store_n(&padDcvsState, 6u, __ATOMIC_RELAXED);
}
