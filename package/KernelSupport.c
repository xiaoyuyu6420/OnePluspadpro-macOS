// SPDX-License-Identifier: BSD-2-Clause-Patent
// Optional board interfaces required by the selected macOS source profile.
#include <mach/boolean.h>
#include <mach/exception_types.h>
#include <mach/arm/exception.h>
#include <mach/vm_param.h>
#include <kern/backtrace.h>
#include <kern/startup.h>
#include <arm/thread.h>
#include <sys/proc.h>
#include <sys/signal.h>
#include <sys/types.h>
#include <sys/systm.h>
#include <pexpert/pexpert.h>
#if defined(XNU_PAD_DIRECT_UFS) && XNU_PAD_DIRECT_UFS
#include <IOKit/IOPlatformExpert.h>
#include <sys/proc_internal.h>
#include <sys/proc_private.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#endif

// The stock OPD2404 FDT selects the SMC conduit. SYSTEM_RESET only returns
// when firmware refuses the request.
static uint64_t
pad_psci_system_off(void)
{
    register uint64_t x0 __asm__("x0") = 0x84000008;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("dsb sy\n\tsmc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3)
        :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
        "x14", "x15", "x16", "x17", "cc", "memory");
    return x0;
}

static uint64_t
pad_psci_system_reset(void)
{
    register uint64_t x0 __asm__("x0") = 0x84000009;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("dsb sy\n\tsmc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3)
        :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
        "x14", "x15", "x16", "x17", "cc", "memory");
    return x0;
}

#if defined(XNU_PAD_DIRECT_UFS) && XNU_PAD_DIRECT_UFS
extern int opd2404_read_monotonic_rtc(uint64_t [2]) __attribute__((weak_import));
#ifdef XNU_PAD_IRIS33
extern unsigned opd2404_iris33_report(char *, size_t);
#endif
extern size_t opd2404_camera_report(char *, size_t) __attribute__((weak_import));
extern int opd2404_camera_capture_test(int) __attribute__((weak_import));
extern const void *opd2404_camera_snapshot_buf(size_t *) __attribute__((weak_import));
extern unsigned opd2404_usb_report(char *, size_t) __attribute__((weak_import));
extern unsigned opd2404_pmic_report(char *, size_t) __attribute__((weak_import));
extern int opd2404_usb_get_role(void) __attribute__((weak_import));
extern int opd2404_usb_set_role(int) __attribute__((weak_import));
extern unsigned opd2404_audio_report(char *, size_t) __attribute__((weak_import));
extern unsigned opd2404_audio_driver_report(char *, size_t) __attribute__((weak_import));
extern unsigned opd2404_cpufreq_report(char *, size_t) __attribute__((weak_import));
extern unsigned opd2404_thermal_report(char *, size_t) __attribute__((weak_import));
extern unsigned opd2404_power_button_report(char *, size_t) __attribute__((weak_import));
extern int opd2404_volume_key_pulse(int) __attribute__((weak_import));
extern unsigned opd2404_backlight_report(char *, size_t) __attribute__((weak_import));
extern int opd2404_backlight_get_level(int32_t *) __attribute__((weak_import));
extern int opd2404_backlight_set_level(uint32_t) __attribute__((weak_import));
extern unsigned opd2404_touch_report(char *, size_t, bool) __attribute__((weak_import));
extern unsigned opd2404_pogo_report(char *, size_t) __attribute__((weak_import));
extern unsigned opd2404_display_power_report(char *, size_t) __attribute__((weak_import));
extern int opd2404_cover_wireless_cmd(const uint8_t *, size_t) __attribute__((weak_import));
extern int opd2404_pogo_pad_inject(const uint8_t *, size_t) __attribute__((weak_import));
extern int opd2404_pogo_get_power(int32_t *) __attribute__((weak_import));
extern int opd2404_pogo_set_power(int32_t) __attribute__((weak_import));
#ifdef XNU_PAD_BLUETOOTH
extern unsigned opd2404_bluetooth_report(char *, size_t);
#endif

#include "PadCoverProtocol.h"

static int
pad_cover_wireless SYSCTL_HANDLER_ARGS
{
    if (!opd2404_cover_wireless_cmd) {
        return ENODEV;
    }
    if (proc_suser(current_proc()) != 0) {
        return EPERM;
    }
    if (!req->newptr || req->newlen == 0 || req->newlen > kPadCoverCommandBytes) {
        return EINVAL;
    }
    uint8_t buf[kPadCoverCommandBytes];
    int error = SYSCTL_IN(req, buf, req->newlen);
    if (error) {
        return error;
    }
    return opd2404_cover_wireless_cmd(buf, req->newlen);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_cover_wireless, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED,
    NULL, 0, pad_cover_wireless, "S", "OPD2404 dual-mode wireless cover HID bridge (root only)");

static int
pad_pogo_pad_inject SYSCTL_HANDLER_ARGS
{
    if (!opd2404_pogo_pad_inject) {
        return ENODEV;
    }
    if (proc_suser(current_proc()) != 0) {
        return EPERM;
    }
    if (!req->newptr || req->newlen == 0 || req->newlen > 30) {
        return EINVAL;
    }
    uint8_t buf[30];
    int error = SYSCTL_IN(req, buf, req->newlen);
    if (error) {
        return error;
    }
    return opd2404_pogo_pad_inject(buf, req->newlen);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_pogo_pad_inject, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED,
    NULL, 0, pad_pogo_pad_inject, "S", "OPD2404 pogo trackpad raw packet inject (root only)");

