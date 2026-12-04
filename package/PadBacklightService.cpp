// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 panel brightness for CoreBrightness (macOS 27.3): publishes the dual KTZ8866 backlights as AppleARMBacklight, the class
// AppleARMPlatform registered without a device on this board. CoreBrightness finds the service by backlight-control and drives it with
// brightness-nits (signed 16.16) or brightness + FadePeriod; the level is written through package/PadBacklight.cpp, which owns the two
// GENI I2C engines on QUP1 SE6/SE2. The service is started from the display probe and only publishes after a level read answers, so a
// panel the boot loader has not powered yet is retried rather than reported with an invented level.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
#include <mach/kmod.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "PadBacklightRange.h"

extern "C" {
int opd2404_backlight_get_level(int32_t *);
int opd2404_backlight_set_level(uint32_t);
uint32_t opd2404_backlight_step_target(uint32_t, int32_t);
extern kmod_info_t g_kernel_kmod_info;
// [0] stage (1 thread, 2 class registered, 3 published, 4 published as AppleARMBacklight, negative: the step that failed),
// [1] CoreBrightness requests, [2] level writes, [3] last level set, [4] fades, [5] will-sleep notifications,
// [6] has-powered-on notifications, [7] failures.
volatile int32_t opd2404_backlight_service_stats[8];
}
extern "C" void opd2404_backlight_service_static_init(void) __asm__("__GLOBAL__sub_I_PadBacklightService.cpp");

namespace {
using PadBacklightRange::clampVisible;
using PadBacklightRange::kMinVisibleLevel;
using PadBacklightRange::kMaxLevel;
constexpr uint32_t kMinNits = 2, kMidNits = 140, kMaxNits = 500;
constexpr uint32_t kLevelRange = kMaxLevel - kMinVisibleLevel;
constexpr uint32_t kFadeStepMs = 16;

struct BrightnessRequest {
    uint64_t sequence;
    uint32_t level;
    uint32_t fadeMs;
};
IOLock *gControlLock;
BrightnessRequest gRequest;
volatile uint32_t gReady;
volatile uint32_t gImpersonating;
const OSMetaClass *volatile gAppleClass;
bool gAsleep;
uint64_t gRestoreAt;

#if !__has_feature(ptrauth_calls)
// vtable slot 7 (getMetaClass) on arm64: the copied entry answers the AppleARMBacklight metaclass.
const OSMetaClass *appleMetaClassAnswer(const OSMetaClassBase *) { return gAppleClass; }
#endif

uint64_t now() { return mach_absolute_time(); }
uint64_t after(uint32_t ms) {
    uint64_t delta = 0;
    nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC, &delta);
    return now() + delta;
}

void bump(unsigned index) {
    __atomic_add_fetch(&opd2404_backlight_service_stats[index], 1, __ATOMIC_RELAXED);
}

void queueLevelLocked(uint32_t level, uint32_t fadeMs) {
    gRequest = {gRequest.sequence + 1, clampVisible(level), fadeMs};
    bump(1);
    IOLockWakeup(gControlLock, &gRequest, true);
}

// Map the advertised luminance interval onto the usable hardware range.
uint32_t levelForNits(int32_t fixed) {
    constexpr int32_t minimum = kMinNits << 16, maximum = kMaxNits << 16;
    if (fixed <= minimum) return kMinVisibleLevel;
    if (fixed >= maximum) return kMaxLevel;
    constexpr uint64_t span = maximum - minimum;
    return kMinVisibleLevel + (uint64_t(fixed - minimum) * kLevelRange + span / 2) / span;
}

uint32_t milliNitsForLevel(uint32_t level) {
    const uint32_t offset = level - kMinVisibleLevel;
    return kMinNits * 1000 + uint64_t(offset) * (kMaxNits - kMinNits) * 1000 / kLevelRange;
}
}  // namespace

class PadBacklightService : public IOService {
    OSDeclareDefaultStructors(PadBacklightService)
public:
    IOReturn setProperties(OSObject *properties) override;
    bool publishFirst(uint32_t level);
    void publishLevel(uint32_t value);
private:
    void publishCalibration();
};

