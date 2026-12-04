// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stock caihong keeps wall-time correction outside the PMK8550 RTC. Use the
// calibration of this device's running counter without changing PMIC storage.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <mach/mach_time.h>
#include <machine/machine_routines.h>
#include <sys/errno.h>
#include "BoardClock.h"

extern "C" void armdt_platform_clock_register(int (*)(uint64_t *), void (*)(uint64_t));
extern "C" int get_preemption_level(void);
namespace {
br_arbiter arbiter{};
volatile uint32_t *observer;
int rtc = -1;
uint8_t busy;
uint32_t reference = PAD_RTC_REFERENCE, offset = PAD_RTC_OFFSET;
uint32_t firstCounter, firstTime, reads, lastError;

volatile uint32_t *mapWindow(uint64_t base, uint32_t bytes)
{
    auto *memory = IODeviceMemory::withRange(base, bytes);
    auto *mapping = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(memory);
    return mapping ? reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress()) : nullptr;
}

int readCounter(uint32_t *value)
{
    if (rtc < 0) {
        if (!arbiter.core) arbiter.core = mapWindow(0xc400000, 0x3000);
        if (!arbiter.cnfg) arbiter.cnfg = mapWindow(0xc42d000, 0x4000);
        if (!arbiter.core || !arbiter.cnfg) return BC_NOT_TRIED;
        const uint32_t version = arbiter.core[0];
        const uint32_t count = arbiter.core[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
        if (version < BR_VERSION_V7_MIN || version >= BR_VERSION_V8_MIN || !count || count > 1024)
            return BC_NOT_TRIED;
        if (!observer) observer = mapWindow(0xc440000, (count * BR_OBS_APID_STRIDE + 0xfff) & ~0xfffu);
        if (!observer) return BC_NOT_TRIED;
        int owner = -1;
        rtc = bc_find(&arbiter, count, BC_RTC_PPID, &owner);
        if (rtc < 0) return BC_NOT_TRIED;
    }
    return bc_counter(observer, &arbiter, rtc, value);
}

bool acquireRtcForSample()
{
    for (unsigned attempt = 0; ; ++attempt) {
        if (!__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) return true;
        if (attempt == 5 || !ml_get_interrupts_enabled() || ml_at_interrupt_context() ||
            get_preemption_level() != 0) return false;
        IOSleep(1);
    }
}

int readTime(uint64_t *seconds)
{
    if (!seconds || __atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) return BC_NOT_TRIED;
    uint32_t raw = 0;
    int rc = readCounter(&raw);
    if (!rc) rc = raw < reference ? BC_RANGE : bc_time(raw, offset, seconds);
    if (!__atomic_fetch_add(&reads, 1, __ATOMIC_RELAXED)) {
        __atomic_store_n(&firstCounter, raw, __ATOMIC_RELAXED);
        __atomic_store_n(&firstTime, rc ? 0 : uint32_t(*seconds), __ATOMIC_RELAXED);
    }
    __atomic_store_n(&lastError, rc, __ATOMIC_RELAXED);
    __atomic_clear(&busy, __ATOMIC_RELEASE);
    return rc;
}

void setTime(uint64_t seconds)
{
    if (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) return;
    uint32_t raw = 0, corrected = 0;
    if (seconds >= uint64_t(PAD_RTC_REFERENCE) + PAD_RTC_OFFSET && !readCounter(&raw) &&
        !bc_offset(seconds, raw, &corrected)) {
        reference = raw;
        offset = corrected;
    }
    __atomic_clear(&busy, __ATOMIC_RELEASE);
}

struct Registration {
    Registration() { armdt_platform_clock_register(readTime, setTime); }
} registration;
}

extern "C" int opd2404_read_monotonic_rtc(uint64_t sample[2])
{
    if (!acquireRtcForSample()) return EBUSY;
    uint32_t raw = 0;
    const int rc = readCounter(&raw);
    const uint64_t sampledAt = mach_absolute_time();
    __atomic_clear(&busy, __ATOMIC_RELEASE);
    if (rc) return EIO;
    if (raw < PAD_RTC_REFERENCE) return ERANGE;
    // The PMIC register advances in whole seconds. The UTC correction
    // belongs exclusively to the calendar clock.
    sample[0] = uint64_t(raw) * 1000000;
    sample[1] = sampledAt;
    return 0;
}

extern "C" unsigned opd2404_board_clock_report(char *out, size_t room)
{
    int n = snprintf(out, room, "OPD2404 rtc: reads=%u error=%u first_counter=%u first_utc=%u\n",
        __atomic_load_n(&reads, __ATOMIC_RELAXED), __atomic_load_n(&lastError, __ATOMIC_RELAXED),
        __atomic_load_n(&firstCounter, __ATOMIC_RELAXED), __atomic_load_n(&firstTime, __ATOMIC_RELAXED));
    return n > 0 && size_t(n) < room ? unsigned(n) : 0;
}
