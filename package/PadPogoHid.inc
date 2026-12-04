// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLocks.h>
#include <mach/mach_time.h>
#include <sys/errno.h>
#include "PadCoverProtocol.h"
extern "C" IOReturn opd2404_pogo_uart_write(void *, void *, const uint8_t *, unsigned);
extern "C" void opd2404_pogo_wireless_pad_update(IOService *, const uint8_t *, size_t);
extern "C" int opd2404_backlight_step(int) __attribute__((weak_import));
extern "C" void opd2404_cpufreq_note_input(uint64_t) __attribute__((weak_import));
// The Tinno MCU sends eight-byte boot-keyboard reports on command 1, consumer
// media keys on command 2, 5-finger trackpad coordinates on command 3, and
// cover battery telemetry on general-command 0x3b sub-commands 0x08/0x09/0x0e.
// Keyboard, media keys and cover battery stay on PadPogoKeyboard (0x22d9:0x3869)
// while the integrated trackpad attaches as a dedicated PadPogoTrackpadHid
// (0x05ac:0x0002) matching Apple's prelinked AppleMultitouchTrackpadHIDEventDriver
// ("Trackpad HID Bridge - MT") for native macOS Trackpad settings & gestures.

class PadPogoTrackpadHid : public IOHIDDevice {
    OSDeclareDefaultStructors(PadPogoTrackpadHid)
    IOWorkLoop *loop = nullptr;
    IOLock *featureLock = nullptr;
    uint8_t queriedReportId = 0;
    uint8_t mtEnabled = 0;
    uint32_t unknownQueries = 0;
    uint8_t unknownIds[8]{};
public:
    // OPD2404 physical trackpad surface: 2764 / 23 = 120.17 mm, 1630 / 23 = 70.87 mm.
    static constexpr uint32_t kSurfaceWidth  = 12017; // 0x2EF1 (0.01 mm)
    static constexpr uint32_t kSurfaceHeight =  7087; // 0x1BAF (0.01 mm)

