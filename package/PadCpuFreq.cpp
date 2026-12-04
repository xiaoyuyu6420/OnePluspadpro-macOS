// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 / SM8650 4-domain CPU EPSS + L3 DVFS driver.
// Hardware domains from bound OPD2404 stock FDT (qcom,cpufreq-epss):
//   domain 0 (0x17d91000): cpu 0, 1       (2x Cortex-A520, E cluster)
//   domain 1 (0x17d92000): cpu 5, 6       (2x Cortex-A720-low, P cluster)
//   domain 2 (0x17d93000): cpu 7          (1x Cortex-X4, Prime cluster)
//   domain 3 (0x17d94000): cpu 2, 3, 4    (3x Cortex-A720-high, P cluster)
//   L3 EPSS  (0x17d90000): shared-offset vote 0x90, LUT 0x100
// Boot arg `opd2404-cpufreq=<mode>` (default 4):
//   0  disabled
//   1  read-only: map windows, parse LUTs, report live state
//   3  static max non-turbo level on all 4 domains + L3
//   4  16 ms dynamic governor with GPU frame floor + L3 scaling
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <mach/mach_time.h>

extern "C" {
extern uint64_t opd2404_cpu_idle_mach(int cpu) __attribute__((weak_import));
extern uint32_t processor_avail_count;
extern bool sched_is_cpu_init_completed(void);
#ifdef XNU_PAD_A750_GRAPHICS
extern volatile uint32_t native_adreno_method_stats[20][4];
extern uint32_t opd2404_direct_latches;
#endif
}

