// SPDX-License-Identifier: BSD-2-Clause-Patent
// Keep the absolute desktop pointer on its own Mouse-only IOHIDDevice so
// AppleUserHIDDrivers matches the Mouse/Pointer personality rather than the
// Keyboard/System-Control personality (DeviceUsage=128). System Wake Up lives
// on a separate PadSystemWake device.
class PadTouchPointer : public IOHIDDevice {
    OSDeclareDefaultStructors(PadTouchPointer)
    IOWorkLoop *loop = nullptr;
public:
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newProductString() const override { return OSString::withCString("OPD2404 panel pointer"); }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        static const uint8_t bytes[] = {
            0x05,0x01, 0x09,0x02, 0xa1,0x01, 0x85,0x01, // Mouse, report 1
            0x09,0x01, 0xa1,0x00,                       // Pointer
            0x05,0x09, 0x09,0x01, 0x15,0x00, 0x25,0x01,
            0x75,0x01, 0x95,0x01, 0x81,0x02,             // left button
            0x75,0x07, 0x81,0x03,                       // padding
            0x05,0x01, 0x09,0x30, 0x09,0x31, 0x15,0x00, 0x26,0xff,0x7f,
            0x75,0x10, 0x95,0x02, 0x81,0x02, 0xc0,0xc0  // absolute X and Y
        };
        *out = IOBufferMemoryDescriptor::withBytes(bytes, sizeof(bytes), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        loop = IOWorkLoop::workLoop();
        return loop && setProperty("Built-In", true) && setProperty("HIDDefaultBehavior", true)
            && IOHIDDevice::start(provider);
    }
    void free() override {
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }
    IOReturn send(const uint8_t *data, size_t length) {
        auto *report = IOBufferMemoryDescriptor::withBytes(data, length, kIODirectionNone);
        if (!report) return kIOReturnNoMemory;
        const IOReturn result = handleReport(report, kIOHIDReportTypeInput, 0);
        report->release();
        return result;
    }
};
OSDefineMetaClassAndStructors(PadTouchPointer, IOHIDDevice)

class PadSystemWake : public IOHIDDevice {
    OSDeclareDefaultStructors(PadSystemWake)
    IOWorkLoop *loop = nullptr;
    unsigned wakeSources = 0;
public:
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newProductString() const override { return OSString::withCString("OPD2404 system wake"); }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        static const uint8_t bytes[] = {
            0x05,0x01, 0x09,0x80, 0xa1,0x01, 0x85,0x01, // System Control, report 1
            0x09,0x83, 0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x01, 0x81,0x02,
            0x75,0x07, 0x81,0x03, 0xc0                  // System Wake Up
        };
        *out = IOBufferMemoryDescriptor::withBytes(bytes, sizeof(bytes), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        loop = IOWorkLoop::workLoop();
        return loop && setProperty("Built-In", true) && setProperty("HIDDefaultBehavior", true)
            && IOHIDDevice::start(provider);
    }
    void free() override {
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }
    IOReturn send(const uint8_t *data, size_t length) {
        auto *report = IOBufferMemoryDescriptor::withBytes(data, length, kIODirectionNone);
        if (!report) return kIOReturnNoMemory;
        const IOReturn result = handleReport(report, kIOHIDReportTypeInput, 0);
        report->release();
        return result;
    }
    IOReturn setWakeSource(unsigned bit, bool down) {
        return loop->runAction([](OSObject *owner, void *source, void *held, void *, void *) -> IOReturn {
            auto *device = static_cast<PadSystemWake *>(owner);
            const unsigned bit = static_cast<unsigned>(reinterpret_cast<uintptr_t>(source));
            const unsigned before = device->wakeSources;
            const unsigned after = held ? before | bit : before & ~bit;
            if (!!before != !!after) {
                const uint8_t report[] = {1, static_cast<uint8_t>(after != 0)};
                const IOReturn status = device->send(report, sizeof(report));
                if (status != kIOReturnSuccess) return status;
            }
            device->wakeSources = after;
            return kIOReturnSuccess;
        }, this, reinterpret_cast<void *>(static_cast<uintptr_t>(bit)), down ? this : nullptr);
    }
};
OSDefineMetaClassAndStructors(PadSystemWake, IOHIDDevice)

