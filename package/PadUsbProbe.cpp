// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 board entry for the SM8650 DWC3 dual-role USB controller driver.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" bool qcom_dwc3_bring_up(void);
extern "C" void qcom_dwc3_publish(void);
extern "C" void qcom_dwc3_host_load(int);
extern "C" void pad_usb_static_init(void) __asm__("__GLOBAL__sub_I_PadUsbDwc3.cpp");
extern "C" volatile uint32_t native_usb_stats[54];

namespace {
uint32_t gUsbStarted = 0;

void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "caihong-usb-init");
    // Wait briefly so PMIC GLINK (UCSI/altmode), GPU, and Wi-Fi boot RPMh votes settle first.
    IOSleep(3500);
    if (qcom_dwc3_bring_up()) {
        const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
        native_usb_stats[21] = static_cast<uint32_t>(loaded);
        if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
            native_usb_stats[0] = static_cast<uint32_t>(-9);
            thread_terminate(current_thread());
            return;
        }
        qcom_dwc3_host_load(static_cast<int>(OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI")));
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) {
            native_usb_stats[0] = static_cast<uint32_t>(-10);
        } else {
            pad_usb_static_init();
            if (OSMetaClass::postModLoad(handle)) {
                native_usb_stats[0] = static_cast<uint32_t>(-11);
            } else {
                qcom_dwc3_publish();
            }
        }
    }
    thread_terminate(current_thread());
}
} // namespace

extern "C" void opd2404_usb_start(void) {
    unsigned enabled = 1;
    if (PE_parse_boot_argn("opd2404-usb", &enabled, sizeof(enabled)) && !enabled) return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gUsbStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
