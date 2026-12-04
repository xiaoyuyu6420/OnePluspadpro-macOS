// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 Pure-Kernel Virtual UVC 1.1 Camera Host Controller
//
// Subclasses stock AppleUSBHostController & AppleUSBHostPort (macOS 27.3 IOUSBHostFamily)
// to present OPD2404's physical SM8650 SC1320CS (Rear) and SC820CS (Front) cameras as
// standard USB 2.0 High-Speed UVC 1.1 Bulk-IN cameras (1280x720 YUY2 @ 30fps).
// Matched automatically by stock pre-signed Apple UVCAssistant.systemextension with zero
// userspace hacks or system image modifications.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <string.h>
#include "OriginalUsbUvcABI.h"
#include "PadCamera.h"

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint32_t kUsbSpeedHigh = 2u; // kInternalUSBHostConnectionSpeedHigh (480 Mbps)
constexpr uint32_t kUvcMaxPayload = 65536u;
constexpr uint32_t kUvcFrameBytes = kOpdCamOutYuy2Bytes; // 1280 * 720 * 2 = 1,843,200
constexpr uint32_t kUvcFrameInterval = 333333u;          // 30 fps (100 ns units)
constexpr uint32_t kUvcClockHz = 48000000u;

struct __attribute__((packed)) UsbSetupPacket {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
};

struct CreatePipeArgs {
    const void *endpointDescriptor;
    const void *configurationDescriptor;
    IOService  *device;
    IOService  *interface;
};

struct __attribute__((packed)) UvcProbeCommit {
    uint16_t bmHint;
    uint8_t  bFormatIndex;
    uint8_t  bFrameIndex;
    uint32_t dwFrameInterval;
    uint16_t wKeyFrameRate;
    uint16_t wPFrameRate;
    uint16_t wCompQuality;
    uint16_t wCompWindowSize;
    uint16_t wDelay;
    uint32_t dwMaxVideoFrameSize;
    uint32_t dwMaxPayloadTransferSize;
    // UVC 1.1 optional extra 8 bytes (total 34 when host asks for 34)
    uint32_t dwClockFrequency;
    uint8_t  bmFramingInfo;
    uint8_t  bPreferedVersion;
    uint8_t  bMinVersion;
    uint8_t  bMaxVersion;
};
static_assert(sizeof(UvcProbeCommit) == 34, "UVC 1.1 Probe/Commit struct size");

// Standard USB 2.0 Device Descriptor template (idProduct patched per camera: 0x2770 Rear, 0x2771 Front)
static const uint8_t kDeviceDescTemplate[18] = {
    18,         // bLength
    0x01,       // bDescriptorType = DEVICE
    0x00, 0x02, // bcdUSB = 2.00
    0xEF,       // bDeviceClass = Misc (IAD)
    0x02,       // bDeviceSubClass = Common
    0x01,       // bDeviceProtocol = Interface Association Descriptor
    64,         // bMaxPacketSize0
    0xD9, 0x22, // idVendor = 0x22D9 (OnePlus)
    0x70, 0x27, // idProduct = 0x2770 (Rear) / 0x2771 (Front)
    0x00, 0x01, // bcdDevice = 1.00
    1,          // iManufacturer
    2,          // iProduct
    3,          // iSerialNumber
    1,          // bNumConfigurations
};

static const uint8_t kDeviceQualDesc[10] = {
    10, 0x06, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 1, 0
};

