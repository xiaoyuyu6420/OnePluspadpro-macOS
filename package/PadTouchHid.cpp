// SPDX-License-Identifier: BSD-2-Clause-Patent
// Feed the physical NT36532 event stream to the project's touch-only IOHIDDevice.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void padHidClassInit(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
extern "C" IOService *native_hid_touch_allocate(void);
extern "C" void opd2404_pogo_start(IOService *);
extern "C" IOService *opd2404_pointer_start(IOService *);
extern "C" void opd2404_pen_start(IOService *);
extern "C" void opd2404_pen_reset();
extern "C" bool opd2404_pen_in_range();
extern "C" void opd2404_pen_stats(unsigned *, unsigned *);
extern "C" IOReturn opd2404_pointer_send(bool, unsigned, unsigned);
extern "C" IOReturn opd2404_touch_wake_send(bool);
extern "C" bool opd2404_gop_asleep();
extern "C" void opd2404_cpufreq_note_input(uint64_t) __attribute__((weak_import));
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" {
volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
}
namespace {
void (*touchSink)(void *);
void *touchContext;
IOService *activitySource;
IOService *pointerSource;
uint32_t hidStage, accepted, rejected, consumerClasses;
uint32_t pointerClasses, pointerAccepted, pointerErrors, pointerDowns, pointerUps;
uint32_t malformedFrames;
uint64_t lastValidFrame, lastContact, lastPointerDown, lastPointerUp;
// Only the controller thread updates contact ownership and coordinates.
int pointerId;
unsigned pointerX, pointerY;
bool waitForLift;
bool wakeContact;
uint64_t wakeDeadline;
uint32_t touchWakes, wakeReleases, touchResets;
unsigned stationaryFrames;
uint64_t heldReportDeadline;
int32_t startResult;
}

extern "C" void native_touch_set_sink(void (*notify)(void *), void *context)
{
    touchContext = context;
    __atomic_store_n(&touchSink, notify, __ATOMIC_RELEASE);
}
extern "C" void native_buttons_set_sink(void (*)(void *, uint32_t), void *) {}
extern "C" bool native_hid_input_requested() { return false; }
static uint32_t hidChildren(IORegistryEntry *parent, unsigned depth)
{
    if (!depth) return 0;
    OSIterator *children = parent->getChildIterator(gIOServicePlane);
    if (!children) return 0;
    uint32_t classes = 0;
    while (OSObject *child = children->getNextObject()) {
        if (child->metaCast("IOHIDInterface")) classes |= 1;
        if (child->metaCast("IOHIDEventDriver")) classes |= 2;
        if (child->metaCast("IOHIDEventService")) classes |= 4;
        if (auto *entry = OSDynamicCast(IORegistryEntry, child))
            classes |= hidChildren(entry, depth - 1);
    }
    children->release();
    return classes;
}
extern "C" unsigned opd2404_hid_clients(IOService *service)
{
    return hidChildren(service, 4);
}
extern "C" void native_hid_live_checkpoint(IOService *device)
{
    __atomic_store_n(&consumerClasses, hidChildren(device, 4), __ATOMIC_RELAXED);
    if (auto *pointer = __atomic_load_n(&pointerSource, __ATOMIC_ACQUIRE))
        __atomic_store_n(&pointerClasses, hidChildren(pointer, 4), __ATOMIC_RELAXED);
}
extern "C" void native_hid_input_observed(unsigned event, int result)
{
    if (event == 6)
        __atomic_fetch_add(result == kIOReturnSuccess ? &accepted : &rejected, 1u, __ATOMIC_RELAXED);
}