namespace {
constexpr unsigned kDomains = 4;
constexpr unsigned kCpus = 8;
constexpr uint64_t kDomainBase[kDomains] = {0x17d91000, 0x17d92000, 0x17d93000, 0x17d94000};
constexpr unsigned kDomainCpus[kDomains] = {2, 2, 1, 3};
constexpr unsigned kCpuDomain[kCpus] = {0, 0, 3, 3, 3, 1, 1, 2};
constexpr uint64_t kL3Base = 0x17d90000;
constexpr uint64_t kWindowSize = 0x1000;
constexpr uint32_t kRegEnable = 0x0;
constexpr uint32_t kRegDomainState = 0x20;
constexpr uint32_t kRegL3Vote = 0x90;
constexpr uint32_t kRegDcvsCtrl = 0xb0;
constexpr uint32_t kRegFreqLut = 0x100;
constexpr uint32_t kRegPerfState = 0x320;
constexpr unsigned kLutEntries = 40;
constexpr uint32_t kXoKHz = 19200;
constexpr uint32_t kGpllHalfKHz = 300000;

struct Window {
    IOMemoryMap *map;
    uintptr_t va;
    int voted;
    uint32_t votedKHz;
    uint32_t preKHz;
    uint32_t minKHz;
    uint32_t maxKHz;
    unsigned rawRows;
    unsigned usableRows;
    uint32_t dcvsCtrl;
};

struct Levels {
    unsigned count;
    uint8_t index[kLutEntries];
    uint32_t khz[kLutEntries];
};

Window gDomain[kDomains], gL3;
Levels gLevels[kDomains], gL3Levels;
unsigned gMode = 4;
uint32_t gCapKHz = 0;
uint32_t gFloorKHz = 0;
unsigned gFrameMs = 300;
unsigned gFramePct = 60;
bool gTabletTail, gL3DemandOnly;
uint64_t gLastInput;
struct FramePolicyStats {
    uint64_t observedTicks, floorTicks, fastTicks, l3PeakTicks;
    uint64_t shortWindows, fullWindows, idlePresents, invalidPresents;
};
FramePolicyStats gFramePolicyStats;
IOLock *gLock = nullptr;
unsigned gStarted = 0;
volatile uint32_t gStage = 0;
volatile uint32_t gGovChanges[kDomains];
volatile uint32_t gGovMeanMHz[kDomains];
volatile uint32_t gGovMeanBusy[kDomains];
volatile uint32_t gThrottleBusy[kDomains];
volatile uint32_t gThrottleHits[kDomains];
volatile uint32_t gThrottleMinMHz[kDomains];
volatile uint32_t gFrameWindows = 0;
volatile uint32_t gCurBusyPm[kDomains];

inline uint32_t rd32(uintptr_t base, uint32_t reg) {
    return *reinterpret_cast<volatile uint32_t *>(base + reg);
}

inline void wr32(uintptr_t base, uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

inline uint32_t lutKHz(uint32_t row) {
    const uint32_t src = row >> 30;
    const uint32_t lval = row & 0xff;
    return src ? kXoKHz * lval : kGpllHalfKHz;
}

bool mapWindow(Window &w, uint64_t base) {
    IODeviceMemory *mem = IODeviceMemory::withRange(base, kWindowSize);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
    w.voted = -1;
    return w.va != 0;
}

void buildLevels(Window &w, Levels &l, bool filterTurbo) {
    l.count = 0;
    w.rawRows = 0;
    uint32_t prev = 0;
    for (unsigned i = 0; i < kLutEntries; ++i) {
        const uint32_t row = rd32(w.va, kRegFreqLut + i * 4);
        const uint32_t khz = lutKHz(row);
        if (!khz || (i > 0 && khz == prev)) break;
        w.rawRows = i + 1;
        prev = khz;
        if (filterTurbo && ((row >> 16) & 7) == 1) continue;
        if (gCapKHz && khz > gCapKHz) continue;
        unsigned at = l.count;
        while (at > 0 && l.khz[at - 1] > khz) {
            l.khz[at] = l.khz[at - 1];
            l.index[at] = l.index[at - 1];
            --at;
        }
        l.khz[at] = khz;
        l.index[at] = static_cast<uint8_t>(i);
        ++l.count;
    }
    // Fallback if turbo filtering removed every row (e.g., single-core cluster).
    if (!l.count && filterTurbo) {
        buildLevels(w, l, false);
        return;
    }
    if (gFloorKHz && l.count > 1) {
        unsigned first = 0;
        while (first + 1 < l.count && l.khz[first] < gFloorKHz) ++first;
        for (unsigned i = first; i < l.count; ++i) {
            l.khz[i - first] = l.khz[i];
            l.index[i - first] = l.index[i];
        }
        l.count -= first;
    }
    w.usableRows = l.count;
    w.minKHz = l.count ? l.khz[0] : 0;
    w.maxKHz = l.count ? l.khz[l.count - 1] : 0;
}

void setDomainLevel(unsigned d, unsigned at) {
    Window &w = gDomain[d];
    const uint32_t level = gLevels[d].index[at];
    wr32(w.va, kRegPerfState, level);
    const uint32_t dcvs = rd32(w.va, kRegDcvsCtrl);
    w.dcvsCtrl = dcvs;
    if (dcvs & 1) {
        for (unsigned c = 1; c < kDomainCpus[d]; ++c) {
            wr32(w.va, kRegPerfState + c * 4, level);
        }
    }
    w.voted = static_cast<int>(level);
    w.votedKHz = gLevels[d].khz[at];
}

void setL3Level(unsigned at) {
    if (!gL3.va || at >= gL3Levels.count) return;
    const uint32_t level = gL3Levels.index[at];
    if (gL3.voted == static_cast<int>(level)) return;
    wr32(gL3.va, kRegL3Vote, level);
    gL3.voted = static_cast<int>(level);
    gL3.votedKHz = gL3Levels.khz[at];
}

void initEnabledWindows(bool applyStaticVote) {
    for (unsigned d = 0; d < kDomains; ++d) {
        Window &w = gDomain[d];
        if (!w.va || !(rd32(w.va, kRegEnable) & 1)) continue;
        if (!w.usableRows) {
            w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
            w.dcvsCtrl = rd32(w.va, kRegDcvsCtrl);
            // Multi-core clusters skip 1-core-only turbo rows; 1-core Prime cluster keeps all rows.
            buildLevels(w, gLevels[d], kDomainCpus[d] > 1);
        }
        if (applyStaticVote && w.voted < 0 && gLevels[d].count) {
            setDomainLevel(d, gLevels[d].count - 1);
        }
    }
    if (gL3.va && (rd32(gL3.va, kRegEnable) & 1)) {
        if (!gL3.usableRows) {
            buildLevels(gL3, gL3Levels, false);
        }
        if (applyStaticVote && gL3.voted < 0 && gL3Levels.count) {
            setL3Level(gL3Levels.count - 1);
        }
    }
}

void governorThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "caihong-cpufreq");
    uint64_t lastIdle[kCpus] = {};
    uint64_t lastT = mach_absolute_time();
    for (unsigned c = 0; c < kCpus; ++c) {
        lastIdle[c] = opd2404_cpu_idle_mach ? opd2404_cpu_idle_mach(static_cast<int>(c)) : 0;
    }
    unsigned cur[kDomains] = {};
    unsigned down[kDomains] = {};
    unsigned quiet[kDomains] = {};
    bool ready[kDomains] = {};
    bool l3Ready = false;
    unsigned curL3 = 0;
    unsigned downL3 = 0;