// Complete UVC 1.1 Bulk-IN Configuration Descriptor (164 bytes exact!)
//   Config (9) + IAD (8)
//   + VC Ifc0 (9) + VC_HEADER (13) + VC_INPUT_TERM (18) + VC_PROC_UNIT (11) + VC_OUT_TERM (9)
//     + EP 0x82 Intr (7) + CS_EP Intr (5)
//   + VS Ifc1 alt0 (9) + VS_INPUT_HDR (14) + VS_FMT_UNCOMP YUY2 (27) + VS_FRAME 1280x720 (30)
//     + VS_COLORFORMAT (6) + EP 0x81 Bulk (7)
//   Total = 9+8 + 9+13+18+11+9+7+5 + 9+14+27+30+6+7 = 17 + 72 + 93 = 182 bytes!
//   VC CS total = 13+18+11+9 = 51 (0x33)
//   VS CS total = 14+27+30+6 = 77 (0x4D)
static const uint8_t kConfigDesc[182] = {
    // Configuration Descriptor (9)
    9, 0x02, 182, 0,
    2,          // bNumInterfaces
    1,          // bConfigurationValue
    0,          // iConfiguration
    0x80,       // bmAttributes (bus powered)
    250,        // bMaxPower (500 mA)

    // Interface Association Descriptor (8)
    8, 0x0B,
    0,          // bFirstInterface
    2,          // bInterfaceCount
    0x0E,       // bFunctionClass = CC_VIDEO
    0x03,       // bFunctionSubClass = SC_VIDEO_INTERFACE_COLLECTION
    0x00,       // bFunctionProtocol
    2,          // iFunction

    // --- Interface 0: VideoControl (VC) ---
    // Standard Interface Descriptor (9)
    9, 0x04, 0, 0, 1, 0x0E, 0x01, 0x00, 2,

    // CS_INTERFACE: VC_HEADER (13), wTotalLength = 51 (0x0033)
    13, 0x24, 0x01,
    0x10, 0x01,             // bcdUVC = 1.10
    51, 0x00,               // wTotalLength = 51
    0x00, 0x6C, 0xDC, 0x02, // dwClockFrequency = 48,000,000 Hz
    1,                      // bInCollection
    1,                      // baInterfaceNr(1) = 1

    // CS_INTERFACE: VC_INPUT_TERMINAL (Camera Terminal, 18)
    18, 0x24, 0x02,
    1,          // bTerminalID = 1
    0x01, 0x02, // wTerminalType = ITT_CAMERA (0x0201)
    0,          // bAssocTerminal
    0,          // iTerminal
    0x00, 0x00, // wObjectiveFocalLengthMin
    0x00, 0x00, // wObjectiveFocalLengthMax
    0x00, 0x00, // wOcularFocalLength
    3,          // bControlSize
    0x00, 0x00, 0x00, // bmControls

    // CS_INTERFACE: VC_PROCESSING_UNIT (11)
    11, 0x24, 0x05,
    2,          // bUnitID = 2
    1,          // bSourceID = 1
    0x00, 0x00, // wMaxMultiplier
    2,          // bControlSize
    0x00, 0x00, // bmControls
    0,          // iProcessing

    // CS_INTERFACE: VC_OUTPUT_TERMINAL (9)
    9, 0x24, 0x03,
    3,          // bTerminalID = 3
    0x01, 0x01, // wTerminalType = TT_STREAMING (0x0101)
    0,          // bAssocTerminal
    2,          // bSourceID = 2
    0,          // iTerminal

    // Standard Interrupt-IN Endpoint Descriptor EP 0x82 (7)
    7, 0x05, 0x82, 0x03, 16, 0x00, 8,

    // CS_ENDPOINT: EP_INTERRUPT (5)
    5, 0x25, 0x03, 16, 0x00,

    // --- Interface 1: VideoStreaming (VS) Bulk-IN ---
    // Standard Interface Descriptor (9)
    9, 0x04, 1, 0, 1, 0x0E, 0x02, 0x00, 0,

    // CS_INTERFACE: VS_INPUT_HEADER (14), wTotalLength = 77 (0x004D)
    14, 0x24, 0x01,
    1,          // bNumFormats = 1
    77, 0x00,   // wTotalLength = 77
    0x81,       // bEndpointAddress = 0x81 (Bulk-IN)
    0x00,       // bmInfo
    3,          // bTerminalLink = 3
    0x00,       // bStillCaptureMethod
    0x00,       // bTriggerSupport
    0x00,       // bTriggerUsage
    1,          // bControlSize
    0x00,       // bmaControls(1)

    // CS_INTERFACE: VS_FORMAT_UNCOMPRESSED YUY2 (27)
    27, 0x24, 0x04,
    1,          // bFormatIndex = 1
    1,          // bNumFrameDescriptors = 1
    // GUID YUY2: 32595559-0000-0010-8000-00AA00389B71
    0x59, 0x55, 0x59, 0x32, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
    16,         // bBitsPerPixel = 16
    1,          // bDefaultFrameIndex = 1
    16, 9,      // bAspectRatioX, bAspectRatioY
    0x00,       // bmInterlaceFlags
    0x00,       // bCopyProtect

    // CS_INTERFACE: VS_FRAME_UNCOMPRESSED 1280x720 @ 30fps (30)
    30, 0x24, 0x05,
    1,                      // bFrameIndex = 1
    0x00,                   // bmCapabilities
    0x00, 0x05,             // wWidth = 1280 (0x0500)
    0xD0, 0x02,             // wHeight = 720 (0x02D0)
    0x00, 0x00, 0x5E, 0x1A, // dwMinBitRate = 442,368,000 bps
    0x00, 0x00, 0x5E, 0x1A, // dwMaxBitRate = 442,368,000 bps
    0x00, 0x20, 0x1C, 0x00, // dwMaxVideoFrameBufferSize = 1,843,200 (0x001C2000)
    0x15, 0x16, 0x05, 0x00, // dwDefaultFrameInterval = 333,333 (0x00051615)
    1,                      // bFrameIntervalType = 1 discrete interval
    0x15, 0x16, 0x05, 0x00, // dwFrameInterval(1) = 333,333

    // CS_INTERFACE: VS_COLORFORMAT (6)
    6, 0x24, 0x0D,
    1,          // bColorPrimaries = BT.709 / sRGB
    1,          // bTransferCharacteristics = BT.709
    4,          // bMatrixCoefficients = SMPTE 170M / BT.601

    // Standard Bulk-IN Endpoint Descriptor EP 0x81 (7)
    7, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00, // wMaxPacketSize = 512, Bulk
};

static uint32_t buildStringDesc(uint8_t idx, uint32_t camIdx, uint8_t *out, uint32_t cap)
{
    if (idx == 0) {
        if (cap < 4) return 0;
        out[0] = 4; out[1] = 0x03; out[2] = 0x09; out[3] = 0x04; // en-US
        return 4;
    }
    const char *s = nullptr;
    if (idx == 1)      s = "OnePlus";
    else if (idx == 2) s = (camIdx == kOpdCamRear) ? "OnePlus Pad Pro Rear Camera"
                                                   : "OnePlus Pad Pro Front Camera";
    else if (idx == 3) s = (camIdx == kOpdCamRear) ? "OPD2404-SC1320CS-REAR"
                                                   : "OPD2404-SC820CS-FRONT";
    else return 0;

    size_t len = strlen(s);
    uint32_t total = uint32_t(2 + len * 2);
    if (total > 254) total = 254;
    if (total > cap) total = cap;
    out[0] = uint8_t(2 + len * 2);
    out[1] = 0x03;
    for (size_t i = 0; i < len && (2 + i * 2 + 1) < total; ++i) {
        out[2 + i * 2]     = uint8_t(s[i]);
        out[2 + i * 2 + 1] = 0;
    }
    return total;
}

static UvcProbeCommit defaultProbeCommit()
{
    UvcProbeCommit p{};
    p.bmHint = 1u;
    p.bFormatIndex = 1u;
    p.bFrameIndex = 1u;
    p.dwFrameInterval = kUvcFrameInterval;
    p.wDelay = 33u;
    p.dwMaxVideoFrameSize = kUvcFrameBytes;
    p.dwMaxPayloadTransferSize = kUvcMaxPayload;
    p.dwClockFrequency = kUvcClockHz;
    p.bmFramingInfo = 0x03u; // FID + EOF
    p.bPreferedVersion = 1u;
    p.bMinVersion = 1u;
    p.bMaxVersion = 1u;
    return p;
}

static uint64_t nowMicroframes()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 125000ULL;
}

struct QueuedReq {
    void     *req = nullptr;
    void     *pipe = nullptr;
    uint32_t  camIdx = 0;
    bool      isBulk = false;
};

constexpr size_t kMaxQueue = 64;