class PadVolumeKeys : public IOHIDDevice {
    OSDeclareDefaultStructors(PadVolumeKeys)
    IOWorkLoop *loop = nullptr;
    uint8_t activeMask = 0;
public:
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString("SPMI"); }
    OSString *newProductString() const override { return OSString::withCString("OPD2404 hardware buttons"); }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        static const uint8_t bytes[] = {
            0x05,0x0c, 0x09,0x01, 0xa1,0x01, 0x85,0x01, // Consumer Control, report 1
            0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x02,
            0x09,0xe9,                                  // Volume Increment (bit 0)
            0x09,0xea,                                  // Volume Decrement (bit 1)
            0x81,0x02,
            0x75,0x06, 0x95,0x01, 0x81,0x03, 0xc0       // padding
        };
        *out = IOBufferMemoryDescriptor::withBytes(bytes, sizeof(bytes), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        loop = IOWorkLoop::workLoop();
        return loop && setProperty("Built-In", true) && setProperty("HIDDefaultBehavior", true)
            && IOHIDDevice::start(provider);
    }
    void free() override {
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }
    IOReturn send(const uint8_t *data, size_t length) {
        auto *report = IOBufferMemoryDescriptor::withBytes(data, length, kIODirectionNone);
        if (!report) return kIOReturnNoMemory;
        const IOReturn result = handleReport(report, kIOHIDReportTypeInput, 0);
        report->release();
        return result;
    }
    IOReturn setButtons(uint8_t mask) {
        return loop->runAction([](OSObject *owner, void *bits, void *, void *, void *) -> IOReturn {
            auto *device = static_cast<PadVolumeKeys *>(owner);
            const uint8_t next = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(bits) & 3u);
            if (next == device->activeMask) return kIOReturnSuccess;
            const uint8_t report[] = {1, next};
            const IOReturn status = device->send(report, sizeof(report));
            if (status == kIOReturnSuccess) device->activeMask = next;
            return status;
        }, this, reinterpret_cast<void *>(static_cast<uintptr_t>(mask)), nullptr);
    }
};
OSDefineMetaClassAndStructors(PadVolumeKeys, IOHIDDevice)

// Board-integrated services retained for the lifetime of both polling threads.
static PadTouchPointer *panelPointer;
static PadSystemWake *systemWake;
static PadVolumeKeys *volumeKeys;
extern "C" IOService *opd2404_pointer_start(IOService *provider)
{
    auto *wake = new PadSystemWake;
    if (wake) {
        bool wakeAttached = wake->init() && wake->attach(provider);
        if (wakeAttached && wake->start(provider)) {
            __atomic_store_n(&systemWake, wake, __ATOMIC_RELEASE);
        } else {
            if (wakeAttached) wake->detach(provider);
            wake->release();
        }
    }
    auto *vol = new PadVolumeKeys;
    if (vol) {
        bool volAttached = vol->init() && vol->attach(provider);
        if (volAttached && vol->start(provider)) {
            __atomic_store_n(&volumeKeys, vol, __ATOMIC_RELEASE);
        } else {
            if (volAttached) vol->detach(provider);
            vol->release();
        }
    }
    auto *device = new PadTouchPointer;
    if (!device) return nullptr;
    bool attached = device->init() && device->attach(provider);
    if (attached && device->start(provider)) {
        __atomic_store_n(&panelPointer, device, __ATOMIC_RELEASE);
        return device;
    }
    if (attached) device->detach(provider);
    device->release();
    return nullptr;
}

extern "C" IOReturn opd2404_pointer_send(bool down, unsigned x, unsigned y)
{
    auto *device = __atomic_load_n(&panelPointer, __ATOMIC_ACQUIRE);
    const uint8_t report[] = {1, static_cast<uint8_t>(down),
        static_cast<uint8_t>(x), static_cast<uint8_t>(x >> 8),
        static_cast<uint8_t>(y), static_cast<uint8_t>(y >> 8)};
    return device ? device->send(report, sizeof(report)) : kIOReturnNotReady;
}

extern "C" IOReturn opd2404_wake_key_send(bool down)
{
    auto *device = __atomic_load_n(&systemWake, __ATOMIC_ACQUIRE);
    return device ? device->setWakeSource(1u, down) : kIOReturnNotReady;
}

extern "C" IOReturn opd2404_touch_wake_send(bool down)
{
    auto *device = __atomic_load_n(&systemWake, __ATOMIC_ACQUIRE);
    return device ? device->setWakeSource(2u, down) : kIOReturnNotReady;
}

extern "C" IOReturn opd2404_volume_keys_send(bool volUp, bool volDown)
{
    auto *device = __atomic_load_n(&volumeKeys, __ATOMIC_ACQUIRE);
    const uint8_t mask = (volUp ? 1u : 0u) | (volDown ? 2u : 0u);
    return device ? device->setButtons(mask) : kIOReturnNotReady;
}
