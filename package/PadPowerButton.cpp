// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read the OPD2404 hardware buttons (Power, Volume Up, Volume Down) from the
// bus-0 observer channel of the SPMI PMIC arbiter.
// Stock FDT mapping (out/root-diagnosis/stock-fdt.bin):
//   - Power key:   PMK8550 PON (SID 0, PPID 0x013, RT_STS bit 7, active high, linux,code 0x74)
//   - Volume Up:   PMK8550 PON RESIN (SID 0, PPID 0x013, RT_STS bit 6, active high, linux,code 0x73)
//   - Volume Down: PM8550 GPIO 6 (SID 1, PPID 0x18d, RT_STS bit 0, active low, linux,code 0x72)
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>
#include "BootResetCore.h"

extern "C" IOReturn opd2404_wake_key_send(bool) __attribute__((weak_import));
extern "C" IOReturn opd2404_volume_keys_send(bool, bool) __attribute__((weak_import));

namespace {
constexpr unsigned kPonPpid = 0x013u;
constexpr unsigned kVolDownPpid = 0x18du;

unsigned stage, samples, presses, wakes, errors;
unsigned hidDowns, hidUps;
unsigned volUpPresses, volDownPresses, volHidSends, volErrors;
int ponApid = -1, volDownApid = -1;
unsigned liveMask = 0;

OSSharedPtr<IOMemoryMap> mapRegion(uint64_t address, size_t bytes, bool observer = false)
{
    OSSharedPtr<IOMemoryDescriptor> descriptor(IOMemoryDescriptor::withPhysicalAddress(
        address, bytes, observer ? kIODirectionInOut : kIODirectionIn), OSNoRetain);
    return OSSharedPtr<IOMemoryMap>(descriptor ? descriptor->map(kIOMapInhibitCache |
        (observer ? 0 : kIOMapReadOnly)) : nullptr, OSNoRetain);
}

volatile uint32_t *registers(const OSSharedPtr<IOMemoryMap> &mapping)
{
    return reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress());
}

int findApid(const br_arbiter &arb, unsigned count, unsigned ppid)
{
    int fallback = -1;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned map = arb.core[BR_APID_MAP / 4 + i];
        if (!map || ((map >> 8) & 0xfffu) != ppid) continue;
        if (fallback < 0) fallback = static_cast<int>(i);
        const bool irqOwner = (map & (1u << 24)) != 0;
        const unsigned owner = arb.cnfg[BR_CNFG_OWNER / 4 + i] & 7u;
        if (irqOwner && owner == arb.ee) return static_cast<int>(i);
    }
    return fallback;
}