struct UvcStats {
    uint32_t stage = 0;
    uint32_t portsCreated = 0;
    uint32_t devicesCreated = 0;
    uint32_t pipesCreated = 0;
    uint32_t ctrlReqs = 0;
    uint32_t ctrlDone = 0;
    uint32_t uvcProbeReqs = 0;
    uint32_t uvcCommitReqs = 0;
    uint32_t bulkReqs = 0;
    uint32_t bulkFramesSent = 0;
    uint32_t bulkAborts = 0;
    uint32_t streamOpens = 0;
    uint32_t streamCloses = 0;
    IOReturn hcPwrRc = 0;
    IOReturn p0PwrRc = 0;
    IOReturn p0ResetRc = 0;
    IOReturn p1ResetRc = 0;
    IOReturn d0PwrRc = 0;
    IOReturn d1PwrRc = 0;
    uint64_t lastSetup[4]{};
    uint32_t lastIoLen[4]{};
    uint32_t lastXfer[4]{};
    IOReturn lastSt[4]{};
};

static UvcStats gUvcStats;
static uint32_t gUvcStarted;

} // namespace

// ============================================================================
// PadVirtualUvcPort : AppleUSBHostPort
// ============================================================================
class PadVirtualUvcPort : public AppleUSBHostPort {
    OSDeclareDefaultStructors(PadVirtualUvcPort)
public:
    uint32_t   camIdx = 0;
    bool       powered = true;
    IOService *createdDev = nullptr;

    IOReturn PORT_POWER_OFF() override {
        powered = false;
        return kIOReturnSuccess;
    }
    IOReturn PORT_POWER_ON() override {
        powered = true;
        return kIOReturnSuccess;
    }
    IOReturn PORT_SUSPEND() override {
        return kIOReturnSuccess;
    }
    IOReturn PORT_RESUME() override {
        return kIOReturnSuccess;
    }
    IOService *PORT_RESET_AND_CREATE_DEVICE(uint32_t options) override {
        IOService *dev = this->PORT_CREATE_DEVICE(options);
        if (dev) createdDev = dev;
        return dev;
    }
    IOReturn PORT_GET_STATUS_GATED(uint32_t &status) override {
        status |= this->PORT_GET_PORT_TYPE();
        if (powered) {
            status |= 0x0300u | 0x1000u; // Connected High-Speed + Enabled
        }
        return kIOReturnSuccess;
    }
    uint32_t PORT_GET_SPEED() override {
        return powered ? kUsbSpeedHigh : 8u /* None */;
    }
};

OSDefineMetaClassAndStructors(PadVirtualUvcPort, AppleUSBHostPort)

// ============================================================================
// PadVirtualUvcController : AppleUSBHostController
// ============================================================================
class PadVirtualUvcController : public AppleUSBHostController {
    OSDeclareDefaultStructors(PadVirtualUvcController)
    using super = AppleUSBHostController;
public:
    IOLock          *qLock = nullptr;
    QueuedReq        queue[kMaxQueue]{};
    size_t           qCount = 0;
    void            *ctrlDoneQ[kMaxQueue]{};
    size_t           ctrlDoneCnt = 0;
    bool             ctrlThreadRunning = false;
    bool             ctrlThreadStop = false;
    UvcProbeCommit   probeState[kOpdCamCount]{};
    UvcProbeCommit   commitState[kOpdCamCount]{};
    uint8_t          cfgVal[kOpdCamCount]{};
    IOService       *devByCam[kOpdCamCount]{};
    PadVirtualUvcPort *ports[kOpdCamCount]{};
    uint32_t         portCamMap[kOpdCamCount + 1]{}; // portNum (1..2) -> camIdx
    uint32_t         numPorts = 0;
    uint16_t         nextUsbAddr = 0;
    bool             portsCreatedFlag = false;
    bool             streamerRunning = false;
    bool             streamerStop = false;
    uint8_t         *yuy2Buf = nullptr;

    bool init(OSDictionary *dict = nullptr) override {
        if (!super::init(dict)) return false;
        qLock = IOLockAlloc();
        for (uint32_t i = 0; i < kOpdCamCount; ++i) {
            probeState[i] = defaultProbeCommit();
            commitState[i] = defaultProbeCommit();
        }
        return qLock != nullptr;
    }

    bool start(IOService *provider) override {
        if (!super::start(provider)) return false;
        if (!ctrlThreadRunning) {
            ctrlThreadRunning = true;
            ctrlThreadStop = false;
            thread_t thr = nullptr;
            if (kernel_thread_start(ctrlCompleterEntry, this, &thr) == KERN_SUCCESS) {
                thread_deallocate(thr);
            } else {
                ctrlThreadRunning = false;
            }
        }
        if (!portsCreatedFlag) {
            if (this->HC_CREATE_PORTS() != kIOReturnSuccess) return false;
        }
        return true;
    }

    void free() override {
        streamerStop = true;
        ctrlThreadStop = true;
        if (yuy2Buf) { IOFreeData(yuy2Buf, kUvcFrameBytes); yuy2Buf = nullptr; }
        if (qLock) { IOLockFree(qLock); qLock = nullptr; }
        super::free();
    }

    static IOReturn completeReqAction(OSObject *, void *arg0, void *, void *, void *) {
        if (arg0) uvc_req_complete(arg0);
        return kIOReturnSuccess;
    }

    void completeReqOnWorkLoop(void *req) {
        if (!req) return;
        IOService *dev = uvc_req_get_device(req);
        IOWorkLoop *wl = dev ? dev->getWorkLoop() : this->getWorkLoop();
        if (wl) {
            (void)wl->runAction(completeReqAction, this, req);
        } else {
            uvc_req_complete(req);
        }
    }

    static void ctrlCompleterEntry(void *arg, wait_result_t) {
        static_cast<PadVirtualUvcController *>(arg)->ctrlCompleterLoop();
        thread_terminate(current_thread());
    }

    void ctrlCompleterLoop() {
        while (!ctrlThreadStop) {
            void *req = nullptr;
            IOLockLock(qLock);
            if (ctrlDoneCnt > 0) {
                req = ctrlDoneQ[0];
                for (size_t i = 1; i < ctrlDoneCnt; ++i) ctrlDoneQ[i - 1] = ctrlDoneQ[i];
                --ctrlDoneCnt;
            }
            IOLockUnlock(qLock);
            if (req) {
                completeReqOnWorkLoop(req);
                gUvcStats.ctrlDone++;
            } else {
                IOSleep(1);
            }
        }
    }