static IOService *prepareBoardHid()
{
    __atomic_store_n(&hidStage, 1u, __ATOMIC_RELEASE);
    startResult = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    if (startResult != KERN_SUCCESS) return nullptr;
    auto name = OSSymbol::withCString("IOHIDDevice");
    const auto *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (!parent || parent->getClassSize() != 0xd0) return nullptr;
    auto match = IOService::serviceMatching("IOHIDResource");
    IOService *provider = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(match);
    if (!provider) return nullptr;
    __atomic_store_n(&hidStage, 2u, __ATOMIC_RELEASE);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (handle) {
        padHidClassInit();
        startResult = OSMetaClass::postModLoad(handle);
        if (startResult == KERN_SUCCESS) return provider;
    }
    provider->release();
    return nullptr;
}

// Both calls come from the same board input initialization thread. The panel
// publishes only after its firmware is ready; the removable cover can start earlier.
extern "C" void opd2404_hid_start(bool pogo)
{
    static IOService *provider;
    if (!provider) provider = prepareBoardHid();
    if (!provider) return;
    if (pogo) {
        opd2404_pogo_start(provider);
        return;
    }
    IOService *digitizer = native_hid_touch_allocate();
    bool attached = digitizer && digitizer->init() && digitizer->attach(provider);
    if (attached && digitizer->start(provider)) {
        activitySource = digitizer;
        opd2404_pen_start(provider);
        __atomic_store_n(&pointerSource, opd2404_pointer_start(provider), __ATOMIC_RELEASE);
        __atomic_store_n(&hidStage, 3u, __ATOMIC_RELEASE);
    } else {
        startResult = kIOReturnNotReady;
        if (attached) digitizer->detach(provider);
        OSSafeReleaseNULL(digitizer);
    }
}

static bool sendPointer(bool down, unsigned x, unsigned y)
{
    const bool sent = opd2404_pointer_send(down, x, y) == kIOReturnSuccess;
    if (sent) { pointerX = x; pointerY = y; }
    __atomic_fetch_add(sent ? &pointerAccepted : &pointerErrors, 1u, __ATOMIC_RELAXED);
    return sent;
}

extern "C" bool opd2404_digitizer_wake_gesture(void)
{
    auto *power = IOService::getPMRootDomain();
    if (!activitySource || !power || !opd2404_gop_asleep()) return false;
    power->requestUserActive(activitySource, "TouchScreen");
    return true;
}

static void trackPointer(unsigned count, const int *ids, const int *xs, const int *ys, uint64_t now)
{
    if (!__atomic_load_n(&pointerSource, __ATOMIC_ACQUIRE)) return;
    const bool asleep = opd2404_gop_asleep();
    // A new contact on a sleeping display is a physical wake gesture. Release
    // it cleanly once the finger lifts, the display finishes waking, or after
    // a bounded timeout so a missed lift can never wedge touch input.
    if (!wakeContact && !pointerId && !native_touch_count && count && asleep) {
        if (opd2404_touch_wake_send(true) == kIOReturnSuccess) {
            wakeContact = true;
            clock_interval_to_deadline(1500, kMillisecondScale, &wakeDeadline);
            __atomic_fetch_add(&touchWakes, 1u, __ATOMIC_RELAXED);
        }
    }
    if (wakeContact) {
        if (!count || !asleep || now >= wakeDeadline) {
            if (opd2404_touch_wake_send(false) == kIOReturnSuccess) {
                wakeContact = false;
                wakeDeadline = 0;
                __atomic_fetch_add(&wakeReleases, 1u, __ATOMIC_RELAXED);
            }
            if (asleep || !count) return;
        } else {
            return;
        }
    }
    if (waitForLift) {
        waitForLift = count != 0;
        if (waitForLift) return;
    }
    unsigned slot = 0;
    if (pointerId) {
        while (slot < count && ids[slot] != pointerId) ++slot;
        if (slot == count) {
            if (sendPointer(false, pointerX, pointerY)) {
                __atomic_store_n(&lastPointerUp, now, __ATOMIC_RELAXED);
                __atomic_fetch_add(&pointerUps, 1u, __ATOMIC_RELAXED);
                pointerId = 0;
                waitForLift = count != 0;
            }
            return;
        }
    } else if (!count) return;

    const unsigned x = static_cast<unsigned>(xs[slot]) * 32767u / 29999u;
    const unsigned y = static_cast<unsigned>(ys[slot]) * 32767u / 21199u;
    if (pointerId && x == pointerX && y == pointerY) return;
    if (!pointerId) {
        // Place the cursor at the first physical contact before clicking, with
        // a brief separation so HID event processing keeps move and click distinct.
        if (sendPointer(false, x, y)) {
            IOSleep(1);
            if (sendPointer(true, x, y)) {
                __atomic_store_n(&lastPointerDown, mach_absolute_time(), __ATOMIC_RELAXED);
                pointerId = ids[slot];
                __atomic_fetch_add(&pointerDowns, 1u, __ATOMIC_RELAXED);
            }
        }
    } else sendPointer(true, x, y);
}