#if __has_feature(ptrauth_calls)
// OSDefineMetaClassAndStructors(PadBacklightService, IOService) with getMetaClass answering the AppleARMBacklight metaclass once
// publishFirst() has impersonated it. arm64e: a copied vtable would not authenticate, so only the metaclass answer is redirected.
PadBacklightService::MetaClass PadBacklightService::gMetaClass;
const OSMetaClass * const PadBacklightService::metaClass = &PadBacklightService::gMetaClass;
const OSMetaClass * const PadBacklightService::superClass = &IOService::gMetaClass;
PadBacklightService::PadBacklightService(const OSMetaClass *meta) : IOService(meta) {}
PadBacklightService::~PadBacklightService() {}
const OSMetaClass *PadBacklightService::getMetaClass() const {
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(PadBacklightService, IOService, )
OSDefineDefaultStructors(PadBacklightService, IOService)
#else
OSDefineMetaClassAndStructors(PadBacklightService, IOService)
#endif

void PadBacklightService::publishLevel(uint32_t value) {
    // While the panel is dark, the control still describes a valid bright-state setting.
    value = clampVisible(value);
    OSDictionary *brightness = OSDictionary::withCapacity(3), *milliNits = OSDictionary::withCapacity(3);
    OSDictionary *parameters = OSDictionary::withCapacity(2);
    OSNumber *min = OSNumber::withNumber(kMinVisibleLevel, 32), *max = OSNumber::withNumber(kMaxLevel, 32);
    OSNumber *current = OSNumber::withNumber(value, 32);
    OSNumber *minMilli = OSNumber::withNumber(kMinNits * 1000ULL, 32), *maxMilli = OSNumber::withNumber(kMaxNits * 1000ULL, 32);
    OSNumber *currentMilli = OSNumber::withNumber(milliNitsForLevel(value), 32);
    if (brightness && milliNits && parameters && min && max && current && minMilli && maxMilli && currentMilli) {
        brightness->setObject("min", min);
        brightness->setObject("max", max);
        brightness->setObject("value", current);
        milliNits->setObject("min", minMilli);
        milliNits->setObject("max", maxMilli);
        milliNits->setObject("value", currentMilli);
        parameters->setObject("brightness", brightness);
        // BrightnessControl on macOS 27 reads the nits range and current nits from here.
        parameters->setObject("BrightnessMilliNits", milliNits);
        setProperty("IODisplayParameters", parameters);
    }
    OSSafeReleaseNULL(min); OSSafeReleaseNULL(max); OSSafeReleaseNULL(current);
    OSSafeReleaseNULL(minMilli); OSSafeReleaseNULL(maxMilli); OSSafeReleaseNULL(currentMilli);
    OSSafeReleaseNULL(brightness); OSSafeReleaseNULL(milliNits); OSSafeReleaseNULL(parameters);
}

// CoreBrightness's Display.m fails without a marketing table (equally spaced slider samples, signed 16.16 nits) and, before it loads
// that table, without calibration parameters. Both describe the same range as BrightnessMilliNits. BrightnessControl reads the product
// luminances from their own properties, not from the calibration dictionary: at zero the table rescales to infinity.
void PadBacklightService::publishCalibration() {
    const int32_t table[] = {(int32_t)(kMinNits << 16), (int32_t)(kMidNits << 16), (int32_t)(kMaxNits << 16)};
    if (OSData *marketing = OSData::withBytes(table, sizeof table)) {
        setProperty("backlight-marketing-table", marketing);
        marketing->release();
    }
    // LmaxProduct is read as 4 bytes of 16.16. LmidProduct and LminProduct take a number as it is.
    if (OSData *value = OSData::withBytes(&table[2], sizeof table[2])) {
        setProperty("LmaxProduct", value);
        value->release();
    }
    const struct { const char *key; uint32_t nits; } products[] = {{"LminProduct", kMinNits}, {"LmidProduct", kMidNits}};
    for (const auto &product : products) {
        if (OSNumber *value = OSNumber::withNumber(product.nits, 32)) {
            setProperty(product.key, value);
            value->release();
        }
    }
    OSDictionary *calibration = OSDictionary::withCapacity(6);
    if (!calibration) return;
    const struct { const char *key; uint32_t nits; } fields[] = {
        {"lMinProduct", kMinNits}, {"lMidProduct", kMidNits}, {"lMaxProduct", kMaxNits},
        {"lMinPanel", kMinNits}, {"lMidPanel", kMidNits}, {"lMaxPanel", kMaxNits}};
    for (const auto &field : fields) {
        if (OSNumber *number = OSNumber::withNumber((uint64_t)field.nits << 16, 32)) {
            calibration->setObject(field.key, number);
            number->release();
        }
    }
    setProperty("backlight-calibration-parameters", calibration);
    calibration->release();
}

bool PadBacklightService::publishFirst(uint32_t level) {
    const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
    const OSMetaClass *apple = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    gAppleClass = apple;
    uint32_t control = 1;
    PE_parse_boot_argn("backlight-control", &control, sizeof control);
    const bool impersonated = control == 1 && apple;
#if __has_feature(ptrauth_calls)
    if (impersonated) __atomic_store_n(&gImpersonating, 1u, __ATOMIC_RELEASE);
#else
    // arm64: the vtable is copied and getMetaClass (slot 7) answers the AppleARMBacklight metaclass. No loaded kext looks this class
    // up, and the service is never freed.
    if (impersonated) {
        enum { kSlots = 320, kGetMetaClass = 7 };
        uintptr_t *copy = static_cast<uintptr_t *>(IOMalloc(kSlots * sizeof(uintptr_t)));
        if (copy) {
            memcpy(copy, *reinterpret_cast<uintptr_t **>(this), kSlots * sizeof(uintptr_t));
            copy[kGetMetaClass] = reinterpret_cast<uintptr_t>(&appleMetaClassAnswer);
            __asm__ volatile("dmb ish" ::: "memory");
            *reinterpret_cast<uintptr_t **>(this) = copy;
        }
    }
#endif
    if (impersonated) {
        setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
        setProperty("backlight-control", true);
        // macOS BrightnessControl refuses direct AppleARMBacklight writes without this 1-byte property.
        const uint8_t force = 1;
        if (OSData *data = OSData::withBytes(&force, sizeof force)) {
            setProperty("force-brightness-control", data);
            data->release();
        }
    }
    publishCalibration();
    publishLevel(level);
    registerService();
    __atomic_store_n(&opd2404_backlight_service_stats[0], impersonated ? 4 : 3, __ATOMIC_RELAXED);
    return impersonated;
}

// A request on the caller's thread: keep the newest, hand it to the worker, never wait for a transfer.
IOReturn PadBacklightService::setProperties(OSObject *properties) {
    OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
    if (!dictionary) return kIOReturnBadArgument;
    uint32_t goal;
    uint32_t milliseconds = 0;
    if (OSNumber *nits = OSDynamicCast(OSNumber, dictionary->getObject("brightness-nits"))) {
        goal = levelForNits((int32_t)nits->unsigned32BitValue());
    } else if (OSNumber *brightness = OSDynamicCast(OSNumber, dictionary->getObject("brightness"))) {
        OSNumber *fadePeriod = OSDynamicCast(OSNumber, dictionary->getObject("FadePeriod"));
        const int32_t requested = (int32_t)brightness->unsigned32BitValue();
        goal = requested < 0 ? 0 : (uint32_t)requested > kMaxLevel ? kMaxLevel : (uint32_t)requested;
        milliseconds = fadePeriod ? uint32_t(((uint64_t)fadePeriod->unsigned32BitValue() * 1000) >> 16) : 0;
        if (milliseconds > 5000) milliseconds = 5000;
    } else {
        return kIOReturnSuccess;
    }
    IOLockLock(gControlLock);
    queueLevelLocked(goal, milliseconds);
    IOLockUnlock(gControlLock);
    return kIOReturnSuccess;
}

extern "C" bool opd2404_backlight_service_step(int32_t direction) {
    if (!__atomic_load_n(&gReady, __ATOMIC_ACQUIRE)) return false;
    IOLockLock(gControlLock);
    queueLevelLocked(opd2404_backlight_step_target(gRequest.level, direction), 0);
    IOLockUnlock(gControlLock);
    return true;
}

namespace {
// The system sleeps: the panel goes dark through the display's own power path; the service only stops writing a level.
IOReturn sleepWake(void *, void *, UInt32 message, IOService *, void *, vm_size_t) {
    IOLockLock(gControlLock);
    if (message == kIOMessageSystemWillSleep) {
        bump(5);
        gAsleep = true;
        gRestoreAt = 0;
    } else if (message == kIOMessageSystemWillNotSleep && gAsleep) {
        gAsleep = false;
        IOLockWakeup(gControlLock, &gRequest, true);
    } else if (message == kIOMessageSystemHasPoweredOn) {
        bump(6);
        gAsleep = false;
        gRestoreAt = after(300);
        IOLockWakeup(gControlLock, &gRequest, true);
    }
    IOLockUnlock(gControlLock);
    return kIOReturnSuccess;
}

void serviceThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "pad-backlight");
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { __atomic_store_n(&opd2404_backlight_service_stats[0], -1, __ATOMIC_RELAXED); return; }
    opd2404_backlight_service_static_init();
    if (OSMetaClass::postModLoad(handle)) { __atomic_store_n(&opd2404_backlight_service_stats[0], -2, __ATOMIC_RELAXED); return; }
    __atomic_store_n(&opd2404_backlight_service_stats[0], 2, __ATOMIC_RELAXED);
    PadBacklightService *service = OSTypeAlloc(PadBacklightService);
    IOService *platform = IOService::getPlatform();
    gControlLock = IOLockAlloc();
    const bool attached = service && platform && gControlLock && service->init() && service->attach(platform);
    if (!attached || !service->start(platform)) {
        if (attached) service->detach(platform);
        OSSafeReleaseNULL(service);
        if (gControlLock) IOLockFree(gControlLock);
        gControlLock = nullptr;
        __atomic_store_n(&opd2404_backlight_service_stats[0], -3, __ATOMIC_RELAXED);
        return;
    }
    int32_t read = 0;
    while (opd2404_backlight_get_level(&read) != 0) {
        bump(7);
        IOSleep(200);
    }
    uint32_t level = read > 0 ? uint32_t(read) : 0;
    __atomic_store_n(&opd2404_backlight_service_stats[3], int32_t(level), __ATOMIC_RELAXED);
    IOLockLock(gControlLock);
    if (!gRequest.sequence) {
        // Recover a level left below the visible range by a previous boot.
        if (level < kMinVisibleLevel) gRequest = {1, kMinVisibleLevel, 0};
        else gRequest.level = level;
    }
    __atomic_store_n(&gReady, 1u, __ATOMIC_RELEASE);
    IOLockUnlock(gControlLock);
    service->publishFirst(level);

    uint64_t handled = 0, fadeStart = 0, fadePeriod = 0, nextWrite = 0;
    uint32_t fadeFrom = level, fadeTo = level;
    uint64_t registerAt = now();
    bool restorePending = false;
    for (;;) {
        if (registerAt && now() >= registerAt) {
            const bool registered = IOService::getPMRootDomain() && registerSleepWakeInterest(&sleepWake, nullptr, nullptr);
            registerAt = registered ? 0 : after(250);
        }

        IOLockLock(gControlLock);
        // On wake, wait for the display power path before restoring even an unchanged level.
        const uint64_t t = now();
        const bool restoring = gRestoreAt && t >= gRestoreAt;
        const bool ready = !gAsleep && (!gRestoreAt || restoring);
        if (!ready || (!restoring && handled == gRequest.sequence && (!nextWrite || t < nextWrite))) {
            uint64_t deadline = gAsleep ? 0 : gRestoreAt ? gRestoreAt : nextWrite;
            if (registerAt && (!deadline || registerAt < deadline)) deadline = registerAt;
            if (deadline) IOLockSleepDeadline(gControlLock, &gRequest, deadline, THREAD_UNINT);
            else IOLockSleep(gControlLock, &gRequest, THREAD_UNINT);
            IOLockUnlock(gControlLock);
            continue;
        }
        const BrightnessRequest request = gRequest;
        if (restoring) gRestoreAt = 0;
        IOLockUnlock(gControlLock);

        if (request.sequence != handled) {
            handled = request.sequence;
            fadeFrom = level;
            fadeTo = request.level;
            fadeStart = t;
            nanoseconds_to_absolutetime((uint64_t)request.fadeMs * NSEC_PER_MSEC, &fadePeriod);
            if (fadePeriod) bump(4);
        }
        restorePending |= restoring;
        const uint64_t elapsed = t - fadeStart;
        const bool fading = !restorePending && fadeFrom != fadeTo && elapsed < fadePeriod;
        uint32_t next = fadeTo;
        if (fading) {
            next = uint32_t(int64_t(fadeFrom) + (int64_t(fadeTo) - fadeFrom) * int64_t(elapsed) / int64_t(fadePeriod));
        }
        next = clampVisible(next);
        nextWrite = fading ? after(kFadeStepMs) : 0;
        if (restorePending || next != level) {
            if (opd2404_backlight_set_level(next) != 0) {
                bump(7);
                nextWrite = after(100);
                continue;
            }
            level = next;
            restorePending = false;
            bump(2);
            __atomic_store_n(&opd2404_backlight_service_stats[3], int32_t(level), __ATOMIC_RELAXED);
        }
        if (!fading) service->publishLevel(level);
    }
}
}  // namespace