static int
pad_pogo_power SYSCTL_HANDLER_ARGS
{
    if (!opd2404_pogo_get_power || !opd2404_pogo_set_power) {
        return ENODEV;
    }
    int32_t value = 1;
    int error = opd2404_pogo_get_power(&value);
    if (error) {
        return error;
    }
    error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) {
        return error;
    }
    if (proc_suser(current_proc()) != 0) {
        return EPERM;
    }
    return opd2404_pogo_set_power(value ? 1 : 0);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_pogo_power, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pad_pogo_power, "I", "OPD2404 pogo keyboard VCC power enable (1=wired auto, 0=detached/BLE)");

static int
pad_bluetooth_status SYSCTL_HANDLER_ARGS
{
    char text[1024];
#ifdef XNU_PAD_BLUETOOTH
    if (!opd2404_bluetooth_report(text, sizeof(text))) {
        strlcpy(text, "pending\n", sizeof(text));
    }
#else
    strlcpy(text, "disabled\n", sizeof(text));
#endif
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_bluetooth_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_bluetooth_status, "A", "OPD2404 WCN7850 Bluetooth HCI and VSC shim status");

static int
pad_input_status SYSCTL_HANDLER_ARGS
{
    char text[1536];
    size_t used = 0;
    text[0] = '\0';
    if (opd2404_touch_report && used + 1 < sizeof(text)) {
        used += opd2404_touch_report(text + used, sizeof(text) - used, false);
    }
    if (opd2404_pogo_report && used + 1 < sizeof(text)) {
        used += opd2404_pogo_report(text + used, sizeof(text) - used);
    }
    if (opd2404_display_power_report && used + 1 < sizeof(text)) {
        used += opd2404_display_power_report(text + used, sizeof(text) - used);
    }
    if (!used) {
        strlcpy(text, "pending\n", sizeof(text));
    }
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_input_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_input_status, "A", "OPD2404 touch, pogo cover, and display power status");

static int
pad_audio_status SYSCTL_HANDLER_ARGS
{
    char text[1024];
    size_t used = 0;
    text[0] = '\0';
    if (opd2404_audio_report && used + 1 < sizeof(text)) {
        used += opd2404_audio_report(text + used, sizeof(text) - used);
    }
    if (opd2404_audio_driver_report && used + 1 < sizeof(text)) {
        used += opd2404_audio_driver_report(text + used, sizeof(text) - used);
    }
    if (!used) {
        strlcpy(text, "pending\n", sizeof(text));
    }
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_audio_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_audio_status, "A", "OPD2404 LPASS audio framework readiness");

static int
pad_camera_status SYSCTL_HANDLER_ARGS
{
    char text[1024];
    if (!opd2404_camera_report || !opd2404_camera_report(text, sizeof(text))) {
        strlcpy(text, "pending\n", sizeof(text));
    }
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_camera_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_camera_status, "A", "OPD2404 SM8650 camera subsystem status");

static int
pad_camera_test SYSCTL_HANDLER_ARGS
{
    if (!opd2404_camera_capture_test) {
        return ENODEV;
    }
    int sel = 0;
    int error = sysctl_handle_int(oidp, &sel, 0, req);
    if (error || !req->newptr) {
        return error;
    }
    if (proc_suser(current_proc()) != 0) {
        return EPERM;
    }
    return opd2404_camera_capture_test(sel);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_camera_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pad_camera_test, "I", "OPD2404 trigger live camera capture (1=front, 2=rear, 10=rear stream, 11=front stream)");

static int
pad_camera_frame SYSCTL_HANDLER_ARGS
{
    if (!opd2404_camera_snapshot_buf) {
        return ENODEV;
    }
    size_t len = 0;
    const void *buf = opd2404_camera_snapshot_buf(&len);
    if (!buf || !len) {
        return ENOENT;
    }
    return SYSCTL_OUT(req, buf, len);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_camera_frame, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_camera_frame, "S", "OPD2404 last captured 1280x720 YUY2 camera frame");

static int
pad_usb_status SYSCTL_HANDLER_ARGS
{
    char text[1536];
    if (!opd2404_usb_report || !opd2404_usb_report(text, sizeof(text))) {
        strlcpy(text, "pending\n", sizeof(text));
    }
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_usb_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_usb_status, "A", "OPD2404 SM8650 DWC3 dual-role USB status");