void monitor(IOService *display)
{
    auto core = mapRegion(0x0c400000, 0x3000);
    auto config = mapRegion(0x0c42d000, 0x4000);
    if (!core || !config) { __atomic_store_n(&stage, 2, __ATOMIC_RELEASE); return; }
    const br_arbiter arbiter{registers(core), registers(config), 0};
    const unsigned version = arbiter.core[0];
    const unsigned count = arbiter.core[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
    if (version < BR_VERSION_V7_MIN || version >= BR_VERSION_V8_MIN || !count || count > 1024) {
        __atomic_store_n(&stage, 3, __ATOMIC_RELEASE); return;
    }
    const int pon = findApid(arbiter, count, kPonPpid);
    const int vd = findApid(arbiter, count, kVolDownPpid);
    __atomic_store_n(&ponApid, pon, __ATOMIC_RELEASE);
    __atomic_store_n(&volDownApid, vd, __ATOMIC_RELEASE);
    if (pon < 0) {
        __atomic_store_n(&stage, 4, __ATOMIC_RELEASE); return;
    }
    const unsigned maxApid = (vd > pon) ? static_cast<unsigned>(vd) : static_cast<unsigned>(pon);
    const size_t obsBytes = ((static_cast<size_t>(maxApid + 1u) * BR_OBS_APID_STRIDE) + 0xfffu) & ~static_cast<size_t>(0xfffu);
    auto observer = mapRegion(0x0c440000, obsBytes, true);
    if (!observer) { __atomic_store_n(&stage, 5, __ATOMIC_RELEASE); return; }
    __atomic_store_n(&stage, 6, __ATOMIC_RELEASE);

    // Debounce state: require two consecutive matching samples and an initial confirmed release.
    int prevPwr = -1, prevUp = -1, prevDown = -1;
    bool pwrArmed = false, hidPwrDown = false;
    bool upArmed = false, downArmed = false;
    bool sentUp = false, sentDown = false;
    unsigned keepAwake = 0;
    PE_parse_boot_argn("opd2404-keepawake", &keepAwake, sizeof(keepAwake));
    unsigned keepTicks = 0;

    while (true) {
        if (keepAwake == 1u && (++keepTicks >= 1200u)) {
            keepTicks = 0;
            if (auto *root = IOService::getPMRootDomain()) {
                root->requestUserActive(display, "Opd2404KeepAwake");
            }
        }
        uint8_t ponStatus = 0;
        if (br_read8(registers(observer), &arbiter, static_cast<unsigned>(pon), 0x10, &ponStatus)) {
            __atomic_add_fetch(&errors, 1, __ATOMIC_RELAXED);
            prevPwr = prevUp = -1;
            pwrArmed = upArmed = false;
            IOSleep(250);
            continue;
        }
        __atomic_add_fetch(&samples, 1, __ATOMIC_RELAXED);
        const int pwrDown = (ponStatus >> 7) & 1;
        const int upDown = (ponStatus >> 6) & 1;

        int downDown = 0;
        bool vdOk = false;
        if (vd >= 0) {
            uint8_t gpioStatus = 0xff;
            if (!br_read8(registers(observer), &arbiter, static_cast<unsigned>(vd), 0x10, &gpioStatus)) {
                downDown = (gpioStatus & 1u) == 0 ? 1 : 0; // active low with pull-up
                vdOk = true;
            } else {
                __atomic_add_fetch(&volErrors, 1, __ATOMIC_RELAXED);
                prevDown = -1;
                downArmed = false;
            }
        }

        __atomic_store_n(&liveMask,
            (pwrDown ? 1u : 0u) | (upDown ? 2u : 0u) | ((vdOk && downDown) ? 4u : 0u),
            __ATOMIC_RELAXED);

        // Power key handling (wake + HID System Wake)
        if (prevPwr == pwrDown) {
            if (!pwrDown) {
                pwrArmed = true;
                if (hidPwrDown && opd2404_wake_key_send && opd2404_wake_key_send(false) == kIOReturnSuccess) {
                    hidPwrDown = false;
                    __atomic_add_fetch(&hidUps, 1u, __ATOMIC_RELAXED);
                }
            } else if (pwrArmed) {
                pwrArmed = false;
                __atomic_add_fetch(&presses, 1, __ATOMIC_RELAXED);
                if (!hidPwrDown && opd2404_wake_key_send && opd2404_wake_key_send(true) == kIOReturnSuccess) {
                    hidPwrDown = true;
                    __atomic_add_fetch(&hidDowns, 1u, __ATOMIC_RELAXED);
                }
                if (auto *root = IOService::getPMRootDomain()) {
                    root->requestUserActive(display, "PowerButton");
                    __atomic_add_fetch(&wakes, 1, __ATOMIC_RELAXED);
                }
            }
        }
        prevPwr = pwrDown;

        // Volume Up & Volume Down handling (Consumer Control HID)
        bool nextUp = sentUp;
        if (prevUp == upDown) {
            if (!upDown) {
                upArmed = true;
                nextUp = false;
            } else if (upArmed && !sentUp) {
                nextUp = true;
                __atomic_add_fetch(&volUpPresses, 1u, __ATOMIC_RELAXED);
            }
        }
        prevUp = upDown;

        bool nextDown = sentDown;
        if (vdOk && prevDown == downDown) {
            if (!downDown) {
                downArmed = true;
                nextDown = false;
            } else if (downArmed && !sentDown) {
                nextDown = true;
                __atomic_add_fetch(&volDownPresses, 1u, __ATOMIC_RELAXED);
            }
        }
        if (vdOk) prevDown = downDown;

        if ((nextUp != sentUp || nextDown != sentDown) && opd2404_volume_keys_send) {
            if (opd2404_volume_keys_send(nextUp, nextDown) == kIOReturnSuccess) {
                sentUp = nextUp;
                sentDown = nextDown;
                __atomic_add_fetch(&volHidSends, 1u, __ATOMIC_RELAXED);
            }
        }

        IOSleep(25);
    }
}

void worker(void *context, wait_result_t)
{
    thread_set_thread_name(current_thread(), "caihong-buttons");
    auto *display = static_cast<IOService *>(context);
    monitor(display);
    display->release();
    thread_terminate(current_thread());
}
} // namespace

