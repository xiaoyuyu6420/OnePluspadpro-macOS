// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 / SM8650 read-only TSENS v2 thermal sensor driver (tsens0..tsens2 TM blocks).
// Starts asynchronously on a kernel worker thread so it never blocks display/Wi-Fi bring-up,
// and reads only the TM status registers (matching PadA750Dcvs.inc, never touching SROT).
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "PadThermal.h"

extern "C" {
volatile uint32_t opd2404_thermal_stage = 0;
}

namespace {
struct Window {
    OSSharedPtr<IOMemoryMap> map;
    volatile uint32_t *va = nullptr;
};

Window gTm[PAD_THERMAL_CONTROLLERS];
PadThermalSnapshot gSnapshot;
volatile uint32_t gStarted = 0;
volatile uint8_t gBusy = 0;
volatile uint32_t gBusyScans = 0;

bool mapReadOnly(Window &w, uint64_t pa)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, PAD_THERMAL_WINDOW);
    if (!mem) return false;
    w.map = OSSharedPtr<IOMemoryMap>(mem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly), OSNoRetain);
    mem->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

inline uint32_t rd(const Window &w, uint32_t offset)
{
    return w.va[offset / 4u];
}

void formatTemp(char *out, size_t room, size_t &used, int32_t mc)
{
    if (used + 1 >= room) return;
    int n = 0;
    if (mc == PAD_THERMAL_NONE) {
        n = snprintf(out + used, room - used, "-");
    } else {
        const int32_t tenths = mc / 100;
        const int32_t mag = tenths < 0 ? -tenths : tenths;
        n = snprintf(out + used, room - used, "%s%d.%d", tenths < 0 ? "-" : "", mag / 10, mag % 10);
    }
    if (n > 0) {
        used += (static_cast<size_t>(n) < room - used) ? static_cast<size_t>(n) : (room - used - 1);
    }
}

void thermalWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "opd2404-thermal");
    IOSleep(1500);

    for (unsigned c = 0; c < PAD_THERMAL_CONTROLLERS; ++c) {
        if (!mapReadOnly(gTm[c], pad_thermal_tm_base[c])) {
            __atomic_store_n(&opd2404_thermal_stage, 0x10u + c, __ATOMIC_RELEASE);
            thread_terminate(current_thread());
            return;
        }
    }

    for (auto &peak : gSnapshot.peak) peak = PAD_THERMAL_NONE;
    __atomic_store_n(&opd2404_thermal_stage, 1u, __ATOMIC_RELEASE);
    opd2404_thermal_sample(nullptr);
    opd2404_thermal_level_start();
    thread_terminate(current_thread());
}
} // namespace

extern "C" PadThermalSampleResult opd2404_thermal_sample(PadThermalSnapshot *snapshot)
{
    // Only these stages certify that all windows were mapped before publication.
    const uint32_t stage = __atomic_load_n(&opd2404_thermal_stage, __ATOMIC_ACQUIRE);
    if (stage != 1u && stage != 2u) return PadThermalUnavailable;
    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&gBusyScans, 1u, __ATOMIC_RELAXED);
        return PadThermalBusy;
    }

    // The guard covers both the reads and the snapshot copied to the caller.
    gSnapshot.incompleteGroups = 0;
    for (auto &temperature : gSnapshot.now) temperature = PAD_THERMAL_NONE;
    for (unsigned c = 0; c < PAD_THERMAL_CONTROLLERS; ++c) {
        uint32_t validBits = 0, upper = 0, critical = 0;
        const unsigned count = pad_thermal_sensor_count[c];
        for (unsigned s = 0; s < count; ++s) {
            const uint32_t offset = PAD_THERMAL_TM_STATUS + 4u * s;
            uint32_t status = rd(gTm[c], offset);
            for (unsigned attempt = 1; attempt < PAD_THERMAL_READ_TRIES &&
                 (status == UINT32_MAX || !(status & PAD_THERMAL_STATUS_VALID)); ++attempt) {
                status = rd(gTm[c], offset);
            }

            const unsigned group = pad_thermal_group_of[c][s];
            const int32_t mc = pad_thermal_status_mc(status);
            if (status == UINT32_MAX || !(status & PAD_THERMAL_STATUS_VALID) || mc < -40000 || mc > 150000) {
                // Repeated invalid values can be stale, including an all-zero window.
                ++gSnapshot.invalidSensors;
                gSnapshot.incompleteGroups |= 1u << group;
                continue;
            }
            validBits |= 1u << s;
            if (mc > gSnapshot.now[group]) gSnapshot.now[group] = mc;
            const uint32_t flags = (status >> PAD_THERMAL_STATUS_FLAGS_SHIFT) & PAD_THERMAL_STATUS_FLAGS_MASK;
            if (flags & 4u) upper |= 1u << s;
            if (flags & 0x18u) critical |= 1u << s;
        }
        gSnapshot.valid[c] = validBits;
        gSnapshot.over[c] = upper | (critical << 16);
    }

    for (unsigned g = 0; g < PAD_THERMAL_GROUPS; ++g) {
        if (gSnapshot.now[g] > gSnapshot.peak[g]) gSnapshot.peak[g] = gSnapshot.now[g];
    }
    ++gSnapshot.samples;
    if (snapshot) *snapshot = gSnapshot;
    __atomic_store_n(&opd2404_thermal_stage, 2u, __ATOMIC_RELEASE);
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    return PadThermalSampled;
}

