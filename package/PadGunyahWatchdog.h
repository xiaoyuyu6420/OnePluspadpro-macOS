// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <pexpert/pexpert.h>

namespace PadGunyahWatchdog {

constexpr unsigned kRefreshIntervalSeconds = 8;

inline bool desktopKeepaliveRequested()
{
    uint32_t enabled = 0;
    return PE_get_default("opd2404-stay-in-macos", &enabled, sizeof(enabled)) && enabled == 1;
}

inline unsigned diagnosticWindowSeconds()
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("opd2404-desktop-window", &enabled, sizeof(enabled)) || enabled != 1)
        return 0;
    unsigned seconds = 90;
    if ((PE_parse_boot_argn("opd2404-desktop-window-seconds", &seconds, sizeof(seconds)) ||
         PE_get_default("opd2404-desktop-window-seconds", &seconds, sizeof(seconds))) &&
        seconds >= 2 && seconds <= 360)
        return seconds;
    return 90;
}

// The OPD2404 vendor watchdog uses the same SMCs during the firmware handoff.
inline int32_t call(uint64_t function, uint64_t argument = 0, uint64_t second = 0,
                    uint64_t *state = nullptr)
{
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = argument;
    register uint64_t x2 __asm__("x2") = second;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
        "x14", "x15", "x16", "x17", "memory");
    if (state)
        *state = x1;
    return static_cast<int32_t>(x0);
}

inline bool enabled()
{
    uint64_t state = 0;
    return call(0x86000006, 0, 0, &state) == 0 && (state & ((1ULL << 31) | 1)) == 1;
}

inline bool refresh()
{
    return enabled() && call(0x86000007) == 0;
}

inline uint64_t counter()
{
    uint64_t ticks;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(ticks));
    return ticks;
}

inline uint64_t frequency()
{
    uint64_t ticksPerSecond;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(ticksPerSecond));
    return ticksPerSecond;
}

}