    bool isMtEnabled() const {
        return __atomic_load_n(&mtEnabled, __ATOMIC_ACQUIRE) != 0;
    }
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Apple Inc."); }
    OSString *newProductString() const override { return OSString::withCString("OnePlus Pad Pro Trackpad"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x05ac, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x0002, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x02000002, 32); }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        // Standard Apple Trackpad HID Bridge descriptor:
        //  - Mouse (0x01/0x02) Report ID 0x02 (8-byte mouse prefix or 12+9*N MT2 wrapper)
        //  - Digitizer / Touch Pad (0x0d/0x05) Report ID 0x3f
        //  - Vendor Multitouch (0xff00/0x0c) Report ID 0x44 (sets MaxInputReportSize = 1388)
        // Single IOHIDInterface (MultipleInterfaceEnabled=false) with primary Mouse usage
        // matches AppleTopCaseHIDEventDriver's "Trackpad HID Bridge - MT" personality.
        static const uint8_t descriptor[] = {
            0x05,0x01, 0x09,0x02, 0xa1,0x01, 0x09,0x01, 0xa1,0x00, 0x05,0x09,
            0x19,0x01, 0x29,0x03, 0x15,0x00, 0x25,0x01, 0x85,0x02, 0x95,0x03,
            0x75,0x01, 0x81,0x02, 0x95,0x01, 0x75,0x05, 0x81,0x01, 0x05,0x01,
            0x09,0x30, 0x09,0x31, 0x15,0x81, 0x25,0x7f, 0x75,0x08, 0x95,0x02,
            0x81,0x06, 0x95,0x04, 0x75,0x08, 0x81,0x01, 0xc0, 0xc0,
            0x05,0x0d, 0x09,0x05, 0xa1,0x01, 0x06,0x00, 0xff, 0x09,0x0c, 0x15,
            0x00,0x26, 0xff,0x00, 0x75,0x08, 0x95,0x10, 0x85,0x3f, 0x81,0x22, 0xc0,
            0x06,0x00, 0xff,0x09, 0x0c,0xa1, 0x01,0x06, 0x00,0xff, 0x09,0x0c,
            0x15,0x00, 0x26,0xff, 0x00,0x85,0x31, 0x75,0x08,0x96,0x6b,0x05, 0x81,0x00,
            0x09,0x0c, 0x85, 0x44,0x75, 0x08,0x96, 0x6b,0x05,
            0x81,0x00, 0xc0
        };
        *out = IOBufferMemoryDescriptor::withBytes(descriptor, sizeof(descriptor), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    static IOReturn writeFeature(IOMemoryDescriptor *report, const uint8_t *bytes, size_t len) {
        if (!report) return kIOReturnBadArgument;
        const size_t cap = report->getLength();
        const size_t n = cap < len ? cap : len;
        return report->writeBytes(0, bytes, n) == n ? kIOReturnSuccess : kIOReturnNoSpace;
    }

    // OPD2404's Pogo trackpad is an integrated mechanical clickpad (dome switch,
    // no Force Touch strain gauge or Taptic actuator). Patch the matched driver's
    // DefaultMultitouchProperties before buildMTDevice() creates AppleMultitouchDevice
    // to match Apple's native mechanical-clickpad profile (Mac17,5).
    static void tuneMechanicalClickpad(IORegistryEntry *node, unsigned depth) {
        if (!node || !depth) return;
        OSIterator *it = node->getChildIterator(gIOServicePlane);
        if (!it) return;
        while (OSObject *child = it->getNextObject()) {
            auto *entry = OSDynamicCast(IORegistryEntry, child);
            if (!entry) continue;
            if (entry->metaCast("AppleMultitouchTrackpadHIDEventDriver")) {
                entry->setProperty("TrackpadEmbedded", true);
                if (auto *cur = OSDynamicCast(OSDictionary, entry->getProperty("DefaultMultitouchProperties"))) {
                    if (auto *copy = OSDictionary::withDictionary(cur)) {
                        copy->setObject("ForceSupported", kOSBooleanFalse);
                        copy->setObject("ActuationSupported", kOSBooleanFalse);
                        copy->setObject("GesturesBlockDeviceClicks", kOSBooleanTrue);
                        copy->setObject("MT Built-In", kOSBooleanTrue);
                        entry->setProperty("DefaultMultitouchProperties", copy);
                        copy->release();
                    }
                }
            } else if (entry->metaCast("AppleMultitouchDevice")) {
                entry->setProperty("ForceSupported", false);
                entry->setProperty("ActuationSupported", false);
                entry->setProperty("GesturesBlockDeviceClicks", true);
                entry->setProperty("MT Built-In", true);
            }
            tuneMechanicalClickpad(entry, depth - 1);
        }
        it->release();
    }

    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (type != kIOHIDReportTypeFeature || !report) return kIOReturnUnsupported;
        const uint8_t id = static_cast<uint8_t>(options & 0xffu);
        static const uint8_t rD1[] = {0xD1, 0x81};
        static const uint8_t rD3[] = {
            0xD3, 0x01, 0x16, 0x1E, 0x03, 0x95, 0x00, 0x14, 0x1E, 0x62, 0x05, 0x00, 0x00
        };
        static const uint8_t rD0[] = {
            0xD0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1E, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0E, 0x02, 0x00
        };
        static const uint8_t rA1[] = {0xA1, 0x00, 0x00, 0x05, 0x00, 0xFC, 0x01};
        static const uint8_t rD9[] = {
            0xD9,
            uint8_t(kSurfaceWidth & 0xFFu), uint8_t((kSurfaceWidth >> 8) & 0xFFu), 0x00, 0x00,
            uint8_t(kSurfaceHeight & 0xFFu), uint8_t((kSurfaceHeight >> 8) & 0xFFu), 0x00, 0x00,
            0x44, 0xE3, 0x52, 0xFF, 0xBD, 0x1E, 0xE4, 0x26
        };
        static const uint8_t r7F[] = {0x7F, 0x00, 0x00, 0x00, 0x00};
        static const uint8_t rC8[] = {0xC8, 0x08};
        static const uint8_t rDB[] = {
            0xDB, 0x01,
            0x02, 0x00, 0xD1, 0x81,
            0x0D, 0x00, 0xD3, 0x01, 0x16, 0x1E, 0x03, 0x95, 0x00, 0x14, 0x1E, 0x62, 0x05, 0x00, 0x00,
            0x10, 0x00, 0xD0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1E, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0E, 0x02, 0x00,
            0x07, 0x00, 0xA1, 0x00, 0x00, 0x05, 0x00, 0xFC, 0x01,
            0x11, 0x00, 0xD9,
            uint8_t(kSurfaceWidth & 0xFFu), uint8_t((kSurfaceWidth >> 8) & 0xFFu), 0x00, 0x00,
            uint8_t(kSurfaceHeight & 0xFFu), uint8_t((kSurfaceHeight >> 8) & 0xFFu), 0x00, 0x00,
            0x44, 0xE3, 0x52, 0xFF, 0xBD, 0x1E, 0xE4, 0x26
        };
        switch (id) {
        case 0x00: {
            tuneMechanicalClickpad(this, 3);
            const uint8_t initReady[2] = {0x00, 0x01};
            return writeFeature(report, initReady, sizeof(initReady));
        }
        case 0x01: {
            uint8_t q = 0;
            if (featureLock) {
                IOLockLock(featureLock);
                q = queriedReportId;
                IOLockUnlock(featureLock);
            }
            uint16_t payloadLen = 0;
            uint8_t status = 0;
            switch (q) {
            case 0xDB: payloadLen = sizeof(rDB) - 1; break;
            case 0xD1: payloadLen = sizeof(rD1) - 1; break;
            case 0xD3: payloadLen = sizeof(rD3) - 1; break;
            case 0xD0: payloadLen = sizeof(rD0) - 1; break;
            case 0xA1: payloadLen = sizeof(rA1) - 1; break;
            case 0xD9: payloadLen = sizeof(rD9) - 1; break;
            case 0x7F: payloadLen = sizeof(r7F) - 1; break;
            case 0xC8: payloadLen = sizeof(rC8) - 1; break;
            case 0x02: payloadLen = 1; break;
            default:
                status = 1;
                if (featureLock) {
                    IOLockLock(featureLock);
                    bool seen = false;
                    for (uint32_t i = 0; i < unknownQueries && i < 8; ++i)
                        if (unknownIds[i] == q) seen = true;
                    if (!seen && unknownQueries < 8) unknownIds[unknownQueries++] = q;
                    IOLockUnlock(featureLock);
                    setProperty("CaihongUnknownFeatureIDs", unknownIds, unknownQueries < 8 ? unknownQueries : 8);
                }
                break;
            }
            const uint8_t info[5] = {
                0x01, q, status,
                uint8_t(payloadLen & 0xFFu), uint8_t((payloadLen >> 8) & 0xFFu)
            };
            return writeFeature(report, info, sizeof(info));
        }
        case 0x02: {
            const uint8_t mode[2] = {0x02, __atomic_load_n(&mtEnabled, __ATOMIC_ACQUIRE)};
            return writeFeature(report, mode, sizeof(mode));
        }
        case 0xDB:
            tuneMechanicalClickpad(this, 4);
            return writeFeature(report, rDB, sizeof(rDB));
        case 0xD1: return writeFeature(report, rD1, sizeof(rD1));
        case 0xD3: return writeFeature(report, rD3, sizeof(rD3));
        case 0xD0: return writeFeature(report, rD0, sizeof(rD0));
        case 0xA1: return writeFeature(report, rA1, sizeof(rA1));
        case 0xD9: return writeFeature(report, rD9, sizeof(rD9));
        case 0x7F: return writeFeature(report, r7F, sizeof(r7F));
        case 0xC8: return writeFeature(report, rC8, sizeof(rC8));
        default:   return kIOReturnUnsupported;
        }
    }

    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (type != kIOHIDReportTypeFeature || !report || report->getLength() < 2)
            return kIOReturnUnsupported;
        const uint8_t id = static_cast<uint8_t>(options & 0xffu);
        uint8_t buf[4]{};
        const size_t n = report->getLength() < sizeof(buf) ? report->getLength() : sizeof(buf);
        if (report->readBytes(0, buf, n) != n) return kIOReturnBadArgument;
        if (id == 0x01) {
            if (featureLock) {
                IOLockLock(featureLock);
                queriedReportId = buf[1];
                IOLockUnlock(featureLock);
            }
            return kIOReturnSuccess;
        }
        if (id == 0x02) {
            const uint8_t enabled = buf[1] ? 1u : 0u;
            __atomic_store_n(&mtEnabled, enabled, __ATOMIC_RELEASE);
            setProperty("CaihongMTLeashed", enabled != 0);
            return kIOReturnSuccess;
        }
        return kIOReturnSuccess;
    }

    bool start(IOService *provider) override {
        loop = IOWorkLoop::workLoop();
        featureLock = IOLockAlloc();
        if (!loop || !featureLock) return false;
        setProperty("Built-In", true);
        setProperty("LocationID", 0x02000002u, 32);
        setProperty("VersionNumber", 0x0395u, 32);
        setProperty("HIDDefaultBehavior", true);
        setProperty("CaihongMTLeashed", false);
        return IOHIDDevice::start(provider);
    }

    void free() override {
        if (featureLock) {
            IOLockFree(featureLock);
            featureLock = nullptr;
        }
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }

    bool submitReport(const uint8_t *bytes, size_t size) {
        auto *report = IOBufferMemoryDescriptor::withBytes(bytes, size, kIODirectionNone);
        if (!report) return false;
        const IOReturn status = handleReport(report, kIOHIDReportTypeInput, 0);
        report->release();
        return status == kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(PadPogoTrackpadHid, IOHIDDevice)

class PadPogoKeyboard : public IOHIDDevice {
    OSDeclareDefaultStructors(PadPogoKeyboard)
    IOWorkLoop *loop = nullptr;
    IOBufferMemoryDescriptor *wirelessMap = nullptr;
    bool wirelessMode = false;
    PadPogoTrackpadHid *trackpad = nullptr;
    IOLock *serialLock = nullptr;
    void *engine = nullptr, *direction = nullptr;
    int indicatorState = -1, touchpadDisabled = -1;
public:
    bool attachTrackpad(IOService *provider) {
        if (trackpad || wirelessMap) return trackpad != nullptr;
        auto *tp = new PadPogoTrackpadHid;
        if (!tp) return false;
        const bool attached = tp->init() && tp->attach(provider);
        if (attached && tp->start(provider)) {
            trackpad = tp;
            return true;
        }
        if (attached) tp->detach(provider);
        tp->release();
        return false;
    }
    void detachTrackpad() {
        if (!trackpad) return;
        trackpad->terminate();
        OSSafeReleaseNULL(trackpad);
    }
    PadPogoTrackpadHid *trackpadDevice() const { return trackpad; }
    bool isTouchpadDisabled() const {
        return __atomic_load_n(&touchpadDisabled, __ATOMIC_RELAXED) == 1;
    }
    bool openSerial(void *se, void *dir) {
        serialLock = IOLockAlloc();
        engine = se;
        direction = dir;
        return serialLock != nullptr;
    }
    void closeSerial() {
        IOLockLock(serialLock);
        engine = nullptr;
        direction = nullptr;
        IOLockUnlock(serialLock);
    }
    IOReturn sendSerial(const uint8_t *bytes, unsigned length) {
        IOLockLock(serialLock);
        IOReturn result = engine ? opd2404_pogo_uart_write(engine, direction, bytes, length) : kIOReturnOffline;
        IOLockUnlock(serialLock);
        return result;
    }
    void observeSync(const uint8_t *data, unsigned size) {
        if (size < 2 || data[1] != 2 || (data[0] != 1 && data[0] != 5)) return;
        if (data[0] == 5 && size >= 3) {
            IOLockLock(serialLock);
            const int previous = indicatorState;
            indicatorState = data[2];
            IOLockUnlock(serialLock);
            if (previous < 0 || ((previous ^ data[2]) & 1))
                setProperty("CaihongCapsLockIndicator", (data[2] & 1) != 0);
        }
        const unsigned index = data[0] == 5 ? 10 : 9;
        if (size > index && data[index] <= 1 && touchpadDisabled != data[index]) {
            __atomic_store_n(&touchpadDisabled, int(data[index]), __ATOMIC_RELAXED);
            setProperty("CaihongTouchpadDisabled", touchpadDisabled != 0);
        }
    }
    void setWirelessNative() { wirelessMode = true; }
    bool setWirelessMap(const uint8_t *data, size_t size) {
        wirelessMode = true;
        wirelessMap = IOBufferMemoryDescriptor::withBytes(data, size, kIODirectionNone);
        return wirelessMap != nullptr;
    }
    bool isWireless() const { return wirelessMode || wirelessMap != nullptr; }
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString(isWireless() ? "Bluetooth" : "Serial"); }
    OSString *newProductString() const override { return OSString::withCString("OnePlus Pad Pro Keyboard"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x22d9, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x3869, 32); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        if (wirelessMap) {
            wirelessMap->retain();
            *out = wirelessMap;
            return kIOReturnSuccess;
        }
        static const uint8_t descriptor[] = {
            0x05,0x01, 0x09,0x06, 0xa1,0x01, 0x85,0x01, // Generic Desktop / Keyboard, report 1
            0x05,0x07, 0x19,0xe0, 0x29,0xe7,
            0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x08, 0x81,0x02,
            0x75,0x08, 0x95,0x01, 0x81,0x03,        // reserved byte
            0x19,0x00, 0x2a,0xff,0x00, 0x26,0xff,0x00,
            0x95,0x06, 0x81,0x00,                    // six simultaneous usages
            0x05,0x08, 0x15,0x00, 0x25,0x01,        // LEDs, output report 1
            0x75,0x01, 0x95,0x01, 0x91,0x03,
            0x09,0x02, 0x91,0x02,                    // Caps Lock, bit 1
            0x95,0x06, 0x91,0x03, 0xc0,
            // Consumer Control (brightness/volume/media keys), report 3
            0x05,0x0c, 0x09,0x01, 0xa1,0x01, 0x85,0x03,
            0x15,0x00, 0x26,0xff,0x03, 0x19,0x00, 0x2a,0xff,0x03,
            0x75,0x10, 0x95,0x01, 0x81,0x00, 0xc0,
            // Generic Device Controls / Battery Strength (0..100%), report 4
            0x05,0x06, 0x09,0x01, 0xa1,0x01, 0x85,0x04,
            0x09,0x20, 0x15,0x00, 0x25,0x64,
            0x75,0x08, 0x95,0x01, 0x81,0x02, 0xc0
        };
        *out = IOBufferMemoryDescriptor::withBytes(descriptor, sizeof(descriptor), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (serialLock && type == kIOHIDReportTypeOutput && (options & 0xff) == 1) {
            if (!report) return kIOReturnBadArgument;
            IOLockLock(serialLock);
            const int state = indicatorState;
            const bool connected = engine != nullptr;
            IOLockUnlock(serialLock);
            if (!connected) return kIOReturnOffline;
            if (state < 0) return kIOReturnNotReady;
            const uint8_t bytes[] = {1, uint8_t((state & 1) << 1)};
            return report->writeBytes(0, bytes, sizeof(bytes)) == sizeof(bytes) ? kIOReturnSuccess : kIOReturnNoSpace;
        }
        return kIOReturnUnsupported;
    }
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (!serialLock || type != kIOHIDReportTypeOutput || (options & 0xff) != 1)
            return kIOReturnUnsupported;
        uint8_t output[2];
        if (!report || report->getLength() != sizeof(output) ||
            report->readBytes(0, output, sizeof(output)) != sizeof(output) || output[0] != 1)
            return kIOReturnBadArgument;
        IOLockLock(serialLock);
        IOReturn result = kIOReturnOffline;
        if (engine && indicatorState >= 0) {
            // The stock command leaves byte five zero and preserves mute and mic.
            const uint8_t cmd[] = {0x20, 6, 0x0d, 4, uint8_t((output[1] >> 1) & 1), 0,
                uint8_t((indicatorState >> 2) & 1),
                uint8_t((indicatorState >> 3) & 1)};
            result = opd2404_pogo_uart_write(engine, direction, cmd, sizeof(cmd));
        } else if (engine) {
            result = kIOReturnNotReady;
        }
        IOLockUnlock(serialLock);
        return result;
    }
    bool start(IOService *provider) override {
        loop = IOWorkLoop::workLoop();
        if (!loop) return false;
        // Each application collection gets its own IOHIDInterface and primary usage.
        if (!wirelessMap) setProperty("MultipleInterfaceEnabled", true);
        setProperty("HIDDefaultBehavior", true);
        setProperty("Accessory Category", "Keyboard");
        setProperty("HasBattery", true);
        if (!IOHIDDevice::start(provider)) return false;
        if (!wirelessMap) (void)attachTrackpad(provider);
        return true;
    }
    void stop(IOService *provider) override {
        detachTrackpad();
        IOHIDDevice::stop(provider);
    }
    void free() override {
        detachTrackpad();
        if (serialLock) IOLockFree(serialLock);
        OSSafeReleaseNULL(wirelessMap);
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }
};
OSDefineMetaClassAndStructors(PadPogoKeyboard, IOHIDDevice)