    IOReturn HC_CREATE_PORTS() override {
        if (portsCreatedFlag) return kIOReturnSuccess;
        portsCreatedFlag = true;
        IOReturn rc = super::HC_CREATE_PORTS();
        if (rc != kIOReturnSuccess) return rc;

        // Enumerate Rear FIRST (Port 1, PID 0x2771) and Front SECOND (Port 2, PID 0x2770) so Front
        // is the most-recently-attached device (matching first in IOKit LIFO UVCAssistant discovery
        // and winning macOS AVCaptureDevice.systemPreferredCamera by default on a desk/stand tablet).
        uint32_t camsToExpose[kOpdCamCount];
        uint32_t nCams = 0;
        if (opd2404_camera_is_present(kOpdCamRear))  camsToExpose[nCams++] = kOpdCamRear;
        if (opd2404_camera_is_present(kOpdCamFront)) camsToExpose[nCams++] = kOpdCamFront;
        if (nCams == 0) camsToExpose[nCams++] = kOpdCamFront;
        if (nCams > numPorts) nCams = numPorts;

        for (uint32_t i = 0; i < nCams; ++i) {
            const uint32_t portNum = i + 1u;
            const uint32_t camIdx = camsToExpose[i];
            portCamMap[portNum] = camIdx;

            OSDictionary *pdict = OSDictionary::withCapacity(6);
            if (!pdict) continue;
            OSData *pnData = OSData::withBytes(&portNum, sizeof(portNum));
            OSData *pData  = OSData::withBytes(&portNum, sizeof(portNum));
            OSNumber *conn = OSNumber::withNumber(255ULL, 32); // Internal built-in connector
            uint32_t locId = 0x05100000u + (portNum << 16);
            OSNumber *loc  = OSNumber::withNumber(locId, 32);
            if (pnData) { pdict->setObject("usb-port-number", pnData); pnData->release(); }
            if (pData)  { pdict->setObject("port", pData); pData->release(); }
            if (conn)   { pdict->setObject("UsbConnector", conn); conn->release(); }
            if (loc)    { pdict->setObject("locationID", loc); loc->release(); }

            auto *port = new PadVirtualUvcPort;
            if (port && port->init(pdict)) {
                port->camIdx = camIdx;
                port->powered = true;
                if (port->attach(this)) {
                    if (port->start(this)) {
                        ports[i] = port;
                        port->registerService();
                        // Do NOT call PORT_SIGNAL_INTERRUPT(0) here while port is still in power state 0:
                        // with active IOInterruptEventSource on IOWorkLoop, that sets deferredInterrupt=true,
                        // which makes powerStateDidChangeTo(3) re-signal interruptOccurred() with _device==NULL
                        // and immediately idle the port before uvc_port_reset() runs.
                        gUvcStats.portsCreated++;
                    } else {
                        port->detach(this);
                        port->release();
                    }
                } else {
                    port->release();
                }
            } else if (port) {
                port->release();
            }
            pdict->release();
        }
        return kIOReturnSuccess;
    }

    IOService *HC_CREATE_DEVICE(uint32_t speed, uint32_t routeOrPort, uint32_t options) override {
        uint16_t addr = ++nextUsbAddr;
        if (addr == 0 || addr > 127u) addr = nextUsbAddr = 1u;
        IOService *dev = this->HC_CREATE_IOUSB_DEVICE(speed ? speed : kUsbSpeedHigh, addr, options);
        if (dev) {
            // Note: AppleUSBHostPort::createDevice passes port locationID/route (e.g. 0x00100000 / 0x00200000)
            // in routeOrPort, so map portIdx from either direct portNum (1..2) or top nibble of locationID.
            uint32_t portNum = routeOrPort;
            if (portNum > kOpdCamCount) portNum = (routeOrPort >> 20) & 0xfu;
            const uint32_t camIdx = (portNum >= 1u && portNum <= kOpdCamCount) ? portCamMap[portNum] : portCamMap[1];
            if (camIdx < kOpdCamCount) devByCam[camIdx] = dev;
            gUvcStats.devicesCreated++;
        }
        return dev;
    }

    IOReturn HC_DESTROY_DEVICE(IOService *dev) override {
        for (uint32_t i = 0; i < kOpdCamCount; ++i) {
            if (devByCam[i] == dev) {
                devByCam[i] = nullptr;
                opd2404_camera_stream_close(i);
            }
        }
        return kIOReturnSuccess;
    }

    IOReturn HC_CREATE_PIPE_GATED(void *argsRaw, void **outPipe) override {
        if (!argsRaw || !outPipe) return kIOReturnBadArgument;
        const auto *a = static_cast<const CreatePipeArgs *>(argsRaw);
        const uint16_t addr = a->device ? uvc_dev_get_address(a->device) : 0u;
        void *pipe = uvc_pipe_create(a->endpointDescriptor, a->configurationDescriptor,
                                     this, a->device, a->interface, uint8_t(kUsbSpeedHigh), addr);
        *outPipe = pipe;
        if (!pipe) return kIOReturnNoMemory;
        gUvcStats.pipesCreated++;
        return kIOReturnSuccess;
    }

    uint32_t camForDevice(IOService *dev) const {
        if (dev) {
            for (uint32_t i = 0; i < kOpdCamCount; ++i) {
                if (ports[i] && (ports[i]->createdDev == dev || dev->getProvider() == ports[i]))
                    return ports[i]->camIdx;
            }
            for (uint32_t i = 0; i < kOpdCamCount; ++i)
                if (devByCam[i] == dev) return i;
            const uint16_t addr = uvc_dev_get_address(dev);
            if (addr >= 1 && addr <= kOpdCamCount) return portCamMap[addr];
        }
        return portCamMap[1];
    }