extern "C" void opd2404_digitizer_reset(void)
{
    __atomic_fetch_add(&touchResets, 1u, __ATOMIC_RELAXED);
    opd2404_pen_reset();
    if (wakeContact) {
        opd2404_touch_wake_send(false);
        wakeContact = false;
        wakeDeadline = 0;
        __atomic_fetch_add(&wakeReleases, 1u, __ATOMIC_RELAXED);
    }
    if (pointerId) {
        if (sendPointer(false, pointerX, pointerY)) {
            __atomic_store_n(&lastPointerUp, mach_absolute_time(), __ATOMIC_RELAXED);
            __atomic_fetch_add(&pointerUps, 1u, __ATOMIC_RELAXED);
        }
        pointerId = 0;
    }
    waitForLift = false;
    if (native_touch_count) {
        __atomic_fetch_add(&native_touch_seq, 1u, __ATOMIC_ACQ_REL);
        native_touch_count = 0;
        __atomic_fetch_add(&native_touch_seq, 1u, __ATOMIC_RELEASE);
        heldReportDeadline = 0;
        if (auto notify = __atomic_load_n(&touchSink, __ATOMIC_ACQUIRE))
            notify(touchContext);
    }
}

// Called by the controller thread that owns these HID contact states.
extern "C" bool opd2404_digitizer_active(void)
{
    return native_touch_count || pointerId || wakeContact || opd2404_pen_in_range();
}