extern "C" IOService *opd2404_pogo_attach(IOService *provider, void *se, void *dir,
                                          const uint8_t *sync, unsigned size)
{
    auto *keyboard = new PadPogoKeyboard;
    if (!keyboard) return nullptr;
    bool attached = keyboard->init() && keyboard->openSerial(se, dir) && keyboard->attach(provider);
    if (attached) keyboard->observeSync(sync, size);
    if (attached && keyboard->start(provider)) return keyboard;
    if (attached) {
        keyboard->closeSerial();
        keyboard->detach(provider);
    }
    keyboard->release();
    return nullptr;
}

extern "C" void opd2404_pogo_close(IOService *service)
{
    static_cast<PadPogoKeyboard *>(service)->closeSerial();
}

extern "C" IOReturn opd2404_pogo_send(IOService *service, const uint8_t *cmd, unsigned length)
{
    return static_cast<PadPogoKeyboard *>(service)->sendSerial(cmd, length);
}

extern "C" void opd2404_pogo_sync_status(IOService *service, const uint8_t *data, unsigned length)
{
    static_cast<PadPogoKeyboard *>(service)->observeSync(data, length);
}

static bool pogoSubmit(IOService *service, const uint8_t *bytes, size_t size)
{
    auto *report = IOBufferMemoryDescriptor::withBytes(bytes, size, kIODirectionNone);
    if (!report) return false;
    IOReturn status = static_cast<PadPogoKeyboard *>(service)->handleReport(report, kIOHIDReportTypeInput, 0);
    report->release();
    return status == kIOReturnSuccess;
}