    IOReturn handleControl(void *req, uint32_t camIdx, const UsbSetupPacket *s) {
        gUvcStats.ctrlReqs++;
        IOMemoryDescriptor *buf = uvc_req_get_buffer(req);
        const uint32_t ioLen = uvc_req_get_io_length(req);
        const bool isIn = (s->bmRequestType & 0x80u) != 0;
        const uint8_t reqType = (s->bmRequestType >> 5) & 0x03u; // 0=Std, 1=Class
        const uint8_t recip   = s->bmRequestType & 0x1fu;

        uint8_t resp[256]{};
        uint32_t respLen = 0;
        IOReturn status = kIOReturnSuccess;

        if (reqType == 0) {
            // Standard USB 2.0 requests
            switch (s->bRequest) {
            case 0x06: { // GET_DESCRIPTOR
                const uint8_t dType = uint8_t(s->wValue >> 8);
                const uint8_t dIdx  = uint8_t(s->wValue & 0xffu);
                if (dType == 0x01) {
                    memcpy(resp, kDeviceDescTemplate, sizeof(kDeviceDescTemplate));
                    resp[10] = (camIdx == kOpdCamFront) ? 0x70u : 0x71u;
                    respLen = sizeof(kDeviceDescTemplate);
                } else if (dType == 0x02) {
                    memcpy(resp, kConfigDesc, sizeof(kConfigDesc));
                    respLen = sizeof(kConfigDesc);
                } else if (dType == 0x06) {
                    memcpy(resp, kDeviceQualDesc, sizeof(kDeviceQualDesc));
                    respLen = sizeof(kDeviceQualDesc);
                } else if (dType == 0x03) {
                    respLen = buildStringDesc(dIdx, camIdx, resp, sizeof(resp));
                    if (!respLen) status = kIOReturnNotResponding;
                } else {
                    status = kIOReturnUnsupported;
                }
                break;
            }
            case 0x05: // SET_ADDRESS
                break;
            case 0x09: // SET_CONFIGURATION
                cfgVal[camIdx] = uint8_t(s->wValue & 0xffu);
                break;
            case 0x08: // GET_CONFIGURATION
                resp[0] = cfgVal[camIdx];
                respLen = 1;
                break;
            case 0x0B: // SET_INTERFACE
                break;
            case 0x0A: // GET_INTERFACE
                resp[0] = 0;
                respLen = 1;
                break;
            case 0x00: // GET_STATUS
                resp[0] = 0; resp[1] = 0;
                respLen = 2;
                break;
            case 0x01: // CLEAR_FEATURE
            case 0x03: // SET_FEATURE
                break;
            default:
                status = kIOReturnUnsupported;
                break;
            }
        } else if (reqType == 1 && recip == 1) {
            // UVC 1.1 Class Interface requests
            const uint8_t iface = uint8_t(s->wIndex & 0xffu);
            const uint8_t cs    = uint8_t(s->wValue >> 8);
            const uint8_t bReq  = s->bRequest;

            if (iface == 1 && (cs == 0x01 || cs == 0x02)) {
                // VS_PROBE_CONTROL (0x01) or VS_COMMIT_CONTROL (0x02)
                UvcProbeCommit &st = (cs == 0x01) ? probeState[camIdx] : commitState[camIdx];
                if (cs == 0x01) gUvcStats.uvcProbeReqs++;
                else            gUvcStats.uvcCommitReqs++;

                if (bReq == 0x01 && !isIn) {
                    // SET_CUR
                    UvcProbeCommit incoming = defaultProbeCommit();
                    if (buf && ioLen >= 26) {
                        const uint32_t n = ioLen < sizeof(UvcProbeCommit) ? ioLen : uint32_t(sizeof(UvcProbeCommit));
                        buf->readBytes(0, &incoming, n);
                    }
                    // Clamp to our single supported format (1280x720 YUY2 @ 30fps, 64 KiB Bulk payload)
                    st = defaultProbeCommit();
                    st.bmHint = incoming.bmHint;
                    if (cs == 0x02) {
                        probeState[camIdx] = st;
                    }
                    respLen = ioLen;
                } else if (isIn && (bReq == 0x81 || bReq == 0x82 || bReq == 0x83 || bReq == 0x87)) {
                    // GET_CUR (0x81), GET_MIN (0x82), GET_MAX (0x83), GET_DEF (0x87)
                    UvcProbeCommit out = (bReq == 0x81) ? st : defaultProbeCommit();
                    const uint32_t n = (ioLen >= 34) ? 34u : ((ioLen >= 26) ? 26u : ioLen);
                    memcpy(resp, &out, n);
                    respLen = n;
                } else if (isIn && bReq == 0x85) { // GET_LEN (UVC 1.1 = 34 bytes)
                    resp[0] = 34; resp[1] = 0; respLen = 2;
                } else if (isIn && bReq == 0x86) { // GET_INFO
                    resp[0] = 0x03; respLen = 1; // Supports GET + SET
                } else {
                    status = kIOReturnUnsupported;
                }
            } else if (iface == 0) {
                // VideoControl requests (e.g., VC_REQUEST_ERROR_CODE_CONTROL = 0x02)
                if (isIn && bReq == 0x81) {
                    resp[0] = 0; respLen = (ioLen > 0 && ioLen <= 4) ? ioLen : 1u;
                } else if (isIn && bReq == 0x86) {
                    resp[0] = 0x01; respLen = 1;
                } else if (!isIn && bReq == 0x01) {
                    respLen = ioLen;
                } else {
                    status = kIOReturnUnsupported;
                }
            } else {
                status = kIOReturnUnsupported;
            }
        } else {
            status = kIOReturnUnsupported;
        }

        uint32_t xfer = 0;
        if (status == kIOReturnSuccess) {
            if (isIn) {
                xfer = respLen < ioLen ? respLen : ioLen;
                if (buf && xfer > 0) buf->writeBytes(0, resp, xfer);
            } else {
                xfer = ioLen;
            }
        }
        const uint32_t slot = (gUvcStats.ctrlReqs - 1u) & 3u;
        uint64_t rawSetup = 0;
        memcpy(&rawSetup, s, sizeof(rawSetup));
        gUvcStats.lastSetup[slot] = rawSetup;
        gUvcStats.lastIoLen[slot] = ioLen;
        gUvcStats.lastXfer[slot]  = xfer;
        gUvcStats.lastSt[slot]    = status;

        uvc_req_set_status(req, status);
        uvc_req_set_bytes_transferred(req, xfer);
        uvc_req_set_timestamp(req, mach_absolute_time());

        // Complete asynchronously on our workloop thread AFTER HC_IO_GATED returns kIOReturnSuccess
        // so synchronous IOUSBHostPipe::controlRequest() callers never race or recurse on the gate!
        IOLockLock(qLock);
        if (ctrlDoneCnt < kMaxQueue) {
            ctrlDoneQ[ctrlDoneCnt++] = req;
            IOLockUnlock(qLock);
        } else {
            IOLockUnlock(qLock);
            uvc_req_complete(req);
            gUvcStats.ctrlDone++;
        }
        return kIOReturnSuccess;
    }