static int
pad_charger_status SYSCTL_HANDLER_ARGS
{
    char text[768];
    unsigned length = opd2404_pmic_report ? opd2404_pmic_report(text, sizeof(text)) : 0;
    if (!length) {
        return SYSCTL_OUT(req, "pending\n", sizeof("pending\n"));
    }
    return SYSCTL_OUT(req, text, length + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_charger_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_charger_status, "A", "OPD2404 PM8550 battery and USB input snapshot");

static int
pad_usb_role SYSCTL_HANDLER_ARGS
{
    if (!opd2404_usb_get_role || !opd2404_usb_set_role) {
        return ENODEV;
    }
    int role = opd2404_usb_get_role();
    int error = sysctl_handle_int(oidp, &role, 0, req);
    if (error || !req->newptr) {
        return error;
    }
    if (proc_suser(current_proc()) != 0) {
        return EPERM;
    }
    return opd2404_usb_set_role(role);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_usb_role, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pad_usb_role, "I", "OPD2404 USB role override (0=auto, 1=device, 2=host, 3=off)");

static int
pad_thermal_status SYSCTL_HANDLER_ARGS
{
    char text[1024];
    if (!opd2404_thermal_report || !opd2404_thermal_report(text, sizeof(text))) {
        strlcpy(text, "pending\n", sizeof(text));
    }
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_thermal_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_thermal_status, "A", "OPD2404 SM8650 TSENS thermal sensors and mTPL pressure level");

static int
pad_buttons_status SYSCTL_HANDLER_ARGS
{
    char text[512];
    if (!opd2404_power_button_report || !opd2404_power_button_report(text, sizeof(text))) {
        strlcpy(text, "pending\n", sizeof(text));
    }
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_buttons_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_buttons_status, "A", "OPD2404 SPMI hardware buttons status (Power, VolUp, VolDown)");

static int
pad_button_inject SYSCTL_HANDLER_ARGS
{
    if (!opd2404_volume_key_pulse) {
        return ENODEV;
    }
    int which = 0;
    int error = sysctl_handle_int(oidp, &which, 0, req);
    if (error || !req->newptr) {
        return error;
    }
    if (proc_suser(current_proc()) != 0) {
        return EPERM;
    }
    int rc = opd2404_volume_key_pulse(which);
    return rc == 0 ? 0 : (rc < 0 ? -rc : EIO);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_button_inject, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pad_button_inject, "I", "OPD2404 volume button HID pulse test (1=VolUp, 2=VolDown, root only)");

static int
pad_brightness SYSCTL_HANDLER_ARGS
{
    if (!opd2404_backlight_get_level || !opd2404_backlight_set_level) {
        return ENODEV;
    }
    int32_t level = 0;
    if (!req->newptr) {
        int rc = opd2404_backlight_get_level(&level);
        if (rc) return rc < 0 ? -rc : EIO;
        return SYSCTL_OUT(req, &level, sizeof(level));
    }
    if (proc_suser(current_proc()) != 0) {
        return EPERM;
    }
    int error = SYSCTL_IN(req, &level, sizeof(level));
    if (error) return error;
    if (level < 0 || level > 2047) return EINVAL;
    int rc = opd2404_backlight_set_level((uint32_t)level);
    return rc == 0 ? 0 : (rc < 0 ? -rc : EIO);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pad_brightness, "I", "OPD2404 dual-KTZ8866 panel brightness (0..2047)");

static int
pad_backlight_status SYSCTL_HANDLER_ARGS
{
    char text[1024];
    if (!opd2404_backlight_report || !opd2404_backlight_report(text, sizeof(text))) {
        strlcpy(text, "pending\n", sizeof(text));
    }
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_backlight_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_backlight_status, "A", "OPD2404 dual-KTZ8866 backlight hardware status");

static int
pad_cpufreq_status SYSCTL_HANDLER_ARGS
{
    char text[1024];
    if (!opd2404_cpufreq_report || !opd2404_cpufreq_report(text, sizeof(text))) {
        strlcpy(text, "pending\n", sizeof(text));
    }
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_cpufreq_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_cpufreq_status, "A", "OPD2404 SM8650 4-domain EPSS CPU and L3 DVFS status");

static int
pad_iris33_status SYSCTL_HANDLER_ARGS
{
    char text[768];
#ifdef XNU_PAD_IRIS33
    if (!opd2404_iris33_report(text, sizeof(text))) {
        strlcpy(text, "pending\n", sizeof(text));
    }
#else
    strlcpy(text, "disabled\n", sizeof(text));
#endif
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_iris33_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pad_iris33_status, "A", "OPD2404 IRIS33 firmware and HFI startup status");

#if (defined(XNU_PAD_DPU_COMMIT_ACTIVE) && XNU_PAD_DPU_COMMIT_ACTIVE) || defined(XNU_PAD_A750_GRAPHICS)
static int
pad_set_boolean(int *mode, struct sysctl_req *req)
{
    int requested = 0, changed = 0;
    int active = __atomic_load_n(mode, __ATOMIC_RELAXED);
    int error = sysctl_io_number(req, active, sizeof(active), &requested, &changed);
    if (error || !changed) {
        return error;
    }
    if (requested != 0 && requested != 1) {
        return EINVAL;
    }
    __atomic_store_n(mode, requested, __ATOMIC_RELAXED);
    return 0;
}
#endif

#if defined(XNU_PAD_DPU_COMMIT_ACTIVE) && XNU_PAD_DPU_COMMIT_ACTIVE
int opd2404_dpu_overlap_mode = 1;
int opd2404_dpu_shared_clean = 0;
int opd2404_dpu_skip_gpu_clean = 1;

static int
pad_dpu_skip_gpu_clean SYSCTL_HANDLER_ARGS
{
    return pad_set_boolean(&opd2404_dpu_skip_gpu_clean, req);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_dpu_skip_gpu_clean, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pad_dpu_skip_gpu_clean, "I", "Skip redundant CPU scanout clean when Adreno already cleaned and invalidated the surface");

static int
pad_dpu_shared_clean SYSCTL_HANDLER_ARGS
{
    return pad_set_boolean(&opd2404_dpu_shared_clean, req);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_dpu_shared_clean, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pad_dpu_shared_clean, "I", "Distribute remaining direct scanout cache ranges between the caller and its worker");

static int
pad_dpu_swap_overlap SYSCTL_HANDLER_ARGS
{
    return pad_set_boolean(&opd2404_dpu_overlap_mode, req);
}

SYSCTL_PROC(_hw, OID_AUTO, opd2404_dpu_swap_overlap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pad_dpu_swap_overlap, "I", "Queue the next direct display swap while the programmed frame awaits vblank");
#endif

#if defined(XNU_PAD_A750_GRAPHICS)
int opd2404_gpu_display_wake = 1;
int opd2404_gpu_measured_bw = 1;
static int
pad_gpu_display_wake SYSCTL_HANDLER_ARGS
{
    return pad_set_boolean(&opd2404_gpu_display_wake, req);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_gpu_display_wake, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pad_gpu_display_wake, "I", "Wake the GPU governor on a pending 120 Hz display fence");
static int
pad_gpu_measured_bw SYSCTL_HANDLER_ARGS
{
    return pad_set_boolean(&opd2404_gpu_measured_bw, req);
}
SYSCTL_PROC(_hw, OID_AUTO, opd2404_gpu_measured_bw, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pad_gpu_measured_bw, "I", "Use measured A750 bus traffic for GMU average bandwidth");
#endif

static int
pad_monotonic_clock SYSCTL_HANDLER_ARGS
{
    uint64_t sample[2] = { 0 };
    size_t size = req->oldlen > sizeof(sample[0]) ? sizeof(sample) : sizeof(sample[0]);
    if (req->oldptr) {
        int error = opd2404_read_monotonic_rtc(sample);
        if (error) {
            return error;
        }
    }
    return SYSCTL_OUT(req, sample, size);
}

static long long pad_rtc_resolution_us = 1000000;
SYSCTL_OID_MANUAL(_kern, OID_AUTO, monotonicclock_rate_usecs, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_KERN,
    &pad_rtc_resolution_us, 0, sysctl_handle_quad, "Q", "PMK8550 counter resolution in microseconds");
SYSCTL_OID_MANUAL(_kern, OID_AUTO, monotonicclock_usecs, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_KERN,
    NULL, 0, pad_monotonic_clock, "Q", "PMK8550 elapsed microseconds with optional Mach time sample");

void opd2404_publish_monotonic_clock(void);
void
opd2404_publish_monotonic_clock(void)
{
    static bool published;
    if (opd2404_read_monotonic_rtc && !__atomic_exchange_n(&published, true, __ATOMIC_ACQ_REL)) {
        sysctl_register_oid(&sysctl__kern_monotonicclock_rate_usecs);
        sysctl_register_oid(&sysctl__kern_monotonicclock_usecs);
    }
}

static int
pad_halt_restart(unsigned int type)
{
    switch (type) {
    case kPEHaltCPU:
        return (int32_t)pad_psci_system_off();
    case kPERestartCPU:
    case kPEPanicRestartCPU:
    case kPEPanicRestartCPUNoCallouts:
        return (int32_t)pad_psci_system_reset();
    default:
        return -1;
    }
}

// Called during single-threaded startup. XNU invokes the platform hook
// after its normal shutdown notifications and filesystem shutdown.
__startup_func
static void
pad_register_restart(void)
{
    if (PE_halt_restart == NULL) {
        PE_halt_restart = pad_halt_restart;
    }
}
STARTUP(SYSCTL, STARTUP_RANK_LAST, pad_register_restart);
#endif

__startup_func
static void
pad_reset_after_page_check(void)
{
    uint64_t frequency, start, now;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r" (frequency));
    if (frequency == 0 || frequency > UINT32_MAX) {
        return;
    }

    // A dedicated first-entry image uses this delay as a signal when the
    // framebuffer is unavailable. The counter works with IRQs masked.
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r" (start));
    do {
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r" (now));
    } while (now - start < frequency * 8);

    const uint64_t status = pad_psci_system_reset();
    printf("OPD2404 page checkpoint: PSCI returned 0x%llx\n", (unsigned long long)status);
}

// This runs on the boot CPU after VM and the console are initialized, before
// IOKit starts the board drivers. Log the live register, not TCR_EL1_BOOT.
__startup_func
static void
pad_report_page_granules(void)
{
    int enabled = 0;
    if (!PE_parse_boot_argn("opd2404-page-diag", &enabled, sizeof(enabled)) || enabled < 1 || enabled > 2) {
        return;
    }

    uint64_t tcr, sctlr;
    __asm__ volatile("mrs %0, tcr_el1" : "=r" (tcr));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r" (sctlr));
    unsigned tg0 = (tcr >> TCR_TG0_GRANULE_SHIFT) & TCR_TG0_GRANULE_MASK;
    unsigned tg1 = (tcr >> TCR_TG1_GRANULE_SHIFT) & TCR_TG1_GRANULE_MASK;
    printf("OPD2404 pages: TCR_EL1=0x%llx TG0=%u TG1=%u MMU=%u arm_shift=%u vm_shift=%d vm_bytes=%llu\n",
        (unsigned long long)tcr, tg0, tg1, (unsigned)(sctlr & 1),
        (unsigned)ARM_PGSHIFT, page_shift, (unsigned long long)page_size);

    if (enabled == 2 && tg0 == 2 && tg1 == 1 && (sctlr & 1) && ARM_PGSHIFT == 14 &&
        page_shift == 14 && page_size == 16384) {
        pad_reset_after_page_check();
    }
}
STARTUP(SYSCTL, STARTUP_RANK_LAST, pad_report_page_granules);

// ArmCpu only installs a sleep handler when explicitly enabled by a boot arg.
void (*arm64_platform_sleep_hook)(boolean_t boot_cpu) = NULL;

void native_exit_trace(int pid, const char *name, int status);
void native_exit_trace(int pid, const char *name, int status) {
    int enabled = 0;
    if (PE_parse_boot_argn("exec-log", &enabled, sizeof(enabled)) && enabled)
        printf("OPD2404 exit: pid=%d name=%s status=%d\n", pid, name ? name : "?", status);
}

#if defined(XNU_PAD_DIRECT_UFS) && XNU_PAD_DIRECT_UFS
enum { PAD_TZ_ERROR_COUNT = 8, PAD_TZ_ERROR_BYTES = 176 };
static char pad_tz_file_errors[PAD_TZ_ERROR_COUNT][PAD_TZ_ERROR_BYTES];
static unsigned pad_tz_file_error_lock;
static unsigned pad_tz_file_error_next;

static bool
pad_timezone_path(const char *path)
{
    static const char *const roots[] = {
        "/usr/share/zoneinfo.default", "/usr/share/zoneinfo", "/usr/share/icu",
        "/var/db/timezone", "/private/var/db/timezone", "/var/db/icutz", "/private/var/db/icutz",
        "/var/db/icu", "/private/var/db/icu", "/etc/localtime", "/private/etc/localtime",
    };
    for (unsigned i = 0; i < sizeof(roots) / sizeof(roots[0]); ++i) {
        const size_t length = strlen(roots[i]);
        if (strncmp(path, roots[i], length) || (path[length] && path[length] != '/'))
            continue;
        for (const char *p = path + length; *p; ++p) {
            const char c = *p;
            if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  c == '/' || c == '_' || c == '-' || c == '+' || c == '.'))
                return false;
        }
        return true;
    }
    return false;
}

