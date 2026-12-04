// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "OriginalWatchdogABI.h"
#include "PadGunyahWatchdog.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeysPrivate.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void pad_watchdog_static_init(void) __asm__("__GLOBAL__sub_I_PadWatchdog.cpp");
int opd2404_watchdog_service_state;
int opd2404_watchdog_boot_stage = -1;
}

class PadWatchdog final : public IOWatchdog {
    OSDeclareDefaultStructors(PadWatchdog)

    uint64_t diagnosticDeadline = 0;

public:
    bool start(IOService *provider) override
    {
        const uint64_t frequency = PadGunyahWatchdog::frequency();
        if (!frequency || frequency > UINT32_MAX || !PadGunyahWatchdog::enabled())
            return false;
        // watchdogd locates the board's boot-stage recorder by this registry ABI.
        if (!setProperty("IOPMUPrimary", 1ULL, 32))
            return false;
        diagnosticDeadline = PadGunyahWatchdog::counter() + PadGunyahWatchdog::diagnosticWindowSeconds() * frequency;
        return IOWatchdog::start(provider, 0, 0);
    }

    IOReturn setProperties(OSObject *properties) override
    {
        auto *dictionary = OSDynamicCast(OSDictionary, properties);
        if (!dictionary || dictionary->getCount() != 1)
            return kIOReturnUnsupported;
        auto *stage = OSDynamicCast(OSNumber, dictionary->getObject("IOPMUBootStage"));
        if (!stage || stage->unsigned64BitValue() > UINT8_MAX)
            return kIOReturnBadArgument;
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator))
            return kIOReturnNotPrivileged;
        const unsigned value = stage->unsigned32BitValue();
        if (!setProperty("IOPMUBootStage", value, 32))
            return kIOReturnNoMemory;
        __atomic_store_n(&opd2404_watchdog_boot_stage, static_cast<int>(value), __ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }

    void enableWatchdog() override
    {
        if (PadGunyahWatchdog::counter() >= diagnosticDeadline)
            return;
        if (!PadGunyahWatchdog::enabled()) {
            // The verified vendor range is configured before enabling.
            if (PadGunyahWatchdog::call(0x86000008, 28000, 32000) ||
                PadGunyahWatchdog::call(0x86000005, 3)) {
                IOLog("OPD2404 IOWatchdog: enable failed\n");
                return;
            }
        }
        if (!PadGunyahWatchdog::refresh())
            IOLog("OPD2404 IOWatchdog: initial refresh failed\n");
    }

    void disableWatchdog() override
    {
        if (PadGunyahWatchdog::enabled() && PadGunyahWatchdog::call(0x86000005, 2))
            IOLog("OPD2404 IOWatchdog: disable failed\n");
    }

    void extendWatchdog() override
    {
        if (PadGunyahWatchdog::counter() < diagnosticDeadline && !PadGunyahWatchdog::refresh())
            IOLog("OPD2404 IOWatchdog: refresh failed\n");
    }
};

OSDefineMetaClassWithInit(PadWatchdog, IOWatchdog, )
OSMetaClassConstructorInit(PadWatchdog, IOWatchdog, )
OSDefineBasicStructors(PadWatchdog, IOWatchdog)
void *PadWatchdog::operator new(size_t bytes) { return OSObject::operator new(bytes); }
void PadWatchdog::operator delete(void *p, size_t bytes) { OSObject::operator delete(p, bytes); }

static int
publishWatchdog()
{
    if (!PadGunyahWatchdog::enabled())
        return -1;
    if (OSKextLoadKextWithIdentifier("com.apple.driver.AppleARMWatchdogTimer"))
        return -2;
    const OSSymbol *name = OSSymbol::withCString("IOWatchdog");
    const OSMetaClass *original = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (original != &IOWatchdog::gMetaClass || original->getClassSize() != sizeof(IOWatchdog))
        return -3;

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle)
        return -4;
    pad_watchdog_static_init();
    if (OSMetaClass::postModLoad(handle))
        return -5;

    IOService *parent = IOService::getResourceService();
    auto *watchdog = new PadWatchdog;
    if (!watchdog || !parent || !watchdog->init() || !watchdog->attach(parent)) {
        OSSafeReleaseNULL(watchdog);
        return -6;
    }
    if (!watchdog->start(parent)) {
        watchdog->detach(parent);
        watchdog->release();
        return -7;
    }
    return 1;
}

static void
watchdogWorker(void *, wait_result_t)
{
    const int result = publishWatchdog();
    __atomic_store_n(&opd2404_watchdog_service_state, result, __ATOMIC_RELEASE);
    IOLog("OPD2404 IOWatchdog: service result %d\n", result);
    thread_terminate(current_thread());
}

extern "C" void opd2404_start_watchdog_service()
{
    if (!PadGunyahWatchdog::diagnosticWindowSeconds())
        return;
    if (PadGunyahWatchdog::desktopKeepaliveRequested()) {
        // Use IOKit's own bounded retry policy while the registry starts.
        auto *root = IOService::getServiceRoot();
        if (root && !root->getProperty(kIOServiceBusyTimeoutExtensionsKey) &&
            root->setProperty(kIOServiceBusyTimeoutExtensionsKey, 4ULL, 32)) {
            IOLog("OPD2404 IOKit: enabled four registry startup wait periods\n");
        }
    }
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(watchdogWorker, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
}