    IOReturn HC_IO_GATED(void *req) override {
        if (!req) return kIOReturnBadArgument;
        IOService *dev = uvc_req_get_device(req);
        const uint32_t camIdx = camForDevice(dev);
        void *pipe = uvc_req_get_pipe(req);
        const auto *ep = pipe ? static_cast<const uint8_t *>(uvc_pipe_get_ep_desc(pipe, 0)) : nullptr;
        const uint8_t epAddr = ep ? ep[2] : 0u;
        const uint8_t epAttr = ep ? (ep[3] & 0x03u) : 0u;

        // Control endpoint (EP0 or transfer type Control = 0): AppleUSBIORequest::getRequest() points inline at req+528
        if (!ep || (epAddr & 0x0fu) == 0u || epAttr == 0u) {
            const auto *setup = static_cast<const UsbSetupPacket *>(uvc_req_get_setup(req));
            if (setup) return handleControl(req, camIdx, setup);
        }

        const bool isBulk = (epAddr == 0x81u);

        IOLockLock(qLock);
        if (qCount >= kMaxQueue) {
            IOLockUnlock(qLock);
            uvc_req_set_status(req, kIOReturnNoResources);
            uvc_req_set_bytes_transferred(req, 0);
            uvc_req_complete(req);
            return kIOReturnSuccess;
        }
        queue[qCount++] = QueuedReq{req, pipe, camIdx, isBulk};
        if (isBulk) gUvcStats.bulkReqs++;
        bool needStartThread = isBulk && !streamerRunning;
        if (needStartThread) {
            streamerRunning = true;
            streamerStop = false;
        }
        IOLockUnlock(qLock);

        if (needStartThread) {
            thread_t thr = nullptr;
            if (kernel_thread_start(bulkStreamerEntry, this, &thr) == KERN_SUCCESS) {
                thread_deallocate(thr);
            } else {
                IOLockLock(qLock);
                streamerRunning = false;
                IOLockUnlock(qLock);
            }
        }
        return kIOReturnSuccess;
    }

    void abortPipeReqs(void *pipe, IOReturn status) {
        void *toAbort[kMaxQueue];
        size_t nAbort = 0;

        IOLockLock(qLock);
        size_t dst = 0;
        for (size_t i = 0; i < qCount; ++i) {
            if (!pipe || queue[i].pipe == pipe) {
                toAbort[nAbort++] = queue[i].req;
            } else {
                queue[dst++] = queue[i];
            }
        }
        qCount = dst;
        IOLockUnlock(qLock);

        for (size_t i = 0; i < nAbort; ++i) {
            gUvcStats.bulkAborts++;
            uvc_req_set_status(toAbort[i], status);
            uvc_req_set_bytes_transferred(toAbort[i], 0);
            IOService *dev = uvc_req_get_device(toAbort[i]);
            IOWorkLoop *wl = dev ? dev->getWorkLoop() : nullptr;
            if (wl && !wl->inGate()) {
                IOLockLock(qLock);
                if (ctrlDoneCnt < kMaxQueue) {
                    ctrlDoneQ[ctrlDoneCnt++] = toAbort[i];
                    IOLockUnlock(qLock);
                    continue;
                }
                IOLockUnlock(qLock);
            }
            uvc_req_complete(toAbort[i]);
        }
    }

    IOReturn HC_ABORT_PIPE_GATED(void *pipe, IOReturn status, IOService *) override {
        abortPipeReqs(pipe, status ? status : kIOReturnAborted);
        return kIOReturnSuccess;
    }
    IOReturn HC_CLEAR_PIPE_STALL_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_SUSPEND_PIPES_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_RESUME_PIPES_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_ADJUST_PIPE_GATED(void *, void *) override { return kIOReturnSuccess; }
    IOReturn HC_CLOSE_PIPE_GATED(void *pipe) override {
        abortPipeReqs(pipe, kIOReturnAborted);
        return kIOReturnSuccess;
    }
    IOReturn HC_ENABLE_STREAMS_GATED(void *) override { return kIOReturnUnsupported; }
    IOReturn HC_DISABLE_STREAMS_GATED(void *) override { return kIOReturnUnsupported; }
    IOReturn HC_CREATE_STREAM_GATED(void *, void *, uint32_t, void **) override { return kIOReturnUnsupported; }
    IOReturn HC_ABORT_STREAM_GATED(void *, IOReturn) override { return kIOReturnUnsupported; }
    IOReturn HC_CLOSE_STREAM_GATED(void *) override { return kIOReturnUnsupported; }
    void *HC_GET_DMA_COMMAND(uint32_t, uint32_t) override { return nullptr; }
    bool HC_FILTER_OCCURRED(void *) override { return false; }
    void HC_INTERRUPT_OCCURRED(void *, int) override {}
    uint64_t HC_GET_RAW_MICROFRAME() override { return nowMicroframes(); }
    uint64_t HC_MAKE_MICROFRAME(uint64_t frame, uint64_t) const override { return frame; }
    IOReturn HC_GEN_REF_MICROFRAME(uint64_t &out) override {
        out = nowMicroframes();
        return kIOReturnSuccess;
    }

    bool popBulkReq(QueuedReq &out) {
        IOLockLock(qLock);
        for (size_t i = 0; i < qCount; ++i) {
            if (queue[i].isBulk) {
                out = queue[i];
                for (size_t j = i + 1; j < qCount; ++j) queue[j - 1] = queue[j];
                --qCount;
                IOLockUnlock(qLock);
                return true;
            }
        }
        IOLockUnlock(qLock);
        return false;
    }