void opd2404_note_tzinit_file_error(unsigned, int, const uint64_t *, int);
void
opd2404_note_tzinit_file_error(unsigned call, int pid, const uint64_t *args, int error)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("opd2404-boot-trace", &enabled, sizeof(enabled)) || enabled != 1)
        return;

    const char *operation;
    unsigned index = 0;
    switch (call) {
    case SYS_open: case SYS_open_nocancel: operation = "open"; break;
    case SYS_openat: case SYS_openat_nocancel: operation = "openat"; index = 1; break;
    case SYS_readlink: operation = "readlink"; break;
    case SYS_readlinkat: operation = "readlinkat"; index = 1; break;
    case SYS_symlink: operation = "symlink"; index = 1; break;
    case SYS_symlinkat: operation = "symlinkat"; index = 2; break;
    case SYS_unlink: operation = "unlink"; break;
    case SYS_unlinkat: operation = "unlinkat"; index = 1; break;
    case SYS_stat: case SYS_stat64: operation = "stat"; break;
    case SYS_lstat: case SYS_lstat64: operation = "lstat"; break;
    case SYS_statfs: case SYS_statfs64: operation = "statfs"; break;
    case SYS_fstatat: case SYS_fstatat64: operation = "fstatat"; index = 1; break;
    case SYS_getattrlist: operation = "getattrlist"; break;
    case SYS_getattrlistat: operation = "getattrlistat"; index = 1; break;
    case SYS_access: operation = "access"; break;
    case SYS_faccessat: operation = "faccessat"; index = 1; break;
    case SYS_mkdir: operation = "mkdir"; break;
    case SYS_mkdirat: operation = "mkdirat"; index = 1; break;
    case SYS_rmdir: operation = "rmdir"; break;
    default: return;
    }

    char path[112];
    size_t copied = 0;
    if (copyinstr((user_addr_t)args[index], path, sizeof(path), &copied) || !pad_timezone_path(path))
        return;
    char line[PAD_TZ_ERROR_BYTES];
    snprintf(line, sizeof(line), "OPD2404 tzinit: pid=%d op=%s errno=%d path=%s\n", pid, operation, error, path);
    if (__atomic_exchange_n(&pad_tz_file_error_lock, 1, __ATOMIC_ACQUIRE))
        return;
    unsigned previous = (pad_tz_file_error_next + PAD_TZ_ERROR_COUNT - 1) % PAD_TZ_ERROR_COUNT;
    if (strcmp(line, pad_tz_file_errors[previous])) {
        strlcpy(pad_tz_file_errors[pad_tz_file_error_next], line, sizeof(pad_tz_file_errors[0]));
        pad_tz_file_error_next = (pad_tz_file_error_next + 1) % PAD_TZ_ERROR_COUNT;
    }
    __atomic_store_n(&pad_tz_file_error_lock, 0, __ATOMIC_RELEASE);
}