extern "C" bool opd2404_pogo_touch_report(IOService *service, const uint8_t *report, size_t size)
{
    if (!service) return false;
    auto *tp = static_cast<PadPogoKeyboard *>(service)->trackpadDevice();
    return tp ? tp->submitReport(report, size) : false;
}

extern "C" bool opd2404_pogo_mt_enabled(IOService *service)
{
    if (!service) return false;
    auto *tp = static_cast<PadPogoKeyboard *>(service)->trackpadDevice();
    return tp ? tp->isMtEnabled() : false;
}

extern "C" bool opd2404_pogo_touchpad_disabled(IOService *service)
{
    return service ? static_cast<PadPogoKeyboard *>(service)->isTouchpadDisabled() : false;
}

extern "C" bool opd2404_pogo_keys(IOService *service, const uint8_t *keys)
{
    uint8_t report[9] = {1};
    memcpy(report + 1, keys, 8);
    const bool accepted = pogoSubmit(service, report, sizeof(report));
    if (accepted && opd2404_cpufreq_note_input &&
        (keys[0] || keys[2] || keys[3] || keys[4] || keys[5] || keys[6] || keys[7]))
        opd2404_cpufreq_note_input(mach_absolute_time());
    return accepted;
}

extern "C" bool opd2404_pogo_consumer(IOService *service, uint16_t usage)
{
    if (opd2404_backlight_step && (usage == 0x006f || usage == 0x0070) &&
        opd2404_backlight_step(usage == 0x006f ? 1 : -1) == 0) {
        // Release any preceding consumer usage without forwarding a second brightness action to macOS.
        const uint8_t released[] = {3, 0, 0};
        (void)pogoSubmit(service, released, sizeof(released));
        return true;
    }
    const uint8_t report[] = {3, uint8_t(usage & 0xff), uint8_t((usage >> 8) & 0xff)};
    return pogoSubmit(service, report, sizeof(report));
}