    static void bulkStreamerEntry(void *arg, wait_result_t) {
        static_cast<PadVirtualUvcController *>(arg)->bulkStreamerLoop();
        thread_terminate(current_thread());
    }

    void bulkStreamerLoop() {
        if (!yuy2Buf) yuy2Buf = static_cast<uint8_t *>(IOMallocData(kUvcFrameBytes));
        if (!yuy2Buf) {
            IOLockLock(qLock);
            streamerRunning = false;
            IOLockUnlock(qLock);
            return;
        }

        uint32_t openCam = UINT32_MAX;
        uint32_t frameOff = kUvcFrameBytes; // force grab on first Bulk request
        uint32_t lastSeq = 0;
        uint8_t  fid = 0;
        uint32_t framePts = 0;
        uint32_t idleTicks = 0;

        while (!streamerStop) {
            QueuedReq qr{};
            if (!popBulkReq(qr)) {
                if (++idleTicks > 250) { // 500 ms with no Bulk-IN requests -> power off camera hardware!
                    break;
                }
                IOSleep(2);
                continue;
            }
            idleTicks = 0;

            if (openCam != qr.camIdx) {
                if (openCam < kOpdCamCount) {
                    opd2404_camera_stream_close(openCam);
                    gUvcStats.streamCloses++;
                }
                if (opd2404_camera_stream_open(qr.camIdx) == 0) {
                    openCam = qr.camIdx;
                    gUvcStats.streamOpens++;
                } else {
                    openCam = UINT32_MAX;
                }
                frameOff = kUvcFrameBytes;
                lastSeq = 0;
            }

            if (frameOff >= kUvcFrameBytes) {
                // Grab next debayered 1280x720 YUY2 frame from SM8650 CamSS
                if (openCam < kOpdCamCount) {
                    (void)opd2404_camera_stream_grab_yuy2(openCam, yuy2Buf, &lastSeq);
                } else {
                    for (size_t i = 0; i < kUvcFrameBytes; i += 2) {
                        yuy2Buf[i] = 0x20u; yuy2Buf[i + 1] = 0x80u;
                    }
                }
                frameOff = 0;
                fid ^= 1u;
                uint64_t ns = 0;
                absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
                framePts = uint32_t((ns / 1000ULL) * 48ULL); // 48 MHz UVC clock
            }

            IOMemoryDescriptor *buf = uvc_req_get_buffer(qr.req);
            const uint32_t reqLen = uvc_req_get_io_length(qr.req);
            const uint32_t maxChunk = (reqLen > 12u) ? (reqLen - 12u) : 0u;
            const uint32_t rem = kUvcFrameBytes - frameOff;
            const uint32_t payload = rem < maxChunk ? rem : maxChunk;
            const bool isEof = (frameOff + payload >= kUvcFrameBytes);

            uint8_t hdr[12]{};
            hdr[0] = 12u;
            hdr[1] = uint8_t((fid & 1u) | 0x80u | 0x04u | 0x08u | (isEof ? 0x02u : 0x00u));
            memcpy(hdr + 2, &framePts, 4);
            memcpy(hdr + 6, &framePts, 4);
            const uint16_t sof = uint16_t((nowMicroframes() >> 3) & 0x7ffu);
            memcpy(hdr + 10, &sof, 2);

            uint32_t xfer = 0;
            if (buf && reqLen >= 12u) {
                buf->writeBytes(0, hdr, 12u);
                if (payload > 0) buf->writeBytes(12u, yuy2Buf + frameOff, payload);
                xfer = 12u + payload;
            }
            frameOff += payload;
            if (isEof) gUvcStats.bulkFramesSent++;

            uvc_req_set_status(qr.req, kIOReturnSuccess);
            uvc_req_set_bytes_transferred(qr.req, xfer);
            uvc_req_set_timestamp(qr.req, mach_absolute_time());
            completeReqOnWorkLoop(qr.req);
        }

        if (openCam < kOpdCamCount) {
            opd2404_camera_stream_close(openCam);
            gUvcStats.streamCloses++;
        }

        IOLockLock(qLock);
        streamerRunning = false;
        IOLockUnlock(qLock);
    }
};

OSDefineMetaClassAndStructors(PadVirtualUvcController, AppleUSBHostController)

extern "C" void pad_virtual_uvc_static_init(void) __asm__("__GLOBAL__sub_I_PadVirtualUvc.cpp");

static PadVirtualUvcController *gUvcController;

