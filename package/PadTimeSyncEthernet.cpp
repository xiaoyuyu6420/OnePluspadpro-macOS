// SPDX-License-Identifier: BSD-2-Clause-Patent
// Use the project's macOS Ethernet lifecycle to give the local Mach clock
// a stable identity before the board's physical radio has a transport.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#pragma clang diagnostic pop

extern kmod_info_t g_kernel_kmod_info;
extern "C" void pad_timesync_static_init(void) __asm__("__GLOBAL__sub_I_PadTimeSyncEthernet.cpp");
extern "C" {
int opd2404_timesync_interface_state;
}

class PadTimeSyncEthernet final : public IOEthernetController {
    OSDeclareDefaultStructors(PadTimeSyncEthernet)

    IOEthernetInterface *interface = nullptr;
    IOEthernetAddress address{};

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }

    IOReturn getHardwareAddress(IOEthernetAddress *out) override
    {
        if (!out)
            return kIOReturnBadArgument;
        *out = address;
        return kIOReturnSuccess;
    }

    IOReturn enable(IONetworkInterface *) override { return kIOReturnSuccess; }
    IOReturn disable(IONetworkInterface *) override { return kIOReturnSuccess; }
    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }

    UInt32 outputPacket(mbuf_t packet, void *) override
    {
        freePacket(packet);
        return kIOReturnOutputDropped;
    }
};

OSDefineMetaClassAndStructors(PadTimeSyncEthernet, IOEthernetController)

static bool
makeLocalAddress(IOEthernetAddress &address)
{
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSObject *property = chosen ? chosen->copyProperty("unique-chip-id") : nullptr;
    auto *id = OSDynamicCast(OSData, property);
    uint64_t seed = 0;
    if (id && id->getLength() == sizeof(seed))
        memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
    OSSafeReleaseNULL(property);
    OSSafeReleaseNULL(chosen);
    if (!seed)
        return false;

    uint64_t hash = 0xcbf29ce484222325ULL;
    for (unsigned i = 0; i < sizeof(seed); ++i)
        hash = (hash ^ ((seed >> (8 * i)) & 0xff)) * 0x100000001b3ULL;
    for (unsigned i = 0; i < sizeof(address.bytes); ++i)
        address.bytes[i] = static_cast<uint8_t>(hash >> (8 * i));
    address.bytes[0] = (address.bytes[0] & 0xfe) | 0x02;
    return true;
}

bool PadTimeSyncEthernet::start(IOService *provider)
{
    if (!makeLocalAddress(address) || !IOEthernetController::start(provider))
        return false;

    auto *media = OSDictionary::withCapacity(1);
    auto *offline = IONetworkMedium::medium(kIOMediumEthernetNone, 0);
    const bool ready = media && offline && IONetworkMedium::addMedium(media, offline) &&
        publishMediumDictionary(media) && setProperty("IOBuiltin", true) &&
        setLinkStatus(kIONetworkLinkValid, nullptr);
    OSSafeReleaseNULL(offline);
    OSSafeReleaseNULL(media);
    if (ready && attachInterface(reinterpret_cast<IONetworkInterface **>(&interface), true))
        return true;

    stop(provider);
    return false;
}

void PadTimeSyncEthernet::stop(IOService *provider)
{
    if (interface) {
        detachInterface(interface);
        OSSafeReleaseNULL(interface);
    }
    IOEthernetController::stop(provider);
}

static int
publishTimeSyncInterface()
{
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError)
        return -1;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle)
        return -2;
    pad_timesync_static_init();
    if (OSMetaClass::postModLoad(handle))
        return -3;

    IOService *parent = IOService::getResourceService();
    auto *controller = OSTypeAlloc(PadTimeSyncEthernet);
    if (!controller || !parent || !controller->init(nullptr) || !controller->attach(parent)) {
        OSSafeReleaseNULL(controller);
        return -4;
    }
    if (!controller->start(parent)) {
        controller->detach(parent);
        controller->release();
        return -5;
    }
    controller->registerService();
    controller->release();
    return 1;
}

static void
timeSyncWorker(void *, wait_result_t)
{
    const int status = publishTimeSyncInterface();
    __atomic_store_n(&opd2404_timesync_interface_state, status, __ATOMIC_RELEASE);
    IOLog("OPD2404 TimeSync interface: status %d, carrier down\n", status);
    thread_terminate(current_thread());
}

extern "C" void opd2404_timesync_interface_probe()
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("opd2404-desktop-window", &enabled, sizeof(enabled)) || enabled != 1)
        return;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(timeSyncWorker, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
}