extern "C" void opd2404_pogo_set_serial(IOService *service, const char *serial)
{
    if (!service || !serial || !serial[0]) return;
    service->setProperty("SerialNumber", serial);
    if (auto *tp = static_cast<PadPogoKeyboard *>(service)->trackpadDevice())
        tp->setProperty("SerialNumber", serial);
}

static void pogoSetChildBattery(IORegistryEntry *parent, unsigned depth, uint32_t level, uint32_t flags)
{
    if (!parent || !depth) return;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return;
    while (OSObject *child = it->getNextObject()) {
        auto *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        if (entry->metaCast("IOHIDEventService")) {
            entry->setProperty("BatteryPercent", level, 32);
            entry->setProperty("BatteryStatusFlags", flags, 32);
            entry->setProperty("Accessory Category", "Keyboard");
        }
        pogoSetChildBattery(entry, depth - 1, level, flags);
    }
    it->release();
}

extern "C" void opd2404_pogo_battery(IOService *service, uint8_t level, uint8_t chargeState,
                                     uint8_t rawState, int chargeCurrentMa)
{
    if (!service) return;
    const uint8_t clamped = level > 100 ? 100 : level;
    const uint32_t flags = (chargeState ? 1u : 0u) | (chargeCurrentMa > 0 ? 2u : 0u);
    service->setProperty("BatteryPercent", uint32_t(clamped), 32);
    service->setProperty("BatteryStatusFlags", flags, 32);
    service->setProperty("HasBattery", true);
    service->setProperty("Accessory Category", "Keyboard");
    if (OSDictionary *info = OSDictionary::withCapacity(4)) {
        auto setNum = [&](const char *k, uint32_t v) {
            if (OSNumber *n = OSNumber::withNumber(v, 32)) {
                info->setObject(k, n);
                n->release();
            }
        };
        setNum("Level", clamped);
        setNum("ChargeState", chargeState);
        setNum("RawState", rawState);
        if (chargeCurrentMa >= 0) setNum("ChargeCurrentMa", uint32_t(chargeCurrentMa));
        service->setProperty("CaihongCoverBattery", info);
        info->release();
    }
    pogoSetChildBattery(service, 4, clamped, flags);
    if (!static_cast<PadPogoKeyboard *>(service)->isWireless()) {
        const uint8_t report[] = {4, clamped};
        pogoSubmit(service, report, sizeof(report));
    }
}