unsigned opd2404_copy_tzinit_file_errors(char *, size_t);
unsigned
opd2404_copy_tzinit_file_errors(char *text, size_t capacity)
{
    if (__atomic_exchange_n(&pad_tz_file_error_lock, 1, __ATOMIC_ACQUIRE))
        return 0;
    unsigned bytes = 0;
    for (unsigned i = 0; i < PAD_TZ_ERROR_COUNT; ++i) {
        const char *line = pad_tz_file_errors[(pad_tz_file_error_next + i) % PAD_TZ_ERROR_COUNT];
        const size_t length = strlen(line);
        if (length && length < capacity - bytes) {
            memcpy(text + bytes, line, length);
            bytes += length;
        }
    }
    if (bytes)
        text[bytes] = '\0';
    __atomic_store_n(&pad_tz_file_error_lock, 0, __ATOMIC_RELEASE);
    return bytes;
}

extern void opd2404_sample_display_wait(task_t, const char *, int, bool);
static unsigned pad_display_wait_lock;
static char pad_windowserver_wait[448];
static char pad_loginwindow_wait[448];
static char pad_kernelmanagerd_wait[448];
static char pad_user_account_updater_wait[448];
static char pad_desktop_session[128];
static char pad_windowserver_exit[160];
static char pad_loginwindow_exit[160];
static char pad_authd_exit[160];
static char pad_securityagent_exit[160];
static char pad_user_account_updater_exit[160];
static bool pad_desktop_processes_ready;

bool opd2404_desktop_processes_running(void);
bool
opd2404_desktop_processes_running(void)
{
    return __atomic_load_n(&pad_desktop_processes_ready, __ATOMIC_ACQUIRE);
}