    const bool tabletTail = __atomic_load_n(&gTabletTail, __ATOMIC_RELAXED);
    const bool l3DemandOnly = __atomic_load_n(&gL3DemandOnly, __ATOMIC_RELAXED);
    uint64_t frameEnd = 0;
#ifdef XNU_PAD_A750_GRAPHICS
    uint64_t frameAbs = 0, shortAbs = 0, stalePollAbs = 0;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(gFrameMs) * 1000000ull, &frameAbs);
    nanoseconds_to_absolutetime(150000000ull, &shortAbs);
    if (shortAbs > frameAbs) shortAbs = frameAbs;
    nanoseconds_to_absolutetime(64000000ull, &stalePollAbs);
    uint32_t submits = native_adreno_method_stats[5][0];
    uint32_t presents = __atomic_load_n(&opd2404_direct_latches, __ATOMIC_RELAXED);
#endif

    uint64_t winNs = 0;
    uint64_t khzNs[kDomains] = {};
    uint64_t busyNs[kDomains] = {};
    uint32_t changes[kDomains] = {};
    bool fastPoll = false;

    for (;;) {
        IOSleep(fastPoll ? 8 : 16);
        const uint64_t t = mach_absolute_time();
        if (t <= lastT) continue;
        const uint64_t dt = t - lastT;
        const uint64_t floorTicks = frameEnd > lastT ? (frameEnd < t ? frameEnd : t) - lastT : 0;
        lastT = t;

        uint64_t busy[kDomains] = {};
        bool idleCountersValid = true;
        for (unsigned c = 0; c < kCpus; ++c) {
            const uint64_t idle = opd2404_cpu_idle_mach ? opd2404_cpu_idle_mach(static_cast<int>(c)) : 0;
            if (idle < lastIdle[c]) idleCountersValid = false;
            const uint64_t di = idle - lastIdle[c];
            lastIdle[c] = idle;
            const uint64_t b = di >= dt ? 0 : (dt - di) * 1000 / dt;
            const unsigned d = kCpuDomain[c];
            if (b > busy[d]) busy[d] = b;
        }

        bool fullWindow = false, shortWindow = false, recentInput = false;
        bool idlePresent = false, invalidPresent = false;
#ifdef XNU_PAD_A750_GRAPHICS
        if (frameAbs) {
            if (tabletTail) {
                const uint64_t input = __atomic_load_n(&gLastInput, __ATOMIC_ACQUIRE);
                const uint64_t inputEnd = input ? input + frameAbs : 0;
                recentInput = t < inputEnd;
                if (recentInput && inputEnd > frameEnd) {
                    frameEnd = inputEnd;
                    fullWindow = true;
                }

                // A750 submits can come from uploads or offscreen clients. Use a panel latch and CPU demand
                // together before adding a display tail. CPU utilization controls the ramp even on GOP.
                const uint32_t now = __atomic_load_n(&opd2404_direct_latches, __ATOMIC_RELAXED);
                if (now != presents && !recentInput) {
                    const bool measured = dt <= stalePollAbs && idleCountersValid &&
                        processor_avail_count == kCpus && sched_is_cpu_init_completed();
                    const bool busyP = busy[1] >= 150 || busy[2] >= 150 || busy[3] >= 150;
                    if (measured && busyP) {
                        if (t + shortAbs > frameEnd) {
                            frameEnd = t + shortAbs;
                            shortWindow = true;
                        }
                    } else {
                        idlePresent = measured;
                        invalidPresent = !measured;
                    }
                }
                presents = now;
            } else {
                const uint32_t now = native_adreno_method_stats[5][0];
                if (now != submits) {
                    frameEnd = t + frameAbs;
                    fullWindow = true;
                }
                submits = now;
            }
        }
#else
        (void)idleCountersValid;
#endif
        const bool framing = t < frameEnd;
        if (framing) __atomic_fetch_add(&gFrameWindows, 1u, __ATOMIC_RELAXED);

        uint64_t ns = 0;
        absolutetime_to_nanoseconds(dt, &ns);
        winNs += ns;

        uint64_t maxPBusy = 0;
        const unsigned downHold = fastPoll ? 6u : 4u;
        IOLockLock(gLock);
        gFramePolicyStats.observedTicks += dt;
        gFramePolicyStats.floorTicks += floorTicks;
        if (fastPoll) gFramePolicyStats.fastTicks += dt;
        gFramePolicyStats.fullWindows += fullWindow;
        gFramePolicyStats.shortWindows += shortWindow;
        gFramePolicyStats.idlePresents += idlePresent;
        gFramePolicyStats.invalidPresents += invalidPresent;
        for (unsigned d = 0; d < kDomains; ++d) {
            gCurBusyPm[d] = static_cast<uint32_t>(busy[d]);
            Window &w = gDomain[d];
            if (!w.va || !(rd32(w.va, kRegEnable) & 1)) continue;
            Levels &l = gLevels[d];
            if (!ready[d]) {
                if (!w.usableRows) {
                    w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
                    w.dcvsCtrl = rd32(w.va, kRegDcvsCtrl);
                    buildLevels(w, l, kDomainCpus[d] > 1);
                }
                if (!l.count) continue;
                cur[d] = l.count - 1;
                setDomainLevel(d, cur[d]);
                ready[d] = true;
            }
            if (d > 0 && busy[d] > maxPBusy) maxPBusy = busy[d];

            unsigned want = l.count - 1;
            if (busy[d] < 650) {
                const uint64_t need = static_cast<uint64_t>(l.khz[cur[d]]) * busy[d] * 175 / 100000;
                want = 0;
                while (want + 1 < l.count && l.khz[want] < need) ++want;
            }
            if (busy[d] >= 500 && cur[d] < l.count) {
                const uint32_t stateKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
                gThrottleBusy[d] = gThrottleBusy[d] + 1;
                if (stateKHz && stateKHz * 5 < l.khz[cur[d]] * 4) {
                    gThrottleHits[d] = gThrottleHits[d] + 1;
                    const uint32_t stateMHz = stateKHz / 1000;
                    if (!gThrottleMinMHz[d] || stateMHz < gThrottleMinMHz[d]) gThrottleMinMHz[d] = stateMHz;
                }
            }
            if (framing) {
                const unsigned floorPct = (d > 0 && busy[d] >= 150) ? (gFramePct > 80u ? gFramePct : 80u) : gFramePct;
                while (want + 1 < l.count &&
                       static_cast<uint64_t>(l.khz[want]) * 100 < static_cast<uint64_t>(l.khz[l.count - 1]) * floorPct) {
                    ++want;
                }
            }
            if (d > 0) {
                quiet[d] = busy[d] < 100 ? quiet[d] + 1 : 0;
                if (quiet[d] < (fastPoll ? 24u : 12u)) {
                    while (want + 1 < l.count && l.khz[want] * 2 < l.khz[l.count - 1]) ++want;
                }
            }
            if (want > cur[d]) {
                cur[d] = want;
                down[d] = 0;
                setDomainLevel(d, want);
                ++changes[d];
            } else if (want < cur[d]) {
                if (++down[d] >= downHold) {
                    cur[d] = want;
                    down[d] = 0;
                    setDomainLevel(d, want);
                    ++changes[d];
                }
            } else {
                down[d] = 0;
            }
            khzNs[d] += static_cast<uint64_t>(l.khz[cur[d]]) / 1000 * ns;
            busyNs[d] += busy[d] * ns / 10;
        }
        fastPoll = (tabletTail ? recentInput : framing) || maxPBusy >= 350;

        // Recent input or a busy P domain still needs immediate L3 bandwidth.
        // In the tablet experiment, a low-load display latch need not hold L3 at peak.
        if (gL3.va && (rd32(gL3.va, kRegEnable) & 1)) {
            if (l3Ready && curL3 == gL3Levels.count - 1) gFramePolicyStats.l3PeakTicks += dt;
            if (!l3Ready) {
                if (!gL3.usableRows) buildLevels(gL3, gL3Levels, false);
                if (gL3Levels.count) {
                    curL3 = gL3Levels.count - 1;
                    setL3Level(curL3);
                    l3Ready = true;
                }
            }
            if (l3Ready && gL3Levels.count) {
                unsigned wantL3 = gL3Levels.count - 1;
                const bool l3Floor = l3DemandOnly ? recentInput : framing;
                if (!l3Floor && maxPBusy < 500) {
                    wantL3 = static_cast<unsigned>(maxPBusy * (gL3Levels.count - 1) / 500);
                }
                if (wantL3 > curL3) {
                    curL3 = wantL3;
                    downL3 = 0;
                    setL3Level(curL3);
                } else if (wantL3 < curL3) {
                    if (++downL3 >= 8) {
                        curL3 = wantL3;
                        downL3 = 0;
                        setL3Level(curL3);
                    }
                } else {
                    downL3 = 0;
                }
            }
        }
        IOLockUnlock(gLock);

        if (winNs >= 10000000000ull) {
            for (unsigned d = 0; d < kDomains; ++d) {
                gGovChanges[d] = changes[d];
                gGovMeanMHz[d] = static_cast<uint32_t>(khzNs[d] / winNs);
                gGovMeanBusy[d] = static_cast<uint32_t>(busyNs[d] / winNs);
                changes[d] = 0;
                khzNs[d] = 0;
                busyNs[d] = 0;
            }
            winNs = 0;
        }
    }
}
}  // namespace