// Wireless dual-mode bridge: attaches a Bluetooth-transport PadPogoKeyboard
// when the magnetic pogo contacts are detached, and yields immediately when
// wired pogo attaches.
static IOService *coverHidProvider;
static PadPogoKeyboard *wirelessCover;
static uint16_t wirelessConsumerUsage;
static bool wiredCoverAttached;
static IOLock *wirelessCoverLock;

extern "C" void opd2404_cover_wireless_set_provider(IOService *provider)
{
    if (!provider || coverHidProvider) return;
    IOLock *lock = IOLockAlloc();
    if (!lock) return;
    provider->retain();
    coverHidProvider = provider;
    __atomic_store_n(&wirelessCoverLock, lock, __ATOMIC_RELEASE);
}

static void removeWirelessCover()
{
    if (!wirelessCover) return;
    const uint8_t releasedKeys[9] = {1};
    const uint8_t releasedConsumer[3] = {3, 0, 0};
    (void)pogoSubmit(wirelessCover, releasedKeys, sizeof(releasedKeys));
    (void)pogoSubmit(wirelessCover, releasedConsumer, sizeof(releasedConsumer));
    wirelessConsumerUsage = 0;
    const uint8_t liftAll = 0xff;
    opd2404_pogo_wireless_pad_update(wirelessCover, &liftAll, 1);
    wirelessCover->terminate();
    OSSafeReleaseNULL(wirelessCover);
}