extern "C" void opd2404_uvc_start(void)
{
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gUvcStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    gUvcStats.stage = 1;
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBCommon");
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBHostFamily");
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { gUvcStats.stage = 91; return; }
    pad_virtual_uvc_static_init();
    if (OSMetaClass::postModLoad(handle)) { gUvcStats.stage = 92; return; }

    IOService *platform = IOService::getPlatform();
    if (!platform) { gUvcStats.stage = 2; return; }

    // Create a clean powered platform nub so AppleUSBHostController::start(provider) joins IOPower cleanly
    IOService *nub = new IOService;
    if (!nub || !nub->init()) { OSSafeReleaseNULL(nub); gUvcStats.stage = 3; return; }
    nub->setName("opd2404-virtual-uvc");
    if (!nub->attach(platform) || !nub->start(platform)) {
        nub->detach(platform);
        nub->release();
        gUvcStats.stage = 4;
        return;
    }
    static IOPMPowerState kNubStates[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    nub->PMinit();
    platform->joinPMtree(nub);
    if (nub->registerPowerDriver(nub, kNubStates, 2) == kIOReturnSuccess) {
        nub->makeUsable();
        nub->changePowerStateTo(1);
        nub->changePowerStateToPriv(1);
    }

    auto *hc = new PadVirtualUvcController;
    if (!hc) { gUvcStats.stage = 5; return; }

    uint32_t portCount = 0;
    if (opd2404_camera_is_present(kOpdCamRear))  portCount++;
    if (opd2404_camera_is_present(kOpdCamFront)) portCount++;
    if (portCount == 0) portCount = 1;

    OSDictionary *props = OSDictionary::withCapacity(6);
    if (props) {
        OSData *pc = OSData::withBytes(&portCount, sizeof(portCount));
        OSNumber *loc = OSNumber::withNumber(0x05000000ULL, 32);
        if (pc)  { props->setObject("port-count", pc); pc->release(); }
        if (loc) { props->setObject("locationID", loc); loc->release(); }
    }

    if (!hc->init(props)) {
        OSSafeReleaseNULL(props);
        hc->release();
        gUvcStats.stage = 6;
        return;
    }
    OSSafeReleaseNULL(props);
    hc->numPorts = portCount;
    hc->setName("PadVirtualUvcController");

    if (!hc->attach(nub)) {
        hc->release();
        gUvcStats.stage = 7;
        return;
    }
    if (!hc->start(nub)) {
        hc->detach(nub);
        hc->release();
        gUvcStats.stage = 8;
        return;
    }
    hc->registerService();
    gUvcController = hc;
    gUvcStats.stage = 9;

    // On OPD2404, IOPMrootDomain stays at CurrentPowerState=0, so IOPM never dispatches
    // power state transitions automatically. Run the balanced 3-step IOPM lifecycle
    // (WillChangeTo -> setPowerState -> DidChangeTo) on HC & Ports so _powerStateLockCount
    // stays balanced at 0 (no underflow!) and AppleUSBHostPort::reset(0, 0) runs cleanly!
    for (unsigned w = 0; w < 20 && hc->getPowerState() < 3; ++w) IOSleep(10);
    if (hc->getPowerState() < 3) {
        (void)hc->powerStateWillChangeTo(kIOPMPowerOn, 3, hc);
        gUvcStats.hcPwrRc = hc->setPowerState(3, hc);
        if (gUvcStats.hcPwrRc != kIOReturnSuccess && !nub->isOpen(hc)) {
            nub->open(hc);
            gUvcStats.hcPwrRc = hc->setPowerState(3, hc);
        }
        (void)hc->powerStateDidChangeTo(kIOPMPowerOn, 3, hc);
    } else {
        gUvcStats.hcPwrRc = kIOReturnSuccess;
    }
    IOSleep(40);
    // Serialize each virtual port's power-on -> reset -> device enumeration one at a time so
    // Port 2 (Front SC820CS) never contends with Port 1's (Rear SC1320CS) async reset / addressLock
    // or idles before uvc_port_reset() runs.
    for (uint32_t i = 0; i < kOpdCamCount; ++i) {
        PadVirtualUvcPort *p = hc->ports[i];
        if (!p) continue;
        IOReturn prc = kIOReturnSuccess;
        if (p->getPowerState() < 3) {
            (void)p->powerStateWillChangeTo(kIOPMPowerOn, 3, p);
            prc = p->setPowerState(3, p);
            (void)p->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
        }
        if (i == 0) gUvcStats.p0PwrRc = prc;
        IOReturn rrc = uvc_port_reset(p, 0, 0);
        for (int wait = 0; wait < 25 && !p->createdDev && !hc->devByCam[p->camIdx]; ++wait) {
            if (wait == 10) {
                if (p->getPowerState() < 3) {
                    (void)p->powerStateWillChangeTo(kIOPMPowerOn, 3, p);
                    (void)p->setPowerState(3, p);
                    (void)p->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
                }
                rrc = uvc_port_reset(p, 0, 0);
            }
            IOSleep(20);
        }
        if (i == 0) gUvcStats.p0ResetRc = rrc;
        else if (i == 1) gUvcStats.p1ResetRc = rrc;

        IOService *dev = p->createdDev ? p->createdDev : hc->devByCam[p->camIdx];
        if (!dev) continue;
        hc->devByCam[p->camIdx] = dev;
        IOReturn drc = kIOReturnSuccess;
        if (dev->getPowerState() < 2) {
            (void)dev->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
            drc = dev->setPowerState(2, dev);
        }
        if (i == 0) gUvcStats.d0PwrRc = drc;
        else if (i == 1) gUvcStats.d1PwrRc = drc;
        // Let this device's GET_DESCRIPTOR / SET_CONFIGURATION control transfers settle before next port
        IOSleep(80);
    }
    gUvcStats.stage = 10;
}

extern "C" size_t opd2404_uvc_report(char *dst, size_t cap)
{
    if (!dst || !cap) return 0;
    const unsigned long hcPwr = gUvcController ? gUvcController->getPowerState() : 99ul;
    const unsigned long p0Pwr = (gUvcController && gUvcController->ports[0]) ? gUvcController->ports[0]->getPowerState() : 99ul;
    int n = snprintf(dst, cap,
        "uvc: stage=%u pwr=%lu/%lu prc=0x%x/0x%x rrc=0x%x/0x%x drc=0x%x/0x%x ports=%u devs=%u pipes=%u "
        "ctrl=%u/%u probe=%u commit=%u bulk=%u frames=%u aborts=%u open=%u close=%u "
        "c0=(0x%llx,%u->%u,0x%x) c1=(0x%llx,%u->%u,0x%x)\n",
        gUvcStats.stage, hcPwr, p0Pwr,
        unsigned(gUvcStats.hcPwrRc), unsigned(gUvcStats.p0PwrRc),
        unsigned(gUvcStats.p0ResetRc), unsigned(gUvcStats.p1ResetRc),
        unsigned(gUvcStats.d0PwrRc), unsigned(gUvcStats.d1PwrRc),
        gUvcStats.portsCreated, gUvcStats.devicesCreated, gUvcStats.pipesCreated,
        gUvcStats.ctrlReqs, gUvcStats.ctrlDone, gUvcStats.uvcProbeReqs, gUvcStats.uvcCommitReqs,
        gUvcStats.bulkReqs, gUvcStats.bulkFramesSent, gUvcStats.bulkAborts,
        gUvcStats.streamOpens, gUvcStats.streamCloses,
        (unsigned long long)gUvcStats.lastSetup[0], gUvcStats.lastIoLen[0], gUvcStats.lastXfer[0], unsigned(gUvcStats.lastSt[0]),
        (unsigned long long)gUvcStats.lastSetup[1], gUvcStats.lastIoLen[1], gUvcStats.lastXfer[1], unsigned(gUvcStats.lastSt[1]));
    return n > 0 ? (size_t(n) < cap ? size_t(n) : cap - 1) : 0;
}