// Called from the display probe once the framebuffer started. The ADT default keeps the service out of images that do not ask for it.
extern "C" void opd2404_backlight_service_start(void) {
    unsigned enabled = 0;
    if (!PE_get_default("opd2404-backlight-service", &enabled, sizeof enabled) || enabled != 1) return;
    int32_t idle = 0;
    if (!__atomic_compare_exchange_n(&opd2404_backlight_service_stats[0], &idle, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(serviceThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else __atomic_store_n(&opd2404_backlight_service_stats[0], -4, __ATOMIC_RELAXED);
}

extern "C" unsigned opd2404_backlight_service_report(char *out, size_t room) {
    if (!out || !room) return 0;
    int32_t stats[8];
    for (unsigned i = 0; i < sizeof(stats) / sizeof(stats[0]); ++i)
        stats[i] = __atomic_load_n(&opd2404_backlight_service_stats[i], __ATOMIC_RELAXED);
    const int n = snprintf(out, room,
        "OPD2404 backlight-ui: stage=%d req=%d writes=%d level=%d fades=%d sleep=%d wake=%d failures=%d\n",
        stats[0], stats[1], stats[2], stats[3], stats[4], stats[5], stats[6], stats[7]);
    return n > 0 && (size_t)n < room ? (unsigned)n : 0;
}