void opd2404_note_desktop_exit(const char *, int, int, unsigned, uint64_t);
void
opd2404_note_desktop_exit(const char *name, int pid, int status, unsigned reason_namespace, uint64_t reason)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("opd2404-boot-trace", &enabled, sizeof(enabled)) || enabled != 1)
        return;
    if (!strcmp(name, "WindowServer") || !strcmp(name, "loginwindow"))
        __atomic_store_n(&pad_desktop_processes_ready, false, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&pad_display_wait_lock, 1, __ATOMIC_ACQUIRE))
        return;
    char *line = pad_loginwindow_exit;
    if (!strcmp(name, "WindowServer"))
        line = pad_windowserver_exit;
    else if (!strcmp(name, "authd"))
        line = pad_authd_exit;
    else if (!strcmp(name, "SecurityAgent"))
        line = pad_securityagent_exit;
    else if (!strcmp(name, "UserAccountUpdat"))
        line = pad_user_account_updater_exit;
    snprintf(line, sizeof(pad_windowserver_exit),
        "OPD2404 desktop exit: %s pid=%d status=%#x reason=%u:%llu",
        name, pid, (unsigned)status, reason_namespace, (unsigned long long)reason);
    __atomic_store_n(&pad_display_wait_lock, 0, __ATOMIC_RELEASE);
}

void opd2404_note_display_primary_sample(const char *name, const char *line);
void
opd2404_note_display_primary_sample(const char *name, const char *line)
{
    if (__atomic_exchange_n(&pad_display_wait_lock, 1, __ATOMIC_ACQUIRE))
        return;
    if (!strcmp(name, "WindowServer"))
        strlcpy(pad_windowserver_wait, line, sizeof(pad_windowserver_wait));
    if (!strcmp(name, "loginwindow"))
        strlcpy(pad_loginwindow_wait, line, sizeof(pad_loginwindow_wait));
    if (!strcmp(name, "kernelmanagerd"))
        strlcpy(pad_kernelmanagerd_wait, line, sizeof(pad_kernelmanagerd_wait));
    if (!strcmp(name, "UserAccountUpdater"))
        strlcpy(pad_user_account_updater_wait, line, sizeof(pad_user_account_updater_wait));
    __atomic_store_n(&pad_display_wait_lock, 0, __ATOMIC_RELEASE);
}

unsigned opd2404_copy_display_wait_samples(char *text, size_t capacity);
static char pad_authd_peer_lookups[4][104];

void opd2404_note_authd_peer_lookup(unsigned, int, int, unsigned, unsigned, int);
void
opd2404_note_authd_peer_lookup(unsigned kind, int caller, int target, unsigned operation,
    unsigned detail, int result)
{
    unsigned enabled = 0;
    if (kind >= sizeof(pad_authd_peer_lookups) / sizeof(pad_authd_peer_lookups[0]) ||
        !PE_parse_boot_argn("opd2404-boot-trace", &enabled, sizeof(enabled)) || enabled != 1 ||
        __atomic_exchange_n(&pad_display_wait_lock, 1, __ATOMIC_ACQUIRE))
        return;
    char *line = pad_authd_peer_lookups[kind];
    snprintf(line, sizeof(pad_authd_peer_lookups[0]),
        "OPD2404 authd peer: kind=%u caller=%d target=%d op=%u detail=%u result=%d",
        kind, caller, target, operation, detail, result);
    __atomic_store_n(&pad_display_wait_lock, 0, __ATOMIC_RELEASE);
}

unsigned
opd2404_copy_display_wait_samples(char *text, size_t capacity)
{
    if (__atomic_exchange_n(&pad_display_wait_lock, 1, __ATOMIC_ACQUIRE))
        return 0;
    const char *const lines[] = {pad_desktop_session, pad_user_account_updater_wait, pad_user_account_updater_exit,
        pad_windowserver_exit, pad_loginwindow_exit, pad_authd_exit, pad_securityagent_exit,
        pad_authd_peer_lookups[0], pad_authd_peer_lookups[1], pad_authd_peer_lookups[2], pad_authd_peer_lookups[3],
        pad_windowserver_wait, pad_loginwindow_wait, pad_kernelmanagerd_wait};
    size_t written = 0;
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
        const size_t length = strlen(lines[i]);
        if (length && length < capacity - written) {
            memcpy(text + written, lines[i], length);
            written += length;
            text[written++] = '\n';
        }
    }
    __atomic_store_n(&pad_display_wait_lock, 0, __ATOMIC_RELEASE);
    return (unsigned)written;
}

struct pad_display_wait_snapshot {
    bool primary, sample_stacks;
    int windowserver, loginwindow, finder, dock, setup, user_account_updater;
};

static int
padSampleDisplayProcess(proc_t proc, void *arg)
{
    struct pad_display_wait_snapshot *snapshot = arg;
    const char *name = proc_best_name(proc);
    const int pid = proc_pid(proc);
    if (!strcmp(name, "WindowServer")) {
        snapshot->windowserver = pid;
        if (snapshot->sample_stacks)
            opd2404_sample_display_wait(proc_task(proc), name, pid, snapshot->primary);
    } else if (!strcmp(name, "loginwindow")) {
        snapshot->loginwindow = pid;
        if (snapshot->sample_stacks)
            opd2404_sample_display_wait(proc_task(proc), name, pid, true);
    } else if (!strcmp(name, "kernelmanagerd")) {
        if (snapshot->sample_stacks)
            opd2404_sample_display_wait(proc_task(proc), name, pid, true);
    } else if (!strcmp(name, "Finder")) {
        snapshot->finder = pid;
    } else if (!strcmp(name, "Dock")) {
        snapshot->dock = pid;
    } else if (!strcmp(name, "Setup Assistant")) {
        snapshot->setup = pid;
    } else if (!strcmp(name, "UserAccountUpdater") || !strcmp(name, "UserAccountUpdat")) {
        snapshot->user_account_updater = pid;
        if (snapshot->sample_stacks)
            opd2404_sample_display_wait(proc_task(proc), "UserAccountUpdater", pid, true);
    } else if (snapshot->sample_stacks && !snapshot->primary && !strcmp(name, "clocksyncd")) {
        opd2404_sample_display_wait(proc_task(proc), name, pid, false);
    }
    return PROC_RETURNED;
}