extern "C" void opd2404_cover_wired_state(bool attached)
{
    IOLock *lock = __atomic_load_n(&wirelessCoverLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    wiredCoverAttached = attached;
    if (attached) removeWirelessCover();
    IOLockUnlock(lock);
}

static int attachWirelessCoverNative(const uint8_t *data, size_t size)
{
    if (wiredCoverAttached) return EBUSY;
    if (size != kPadCoverSerialBytes) return EINVAL;
    removeWirelessCover();
    auto *kb = new PadPogoKeyboard;
    if (!kb) return ENOMEM;
    const bool initialized = kb->init();
    if (initialized) kb->setWirelessNative();
    const bool attached = initialized && kb->attach(coverHidProvider);
    if (attached && kb->start(coverHidProvider)) {
        char serial[kPadCoverSerialBytes + 1]{};
        memcpy(serial, data, kPadCoverSerialBytes);
        opd2404_pogo_set_serial(kb, serial);
        wirelessCover = kb;
        return 0;
    }
    if (attached) kb->detach(coverHidProvider);
    kb->release();
    return EIO;
}

static int attachWirelessCover(const uint8_t *data, size_t size)
{
    if (wiredCoverAttached) return EBUSY;
    if (size <= kPadCoverSerialBytes || size > kPadCoverSerialBytes + kPadCoverMaxMap)
        return EINVAL;
    removeWirelessCover();
    auto *kb = new PadPogoKeyboard;
    if (!kb) return ENOMEM;
    const bool initialized = kb->init() &&
        kb->setWirelessMap(data + kPadCoverSerialBytes, size - kPadCoverSerialBytes);
    if (initialized) {
        char serial[kPadCoverSerialBytes + 1]{};
        memcpy(serial, data, kPadCoverSerialBytes);
        opd2404_pogo_set_serial(kb, serial);
    }
    const bool attached = initialized && kb->attach(coverHidProvider);
    if (attached && kb->start(coverHidProvider)) {
        wirelessCover = kb;
        return 0;
    }
    if (attached) kb->detach(coverHidProvider);
    kb->release();
    return EIO;
}

extern "C" int opd2404_cover_wireless_cmd(const uint8_t *buf, size_t len)
{
    IOLock *lock = __atomic_load_n(&wirelessCoverLock, __ATOMIC_ACQUIRE);
    if (!lock) return ENXIO;
    if (!buf || !len) return EINVAL;
    IOLockLock(lock);
    int rc = EINVAL;
    switch (buf[0]) {
    case kPadCoverAttachMap:
        rc = attachWirelessCover(buf + 1, len - 1);
        break;
    case kPadCoverAttachNative:
        rc = attachWirelessCoverNative(buf + 1, len - 1);
        break;
    case kPadCoverDetach:
        removeWirelessCover();
        rc = 0;
        break;
    case kPadCoverInput:
        if (!wirelessCover) rc = ENXIO;
        else if (len >= 2 && len <= 1 + kPadCoverMaxInput) {
            if (buf[1] == 3 && len == 4) {
                const uint16_t usage = uint16_t(buf[2]) | (uint16_t(buf[3]) << 8);
                if ((usage == 0x006f || usage == 0x0070) && usage == wirelessConsumerUsage) {
                    rc = 0;
                } else if (opd2404_pogo_consumer(wirelessCover, usage)) {
                    wirelessConsumerUsage = usage;
                    rc = 0;
                } else {
                    rc = EIO;
                }
            } else {
                rc = pogoSubmit(wirelessCover, buf + 1, len - 1) ? 0 : EIO;
            }
        }
        break;
    case kPadCoverTrackpad:
        if (!wirelessCover) rc = ENXIO;
        else if (len >= 2 && len <= 31) {
            opd2404_pogo_wireless_pad_update(wirelessCover, buf + 1, len - 1);
            rc = 0;
        }
        break;
    case kPadCoverBattery:
        if (!wirelessCover) rc = ENXIO;
        else if (len == 3 && buf[1] <= 100) {
            opd2404_pogo_battery(wirelessCover, buf[1], buf[2], buf[2], -1);
            rc = 0;
        }
        break;
    }
    IOLockUnlock(lock);
    return rc;
}