extern "C" void opd2404_cpufreq_note_input(uint64_t when) {
    if (!__atomic_load_n(&gTabletTail, __ATOMIC_RELAXED)) return;
    uint64_t previous = __atomic_load_n(&gLastInput, __ATOMIC_RELAXED);
    while (previous < when && !__atomic_compare_exchange_n(&gLastInput, &previous, when, true,
                                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
}

extern "C" void opd2404_cpufreq_start(void) {
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;

    unsigned mode = 4, capMHz = 0, minMHz = 0, frameMs = 300, framePct = 60, tabletTail = 0, l3Demand = 0;
    PE_parse_boot_argn("opd2404-cpufreq", &mode, sizeof(mode));
    PE_parse_boot_argn("opd2404-cpufreq-cap", &capMHz, sizeof(capMHz));
    PE_parse_boot_argn("opd2404-cpufreq-min", &minMHz, sizeof(minMHz));
    PE_parse_boot_argn("opd2404-cpufreq-frame-ms", &frameMs, sizeof(frameMs));
    PE_parse_boot_argn("opd2404-cpufreq-frame-pct", &framePct, sizeof(framePct));
    PE_get_default("opd2404-cpu-tablet-tail", &tabletTail, sizeof(tabletTail));
    PE_get_default("opd2404-cpu-l3-demand", &l3Demand, sizeof(l3Demand));

    gMode = mode;
    gCapKHz = capMHz * 1000u;
    gFloorKHz = minMHz * 1000u;
    gFrameMs = frameMs;
    gFramePct = framePct > 100 ? 100 : framePct;
    __atomic_store_n(&gTabletTail, mode >= 4 && tabletTail == 1, __ATOMIC_RELAXED);
    __atomic_store_n(&gL3DemandOnly, mode >= 4 && tabletTail == 1 && l3Demand == 1, __ATOMIC_RELAXED);
    if (!gMode) return;

    gLock = IOLockAlloc();
    if (!gLock) return;
    gStage = 1;
    for (unsigned d = 0; d < kDomains; ++d) mapWindow(gDomain[d], kDomainBase[d]);
    mapWindow(gL3, kL3Base);

    IOLockLock(gLock);
    initEnabledWindows(gMode == 3);
    gStage = 2;
    IOLockUnlock(gLock);

    if (gMode >= 4 && opd2404_cpu_idle_mach) {
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start(governorThread, nullptr, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
            gStage = 3;
        }
    }
}

extern "C" unsigned opd2404_cpufreq_policy_report(char *out, size_t room) {
    if (!gLock) return 0;
    IOLockLock(gLock);
    const FramePolicyStats stats = gFramePolicyStats;
    IOLockUnlock(gLock);
    if (!stats.observedTicks) return 0;
    uint64_t observedNs, floorNs, fastNs;
    absolutetime_to_nanoseconds(stats.observedTicks, &observedNs);
    absolutetime_to_nanoseconds(stats.floorTicks, &floorNs);
    absolutetime_to_nanoseconds(stats.fastTicks, &fastNs);
    const int n = snprintf(out, room,
        "OPD2404 CPU frame policy: adaptive=%u full_ms=%u observed_ms=%llu floor_ms=%llu fast_ms=%llu "
        "full=%llu short=%llu idle_present=%llu invalid_present=%llu\n",
        unsigned(__atomic_load_n(&gTabletTail, __ATOMIC_RELAXED)), gFrameMs,
        static_cast<unsigned long long>(observedNs / 1000000), static_cast<unsigned long long>(floorNs / 1000000),
        static_cast<unsigned long long>(fastNs / 1000000), static_cast<unsigned long long>(stats.fullWindows),
        static_cast<unsigned long long>(stats.shortWindows), static_cast<unsigned long long>(stats.idlePresents),
        static_cast<unsigned long long>(stats.invalidPresents));
    if (n <= 0 || static_cast<size_t>(n) >= room) return 0;
    uint64_t l3PeakNs;
    absolutetime_to_nanoseconds(stats.l3PeakTicks, &l3PeakNs);
    const size_t remaining = room - static_cast<size_t>(n);
    const int extra = snprintf(out + n, remaining, "OPD2404 L3 policy: demand_only=%u peak_ms=%llu\n",
        unsigned(__atomic_load_n(&gL3DemandOnly, __ATOMIC_RELAXED)), static_cast<unsigned long long>(l3PeakNs / 1000000));
    if (extra > 0 && static_cast<size_t>(extra) < remaining)
        return static_cast<unsigned>(n) + static_cast<unsigned>(extra);
    out[n] = '\0';
    return static_cast<unsigned>(n);
}

extern "C" unsigned opd2404_cpufreq_report(char *out, size_t room) {
    if (!gLock || !room) return 0;
    IOLockLock(gLock);
    size_t used = 0;
    int n = snprintf(out, room, "OPD2404 cpufreq: mode=%u stage=%u frame_win=%u\n",
                     gMode, gStage, gFrameWindows);
    if (n > 0 && static_cast<size_t>(n) < room) used += static_cast<size_t>(n);
    for (unsigned d = 0; d < kDomains && used + 1 < room; ++d) {
        const Window &w = gDomain[d];
        if (!w.va) {
            n = snprintf(out + used, room - used, "  d%u: nomap\n", d);
        } else {
            const uint32_t en = rd32(w.va, kRegEnable) & 1;
            const uint32_t stateMHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz / 1000;
            const uint32_t perf = rd32(w.va, kRegPerfState);
            n = snprintf(out + used, room - used,
                         "  d%u(cpus=%u): en=%u state=%uMHz vote=%d@%uMHz pre=%uMHz lut=%u/%u(%u..%uMHz) perf=%u dcvs=%#x busy=%upm avg=%uMHz/%u%% chg=%u thr=%u/%u(min=%u)\n",
                         d, kDomainCpus[d], en, stateMHz, w.voted, w.votedKHz / 1000, w.preKHz / 1000,
                         w.usableRows, w.rawRows, w.minKHz / 1000, w.maxKHz / 1000, perf, w.dcvsCtrl,
                         gCurBusyPm[d], gGovMeanMHz[d], gGovMeanBusy[d], gGovChanges[d],
                         gThrottleHits[d], gThrottleBusy[d], gThrottleMinMHz[d]);
        }
        if (n > 0 && static_cast<size_t>(n) < room - used) used += static_cast<size_t>(n);
    }
    if (used + 1 < room) {
        if (!gL3.va) {
            n = snprintf(out + used, room - used, "  L3: nomap\n");
        } else {
            const uint32_t en = rd32(gL3.va, kRegEnable) & 1;
            n = snprintf(out + used, room - used, "  L3: en=%u vote=%d@%uMHz lut=%u/%u(%u..%uMHz)\n",
                         en, gL3.voted, gL3.votedKHz / 1000, gL3.usableRows, gL3.rawRows,
                         gL3.minKHz / 1000, gL3.maxKHz / 1000);
        }
        if (n > 0 && static_cast<size_t>(n) < room - used) used += static_cast<size_t>(n);
    }
    IOLockUnlock(gLock);
    if (used < room) used += opd2404_cpufreq_policy_report(out + used, room - used);
    return static_cast<unsigned>(used);
}