extern "C" void opd2404_power_button_start(IOService *display)
{
    unsigned enabled = 0, initial = 0;
    if (!PE_get_default("opd2404-power-button-wake", &enabled, sizeof(enabled)) || enabled != 1 ||
        !__atomic_compare_exchange_n(&stage, &initial, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    thread_t thread = THREAD_NULL;
    display->retain();
    if (kernel_thread_start(worker, display, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    else {
        display->release();
        __atomic_store_n(&stage, 7, __ATOMIC_RELEASE);
    }
}

extern "C" int opd2404_volume_key_pulse(int which)
{
    if (!opd2404_volume_keys_send) return -19;
    const bool up = (which == 1);
    const bool down = (which == 2);
    if (!up && !down) return -22;
    if (opd2404_volume_keys_send(up, down) != kIOReturnSuccess) return -5;
    __atomic_add_fetch(&volHidSends, 1u, __ATOMIC_RELAXED);
    IOSleep(60);
    if (opd2404_volume_keys_send(false, false) != kIOReturnSuccess) return -5;
    __atomic_add_fetch(&volHidSends, 1u, __ATOMIC_RELAXED);
    return 0;
}

extern "C" unsigned opd2404_power_button_report(char *out, size_t size)
{
    const unsigned current = __atomic_load_n(&stage, __ATOMIC_ACQUIRE);
    if (!current || !size) return 0;
    const int n = snprintf(out, size,
        "OPD2404 buttons: stage=%u pon_apid=0x%x vd_apid=0x%x mask=0x%x samples=%u errors=%u "
        "pwr=%u wakes=%u hid=%u/%u vol_up=%u vol_down=%u vol_hid=%u vol_err=%u\n",
        current,
        static_cast<unsigned>(__atomic_load_n(&ponApid, __ATOMIC_ACQUIRE)),
        static_cast<unsigned>(__atomic_load_n(&volDownApid, __ATOMIC_ACQUIRE)),
        __atomic_load_n(&liveMask, __ATOMIC_RELAXED),
        __atomic_load_n(&samples, __ATOMIC_RELAXED),
        __atomic_load_n(&errors, __ATOMIC_RELAXED),
        __atomic_load_n(&presses, __ATOMIC_RELAXED),
        __atomic_load_n(&wakes, __ATOMIC_RELAXED),
        __atomic_load_n(&hidDowns, __ATOMIC_RELAXED),
        __atomic_load_n(&hidUps, __ATOMIC_RELAXED),
        __atomic_load_n(&volUpPresses, __ATOMIC_RELAXED),
        __atomic_load_n(&volDownPresses, __ATOMIC_RELAXED),
        __atomic_load_n(&volHidSends, __ATOMIC_RELAXED),
        __atomic_load_n(&volErrors, __ATOMIC_RELAXED));
    return n > 0 && static_cast<size_t>(n) < size ? static_cast<unsigned>(n) : 0;
}