bool opd2404_probe_desktop_processes(void);
bool
opd2404_probe_desktop_processes(void)
{
    struct pad_display_wait_snapshot snapshot = {0};
    proc_iterate(PROC_ALLPROCLIST | PROC_NOWAITTRANS, padSampleDisplayProcess, &snapshot, NULL, NULL);
    bool ready = snapshot.windowserver && snapshot.loginwindow && snapshot.finder && snapshot.dock;
    __atomic_store_n(&pad_desktop_processes_ready, ready, __ATOMIC_RELEASE);
    return ready;
}

void opd2404_display_wait_snapshot(bool primary);
void
opd2404_display_wait_snapshot(bool primary)
{
    struct pad_display_wait_snapshot snapshot = {.primary = primary, .sample_stacks = true};
    proc_iterate(PROC_ALLPROCLIST | PROC_NOWAITTRANS, padSampleDisplayProcess, &snapshot, NULL, NULL);
    __atomic_store_n(&pad_desktop_processes_ready,
        snapshot.windowserver && snapshot.loginwindow && snapshot.finder && snapshot.dock,
        __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&pad_display_wait_lock, 1, __ATOMIC_ACQUIRE))
        return;
    snprintf(pad_desktop_session, sizeof(pad_desktop_session),
        "OPD2404 session: WindowServer=%d loginwindow=%d Finder=%d Dock=%d SetupAssistant=%d UserAccountUpdater=%d",
        snapshot.windowserver, snapshot.loginwindow, snapshot.finder, snapshot.dock, snapshot.setup,
        snapshot.user_account_updater);
    __atomic_store_n(&pad_display_wait_lock, 0, __ATOMIC_RELEASE);
}

// Keep the last delivered exception for PID 1 while the Boot trace is enabled.
// The exit path formats it into the existing panic record.
static unsigned init_fault_enabled;
static unsigned init_fault_lock;
static uint64_t init_image_base;
static uint64_t watchdog_image_base;
static int watchdog_image_pid;
static uint64_t windowserver_image_base;
static int windowserver_image_pid;
static struct {
    unsigned valid;
    int exception;
    uint64_t code, subcode, pc, lr, sp, esr, far, slide, tcr;
    uint64_t x0, x1, x16, x17;
} init_fault;

__startup_func
static void
pad_init_fault_trace(void)
{
    PE_parse_boot_argn("opd2404-boot-trace", &init_fault_enabled, sizeof(init_fault_enabled));
}
STARTUP(SYSCTL, STARTUP_RANK_LAST, pad_init_fault_trace);

void opd2404_note_init_exec(uint64_t image_base);
void
opd2404_note_init_exec(uint64_t image_base)
{
    if (init_fault_enabled && proc_selfpid() == 1)
        __atomic_store_n(&init_image_base, image_base, __ATOMIC_RELAXED);
}

void opd2404_note_watchdog_exec(int pid, uint64_t image_base);
void
opd2404_note_watchdog_exec(int pid, uint64_t image_base)
{
    if (!init_fault_enabled)
        return;
    __atomic_store_n(&watchdog_image_base, image_base, __ATOMIC_RELAXED);
    __atomic_store_n(&watchdog_image_pid, pid, __ATOMIC_RELEASE);
}

void opd2404_note_windowserver_exec(int pid, uint64_t image_base);
void
opd2404_note_windowserver_exec(int pid, uint64_t image_base)
{
    if (!init_fault_enabled)
        return;
    __atomic_store_n(&windowserver_image_base, image_base, __ATOMIC_RELAXED);
    __atomic_store_n(&windowserver_image_pid, pid, __ATOMIC_RELEASE);
}

void opd2404_capture_init_fault(int exception, const int64_t *codes, unsigned count,
                              void *saved_state, uint32_t slide);
void
opd2404_capture_init_fault(int exception, const int64_t *codes, unsigned count,
                          void *saved_state, uint32_t slide)
{
    if (!init_fault_enabled || proc_selfpid() != 1)
        return;
    const int type = exception & ~EXC_PTRAUTH_BIT;
    if (type != EXC_BAD_ACCESS && type != EXC_BAD_INSTRUCTION &&
        type != EXC_ARITHMETIC && type != EXC_BREAKPOINT)
        return;
    arm_saved_state_t *state = saved_state;
    if (!state || !is_saved_state64(state) ||
        __atomic_exchange_n(&init_fault_lock, 1, __ATOMIC_ACQUIRE))
        return;

    init_fault.exception = exception;
    init_fault.code = count ? (uint64_t)codes[0] : 0;
    init_fault.subcode = count > 1 ? (uint64_t)codes[1] : 0;
    init_fault.pc = get_saved_state_pc(state);
    init_fault.lr = get_saved_state_lr(state);
    init_fault.sp = get_saved_state_sp(state);
    init_fault.esr = get_saved_state_esr(state);
    init_fault.far = get_saved_state_far(state);
    init_fault.slide = slide;
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(init_fault.tcr));
    init_fault.x0 = get_saved_state_reg(state, 0);
    init_fault.x1 = get_saved_state_reg(state, 1);
    init_fault.x16 = get_saved_state_reg(state, 16);
    init_fault.x17 = get_saved_state_reg(state, 17);
    init_fault.valid = 1;
    __atomic_store_n(&init_fault_lock, 0, __ATOMIC_RELEASE);
}