extern "C" void opd2404_digitizer_frame(const uint8_t *packet)
{
    unsigned count = 0;
    unsigned used = 0;
    int ids[10], xs[10], ys[10];
    for (unsigned i = 0; i < 10; ++i) {
        const uint8_t *p = packet + 6 * i;
        const unsigned id = p[0] >> 3, state = p[0] & 7;
        if (!id || id > 10 || (state != 1 && state != 2)) continue;
        const unsigned x = (p[1] << 8) | p[2], y = (p[3] << 8) | p[4];
        if ((used & (1u << id)) || x >= 21200 || y >= 30000) {
            __atomic_fetch_add(&malformedFrames, 1u, __ATOMIC_RELAXED);
            return;
        }
        used |= 1u << id;
        ids[count] = id;
        xs[count] = y;
        ys[count] = 21199 - x;
        ++count;
    }
    const uint64_t now = mach_absolute_time();
    __atomic_store_n(&lastValidFrame, now, __ATOMIC_RELAXED);
    if (count) {
        __atomic_store_n(&lastContact, now, __ATOMIC_RELAXED);
        if (opd2404_cpufreq_note_input) opd2404_cpufreq_note_input(now);
    }
    trackPointer(count, ids, xs, ys, now);
    if (!count && !native_touch_count) return;
    // Some panel modes repeat an unchanged multitouch report at scan rate.
    // Preserve every ID/position transition and continue reporting a held
    // contact at 10 Hz, after the HID event driver has accepted the state.
    if (count && count == native_touch_count && now < heldReportDeadline) {
        unsigned i = 0;
        while (i < count && ids[i] == native_touch_ids[i] &&
               xs[i] == native_touch_xs[i] && ys[i] == native_touch_ys[i]) ++i;
        if (i == count) {
            __atomic_add_fetch(&stationaryFrames, 1u, __ATOMIC_RELAXED);
            return;
        }
    }
    if (count && !native_touch_count && activitySource) {
        if (auto *power = IOService::getPMRootDomain())
            power->requestUserActive(activitySource, "TouchScreen");
    }
    __atomic_fetch_add(&native_touch_seq, 1u, __ATOMIC_ACQ_REL);
    for (unsigned i = 0; i < count; ++i) {
        native_touch_ids[i] = ids[i];
        native_touch_xs[i] = xs[i];
        native_touch_ys[i] = ys[i];
    }
    native_touch_count = count;
    __atomic_fetch_add(&native_touch_seq, 1u, __ATOMIC_RELEASE);
    auto notify = __atomic_load_n(&touchSink, __ATOMIC_ACQUIRE);
    heldReportDeadline = 0;
    const unsigned before = __atomic_load_n(&accepted, __ATOMIC_RELAXED);
    if (notify) notify(touchContext);
    if (count && __atomic_load_n(&accepted, __ATOMIC_RELAXED) != before)
        clock_interval_to_deadline(100, kMillisecondScale, &heldReportDeadline);
}
extern "C" unsigned opd2404_digitizer_report(char *text, size_t size)
{
    auto uptimeMs = [](const uint64_t *stamp) {
        uint64_t ns;
        absolutetime_to_nanoseconds(__atomic_load_n(stamp, __ATOMIC_RELAXED), &ns);
        return ns / 1000000;
    };
    unsigned penReports, penErrors;
    opd2404_pen_stats(&penReports, &penErrors);
    int n = snprintf(text,size," hid=%u hid_rc=%08x accepted=%u rejected=%u consumers=%x pointer=%u ptr_clients=%x ptr_reports=%u ptr_errors=%u ptr_down=%u ptr_up=%u touch_wakes=%u wake_releases=%u resets=%u asleep=%u wake_held=%u ptr_id=%d malformed=%u stationary_skips=%u frame_ms=%llu contact_ms=%llu down_ms=%llu up_ms=%llu pen_reports=%u pen_errors=%u",
        __atomic_load_n(&hidStage,__ATOMIC_ACQUIRE), static_cast<unsigned>(startResult),
        __atomic_load_n(&accepted,__ATOMIC_RELAXED), __atomic_load_n(&rejected,__ATOMIC_RELAXED),
        __atomic_load_n(&consumerClasses,__ATOMIC_RELAXED),
        __atomic_load_n(&pointerSource,__ATOMIC_ACQUIRE) ? 1u : 0u,
        __atomic_load_n(&pointerClasses,__ATOMIC_RELAXED), __atomic_load_n(&pointerAccepted,__ATOMIC_RELAXED),
        __atomic_load_n(&pointerErrors,__ATOMIC_RELAXED), __atomic_load_n(&pointerDowns,__ATOMIC_RELAXED),
        __atomic_load_n(&pointerUps,__ATOMIC_RELAXED), __atomic_load_n(&touchWakes,__ATOMIC_RELAXED),
        __atomic_load_n(&wakeReleases,__ATOMIC_RELAXED), __atomic_load_n(&touchResets,__ATOMIC_RELAXED),
        opd2404_gop_asleep() ? 1u : 0u, wakeContact ? 1u : 0u, pointerId,
        __atomic_load_n(&malformedFrames,__ATOMIC_RELAXED),
        __atomic_load_n(&stationaryFrames,__ATOMIC_RELAXED),
        uptimeMs(&lastValidFrame), uptimeMs(&lastContact), uptimeMs(&lastPointerDown), uptimeMs(&lastPointerUp), penReports, penErrors);
    return n > 0 && static_cast<size_t>(n) < size ? n : 0;
}