extern "C" void opd2404_thermal_start(void)
{
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    unsigned disabled = 0;
    if (PE_parse_boot_argn("opd2404-thermal-off", &disabled, sizeof(disabled)) && disabled == 1u)
        return;

    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(thermalWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
}

extern "C" unsigned opd2404_thermal_report(char *out, size_t room)
{
    if (!out || room < 2) return 0;
    PadThermalSnapshot snapshot;
    const auto result = opd2404_thermal_sample(&snapshot);
    const uint32_t stage = __atomic_load_n(&opd2404_thermal_stage, __ATOMIC_ACQUIRE);
    if (!stage) return 0;
    const auto busy = __atomic_load_n(&gBusyScans, __ATOMIC_RELAXED);
    if (result != PadThermalSampled) {
        const int n = snprintf(out, room, "OPD2404 thermal: stage=%u sample=%s busy=%u\n",
                               stage, result == PadThermalBusy ? "busy" : "unavailable", busy);
        if (n <= 0 || static_cast<size_t>(n) >= room) return 0;
        return static_cast<unsigned>(n) + opd2404_thermal_level_report(out + n, room - n);
    }

    size_t used = 0;
    int n = snprintf(out, room, "OPD2404 thermal: stage=%u n=%u", stage, snapshot.samples);
    if (n > 0) used = (static_cast<size_t>(n) < room) ? static_cast<size_t>(n) : (room - 1);

    for (unsigned g = 0; g < PAD_THERMAL_GROUPS && used + 2 < room; ++g) {
        n = snprintf(out + used, room - used, " %s=", pad_thermal_group_name[g]);
        if (n > 0) used += (static_cast<size_t>(n) < room - used) ? static_cast<size_t>(n) : (room - used - 1);
        formatTemp(out, room, used, snapshot.now[g]);
        if (used + 2 < room) out[used++] = '/';
        formatTemp(out, room, used, snapshot.peak[g]);
    }
    if (used + 2 < room) {
        n = snprintf(out + used, room - used,
                     " valid=%x,%x,%x over=%x,%x,%x invalid_sensors=%llu incomplete=%x busy=%u\n",
                     snapshot.valid[0], snapshot.valid[1], snapshot.valid[2],
                     snapshot.over[0], snapshot.over[1], snapshot.over[2],
                     static_cast<unsigned long long>(snapshot.invalidSensors), snapshot.incompleteGroups, busy);
        if (n > 0) used += (static_cast<size_t>(n) < room - used) ? static_cast<size_t>(n) : (room - used - 1);
    }
    if (used + 2 < room) {
        used += opd2404_thermal_level_report(out + used, room - used);
    }
    return static_cast<unsigned>(used);
}