static void
padAppendUserStack(char *out, size_t capacity, size_t used, uint64_t image_base)
{
    uintptr_t frames[16];
    struct backtrace_user_info info = BTUINFO_INIT;
    const unsigned count = backtrace_user(frames, sizeof(frames) / sizeof(frames[0]), NULL, &info);
    int written = snprintf(out + used, capacity - used,
        "image_base=%#llx unwind_error=%d frames=",
        image_base, info.btui_error);
    if (written < 0 || (size_t)written >= capacity - used)
        return;
    used += (size_t)written;
    for (unsigned i = 0; i < count; ++i) {
        written = snprintf(out + used, capacity - used, " %#llx", (unsigned long long)frames[i]);
        if (written < 0 || (size_t)written >= capacity - used)
            return;
        used += (size_t)written;
    }
}

void opd2404_trace_windowserver_abort(int pid);
void
opd2404_trace_windowserver_abort(int pid)
{
    if (!init_fault_enabled || pid != proc_selfpid())
        return;
    const uint64_t base = __atomic_load_n(&windowserver_image_pid, __ATOMIC_ACQUIRE) == pid
        ? __atomic_load_n(&windowserver_image_base, __ATOMIC_RELAXED) : 0;
    char report[512];
    const int prefix = snprintf(report, sizeof(report), "OPD2404 WindowServer SIGABRT pid=%d ", pid);
    padAppendUserStack(report, sizeof(report), (size_t)prefix, base);
    printf("%s\n", report);
}

void opd2404_trace_windowserver_metal_error(user_addr_t payload, uint32_t length);
void
opd2404_trace_windowserver_metal_error(user_addr_t payload, uint32_t length)
{
    if (!init_fault_enabled || !payload || !length)
        return;

    char message[897];
    const size_t bytes = length < sizeof(message) ? length : sizeof(message) - 1;
    const int error = copyin(payload, message, bytes);
    if (error) {
        printf("OPD2404 WindowServer Metal library pid=%d payload_bytes=%u copy_error=%d\n",
            proc_selfpid(), length, error);
        return;
    }
    message[bytes] = '\0';
    for (size_t i = 0; i < bytes && message[i]; ++i) {
        if ((unsigned char)message[i] < 32 || (unsigned char)message[i] > 126)
            message[i] = ' ';
    }
    printf("OPD2404 WindowServer Metal library pid=%d payload_bytes=%u: %s\n",
        proc_selfpid(), length, message);
}

void opd2404_append_watchdog_fault(int pid, int signal, char *out, size_t capacity);
void
opd2404_append_watchdog_fault(int pid, int signal, char *out, size_t capacity)
{
    if (!init_fault_enabled || signal != SIGTRAP || pid != proc_selfpid())
        return;
    const size_t used = strnlen(out, capacity);
    if (used == capacity)
        return;

    arm_saved_state_t *state = find_user_regs(current_thread());
    if (!state || !is_saved_state64(state))
        return;
    const uint64_t pc = get_saved_state_pc(state);
    const uint64_t x0 = get_saved_state_reg(state, 0);
    uint32_t instruction = 0;
    const int instruction_error = copyin(pc, &instruction, sizeof(instruction));
    char message[161] = { 0 };
    size_t copied = 0;
    if (copyinstr(x0, message, sizeof(message), &copied))
        message[0] = '\0';
    for (size_t i = 0; message[i]; ++i) {
        if ((unsigned char)message[i] < 32 || (unsigned char)message[i] > 126)
            message[i] = '?';
    }
    const int written = snprintf(out + used, capacity - used,
        "\nwatchdogd SIGTRAP PC=%#llx ESR=%#llx insn=%#x insn_error=%d x0=%#llx message=%.160s\n",
        pc, get_saved_state_esr(state), instruction, instruction_error, x0, message);
    if (written < 0 || (size_t)written >= capacity - used)
        return;
    const uint64_t base = __atomic_load_n(&watchdog_image_pid, __ATOMIC_ACQUIRE) == pid
        ? __atomic_load_n(&watchdog_image_base, __ATOMIC_RELAXED) : 0;
    padAppendUserStack(out, capacity, used + (size_t)written, base);
}

void opd2404_format_init_fault(const char *prefix, int signal, int sender,
                             char *out, size_t capacity);
void
opd2404_format_init_fault(const char *prefix, int signal, int sender,
                         char *out, size_t capacity)
{
    int length = snprintf(out, capacity, "%s", prefix);
    if (!init_fault_enabled || length < 0 || (size_t)length >= capacity)
        return;

    if (signal == SIGABRT && proc_selfpid() == 1) {
        const uint64_t image_base = __atomic_load_n(&init_image_base, __ATOMIC_RELAXED);
        const int written = snprintf(out + length, capacity - (size_t)length,
            "\nPID 1 SIGABRT si_pid=%d ", sender);
        if (written >= 0 && (size_t)written < capacity - (size_t)length)
            padAppendUserStack(out, capacity, (size_t)length + (size_t)written, image_base);
        return;
    }

    if (__atomic_exchange_n(&init_fault_lock, 1, __ATOMIC_ACQUIRE))
        return;
    // The aborted thread can have run another exception handler before exit.
    __typeof__(init_fault) fault = init_fault;
    __atomic_store_n(&init_fault_lock, 0, __ATOMIC_RELEASE);
    if (!fault.valid)
        return;
    snprintf(out + length, capacity - (size_t)length,
        "\nPID 1 last EL0 exception=%d code=%#llx subcode=%#llx"
        "\nPC=%#llx LR=%#llx SP=%#llx ESR=%#llx FAR=%#llx cache_slide=%#llx TCR=%#llx"
        "\nx0=%#llx x1=%#llx x16=%#llx x17=%#llx",
        fault.exception, fault.code, fault.subcode, fault.pc, fault.lr, fault.sp,
        fault.esr, fault.far, fault.slide, fault.tcr, fault.x0, fault.x1, fault.x16, fault.x17);
}
#endif
