// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 (SM8650) Camera Subsystem Driver:
//   - Front camera (cam-sensor1): SmartSens SC820CS (8MP, CCI0 M0, 7-bit 0x10, ID 0xD154, CSIPHY4, MCLK4 gpio104, RST gpio7)
//   - Rear  camera (cam-sensor0): SmartSens SC1320CS (13MP, CCI0 M1, 7-bit 0x36, ID 0xC658, CSIPHY1, MCLK1 gpio101, RST gpio82)
//   - Capture path: CSIPHY4/1 (v2.2.0 4-lane D-PHY) -> CSID-lite0 (0xaccb000) -> VFE-lite0 RDI0 WM0 (0xaccc400)
//   - Apps SMMU (0x15000000): Stage-1 bypass for msm_cam_smmu_ife (SID 0x800, 0x820) + 36-bit expanded memory DMA
//   - On-demand power management: sensors, MCLK, and LDOs stay OFF whenever not actively capturing.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <string.h>
#include "QcomRpmh.h"
#include "PadPlatformLock.h"
#include "PadCamera.h"
#include "PadCameraTables.h"

namespace {

constexpr uint64_t kGccBase      = 0x00100000ULL;
constexpr uint64_t kTlmmBase     = 0x0f100000ULL;
constexpr uint64_t kSmmuBase     = 0x15000000ULL;
constexpr uint32_t kSmmuSize     = 0x00100000u;
constexpr uint64_t kRscBase      = 0x17a20000ULL;
constexpr uint64_t kRscTcs       = 0x00000d00ULL;
constexpr uint64_t kCmdDbBase    = 0x81c60000ULL;
constexpr uint32_t kCmdDbSize    = 0x00020000u;
constexpr unsigned kOwnedTcs     = 2;
constexpr uint16_t kLevelNominal = 256;

constexpr uint64_t kCamCcBase    = 0x0ade0000ULL;
constexpr uint32_t kCamCcSize    = 0x00020000u;
constexpr uint64_t kCamCpasBase  = 0x0ac13000ULL;
constexpr uint64_t kCamCci0Base  = 0x0ac15000ULL;
constexpr uint64_t kCsiphy1Base  = 0x0ace6000ULL;
constexpr uint64_t kCsiphy4Base  = 0x0acec000ULL;
constexpr uint64_t kIfeLite0Base = 0x0accb000ULL; // CSID-lite0 +0x0000, VFE-lite0 +0x1000

// GCC camera CBCRs (gcc-pineapple.c)
constexpr uint32_t kGccCamAhb    = 0x26004u;
constexpr uint32_t kGccCamQmipN  = 0x26008u;
constexpr uint32_t kGccCamQmipR  = 0x2600cu;
constexpr uint32_t kGccCamHfAxi  = 0x26010u;
constexpr uint32_t kGccCamSfAxi  = 0x2601cu;
constexpr uint32_t kGccCamXo     = 0x26028u;

// CAM_CC offsets (camcc-pineapple.c)
constexpr uint32_t kCamPll0           = 0x0000u; // Lucid OLE (1200 main / 600 even / 400 odd)
constexpr uint32_t kCamPll2           = 0x2000u; // Rivian OLE (960 even -> MCLK 24 MHz)
constexpr uint32_t kCamFastAhbRcg     = 0x10018u;
constexpr uint32_t kCamSlowAhbRcg     = 0x10034u;
constexpr uint32_t kCamCphyRxRcg      = 0x1104cu;
constexpr uint32_t kCamIfeLiteRcg     = 0x13000u;
constexpr uint32_t kCamIfeLiteCbcr    = 0x13018u;
constexpr uint32_t kCamCpasIfeLiteCb  = 0x13024u;
constexpr uint32_t kCamIfeLiteCsidRcg = 0x13028u;
constexpr uint32_t kCamIfeLiteCsidCb  = 0x13040u;
constexpr uint32_t kCamIfeLiteCphyCb  = 0x1304cu;
constexpr uint32_t kCamIfeLiteAhbCb   = 0x13050u;
constexpr uint32_t kCamIcpRcg         = 0x131a4u;
constexpr uint32_t kCamIcpCbcr        = 0x131bcu;
constexpr uint32_t kCamIcpAhbCbcr     = 0x131c8u;
constexpr uint32_t kCamCci0Rcg        = 0x131ccu;
constexpr uint32_t kCamCci0Cbcr       = 0x131e4u;
constexpr uint32_t kCamCpasAhbCbcr    = 0x13220u;
constexpr uint32_t kCamCpasFastAhbCb  = 0x1322cu;
constexpr uint32_t kCamCsidRcg        = 0x13238u;
constexpr uint32_t kCamCsidCbcr       = 0x13250u;
constexpr uint32_t kCamNocAxiRtRcg    = 0x1325cu;
constexpr uint32_t kCamNocAxiRtCbcr   = 0x13274u;
constexpr uint32_t kCamNocAxiNrtCbcr  = 0x13284u;
constexpr uint32_t kCamNocDcdXoCbcr   = 0x13290u;
constexpr uint32_t kCamNocXoCbcr      = 0x13294u;
constexpr uint32_t kCamQdssDebugXoCb  = 0x132b8u;
constexpr uint32_t kCamTitanTopGdscr  = 0x132bcu; // 0xadf32bc
constexpr uint32_t kCamCoreAhbCbcr    = 0x132d0u;
constexpr uint32_t kCamXoRcg          = 0x132d4u;
constexpr uint32_t kCamGdscClkCbcr    = 0x132ecu;
constexpr uint32_t kCamTitanShiftCb   = 0x1330cu;
constexpr uint32_t kCamDrvXoCb        = 0x13314u;
constexpr uint32_t kCamDrvAhbCb       = 0x13318u;
constexpr uint32_t kCamMclk1Rcg       = 0x1501cu;
constexpr uint32_t kCamMclk1Cbcr      = 0x15034u;
constexpr uint32_t kCamMclk4Rcg       = 0x15070u;
constexpr uint32_t kCamMclk4Cbcr      = 0x15088u;
constexpr uint32_t kCamCsi1TimerRcg   = 0x15104u;
constexpr uint32_t kCamCsi1TimerCbcr  = 0x1511cu;
constexpr uint32_t kCamCsiphy1Cbcr    = 0x15120u;
constexpr uint32_t kCamCsi4TimerRcg   = 0x15164u;
constexpr uint32_t kCamCsi4TimerCbcr  = 0x1517cu;
constexpr uint32_t kCamCsiphy4Cbcr    = 0x15180u;

// CCI0 register offsets (cam_cci_hwreg.h)
constexpr uint32_t kCciHwVersion      = 0x0000u;
constexpr uint32_t kCciResetCmd       = 0x0004u;
constexpr uint32_t kCciQueueStart     = 0x0008u;
constexpr uint32_t kCciHaltReq        = 0x0034u;
constexpr uint32_t kCciM0SclCtl       = 0x0100u;
constexpr uint32_t kCciM0SdaCtl0      = 0x0104u;
constexpr uint32_t kCciM0SdaCtl1      = 0x0108u;
constexpr uint32_t kCciM0SdaCtl2      = 0x010cu;
constexpr uint32_t kCciM0MiscCtl      = 0x0110u;
constexpr uint32_t kCciM0ReadData     = 0x0118u;
constexpr uint32_t kCciM0ReadBufLvl   = 0x011cu;
constexpr uint32_t kCciQ0LoadData     = 0x0310u;
constexpr uint32_t kCciQ0ExecCnt      = 0x0300u;
constexpr uint32_t kCciQ0CurCnt       = 0x0304u;
constexpr uint32_t kCciIrqGlobalClr   = 0x0c00u;
constexpr uint32_t kCciIrqMask0       = 0x0c04u;
constexpr uint32_t kCciIrqClear0      = 0x0c08u;
constexpr uint32_t kCciIrqStatus0     = 0x0c0cu;
constexpr uint32_t kCciIrqMask1       = 0x0c10u;
constexpr uint32_t kCciIrqClear1      = 0x0c14u;

// CCI command opcodes (cam_cci_dev.h)
constexpr uint32_t kCciCmdSetParam      = 1u;
constexpr uint32_t kCciCmdLock          = 6u;
constexpr uint32_t kCciCmdUnlock        = 7u;
constexpr uint32_t kCciCmdReport        = 8u;
constexpr uint32_t kCciCmdWrite         = 9u;
constexpr uint32_t kCciCmdRead          = 10u;
constexpr uint32_t kCciCmdWriteDisableP = 11u;

// CSIPHY v2.2.0 4-lane D-PHY table (cam_csiphy_2_2_0_hwreg.h)
enum CsiphyParamType : uint8_t {
    kCsiphyDefault = 0,
    kCsiphySettleLo = 1,
    kCsiphySkewCal = 2,
};
struct CsiphyReg { uint16_t addr; uint8_t data; uint8_t delayUs; uint8_t type; };

static const CsiphyReg kCsiphy2phV220[] = {
    {0x0E94, 0x00, 0, kCsiphyDefault}, {0x0EA0, 0x00, 0, kCsiphyDefault},
    {0x0E90, 0x0f, 0, kCsiphyDefault}, {0x0E98, 0x08, 0, kCsiphyDefault},
    {0x0E94, 0x07, 0xD1, kCsiphyDefault},
    {0x0094, 0x00, 0, kCsiphyDefault}, {0x00A0, 0x00, 0, kCsiphyDefault},
    {0x0090, 0x0f, 0, kCsiphyDefault}, {0x0098, 0x08, 0, kCsiphyDefault},
    {0x0094, 0x07, 0xD1, kCsiphyDefault},
    {0x0494, 0x00, 0, kCsiphyDefault}, {0x04A0, 0x00, 0, kCsiphyDefault},
    {0x0490, 0x0f, 0, kCsiphyDefault}, {0x0498, 0x08, 0, kCsiphyDefault},
    {0x0494, 0x07, 0xD1, kCsiphyDefault},
    {0x0894, 0x00, 0, kCsiphyDefault}, {0x08A0, 0x00, 0, kCsiphyDefault},
    {0x0890, 0x0f, 0, kCsiphyDefault}, {0x0898, 0x08, 0, kCsiphyDefault},
    {0x0894, 0x07, 0xD1, kCsiphyDefault},
    {0x0C94, 0x00, 0, kCsiphyDefault}, {0x0CA0, 0x00, 0, kCsiphyDefault},
    {0x0C90, 0x0f, 0, kCsiphyDefault}, {0x0C98, 0x08, 0, kCsiphyDefault},
    {0x0C94, 0x07, 0xD1, kCsiphyDefault},
    // Clock lane (0x0E00)
    {0x0E30, 0x00, 0, kCsiphyDefault}, {0x0E28, 0x04, 0, kCsiphyDefault},
    {0x0E00, 0x80, 0, kCsiphyDefault}, {0x0E0C, 0xFF, 0, kCsiphyDefault},
    {0x0E38, 0x1F, 0, kCsiphyDefault}, {0x0E2C, 0x01, 0, kCsiphyDefault},
    {0x0E34, 0x0F, 0, kCsiphyDefault}, {0x0E1C, 0x0A, 0, kCsiphyDefault},
    {0x0E14, 0x60, 0, kCsiphyDefault}, {0x0E3C, 0xB8, 0, kCsiphyDefault},
    {0x0E04, 0x0C, 0, kCsiphyDefault}, {0x0E20, 0x00, 0, kCsiphyDefault},
    {0x0E08, 0x19, 0, kCsiphySettleLo}, {0x0E10, 0x52, 0, kCsiphyDefault},
    // Data lane 0 (0x0000)
    {0x0030, 0x00, 0, kCsiphyDefault}, {0x0000, 0x8E, 0, kCsiphyDefault},
    {0x0038, 0xFE, 0, kCsiphyDefault}, {0x002C, 0x01, 0, kCsiphyDefault},
    {0x0034, 0x0F, 0, kCsiphyDefault}, {0x001C, 0x0A, 0, kCsiphyDefault},
    {0x0014, 0x60, 0, kCsiphyDefault}, {0x003C, 0xB8, 0, kCsiphyDefault},
    {0x0004, 0x0C, 0, kCsiphyDefault}, {0x0020, 0x00, 0, kCsiphyDefault},
    {0x0008, 0x19, 0, kCsiphySettleLo}, {0x0010, 0x52, 0, kCsiphyDefault},
    // Data lane 1 (0x0400)
    {0x0430, 0x00, 0, kCsiphyDefault}, {0x0400, 0x8E, 0, kCsiphyDefault},
    {0x0438, 0xFE, 0, kCsiphyDefault}, {0x042C, 0x01, 0, kCsiphyDefault},
    {0x0434, 0x0F, 0, kCsiphyDefault}, {0x041C, 0x0A, 0, kCsiphyDefault},
    {0x0414, 0x60, 0, kCsiphyDefault}, {0x043C, 0xB8, 0, kCsiphyDefault},
    {0x0404, 0x0C, 0, kCsiphyDefault}, {0x0420, 0x00, 0, kCsiphyDefault},
    {0x0408, 0x19, 0, kCsiphySettleLo}, {0x0410, 0x52, 0, kCsiphyDefault},
    // Data lane 2 (0x0800)
    {0x0830, 0x00, 0, kCsiphyDefault}, {0x0800, 0x8E, 0, kCsiphyDefault},
    {0x0838, 0xFE, 0, kCsiphyDefault}, {0x082C, 0x01, 0, kCsiphyDefault},
    {0x0834, 0x0F, 0, kCsiphyDefault}, {0x081C, 0x0A, 0, kCsiphyDefault},
    {0x0814, 0x60, 0, kCsiphyDefault}, {0x083C, 0xB8, 0, kCsiphyDefault},
    {0x0804, 0x0C, 0, kCsiphyDefault}, {0x0820, 0x00, 0, kCsiphyDefault},
    {0x0808, 0x19, 0, kCsiphySettleLo}, {0x0810, 0x52, 0, kCsiphyDefault},
    // Data lane 3 (0x0C00)
    {0x0C30, 0x00, 0, kCsiphyDefault}, {0x0C00, 0x8E, 0, kCsiphyDefault},
    {0x0C38, 0xFE, 0, kCsiphyDefault}, {0x0C2C, 0x01, 0, kCsiphyDefault},
    {0x0C34, 0x0F, 0, kCsiphyDefault}, {0x0C1C, 0x0A, 0, kCsiphyDefault},
    {0x0C14, 0x60, 0, kCsiphyDefault}, {0x0C3C, 0xB8, 0, kCsiphyDefault},
    {0x0C04, 0x0C, 0, kCsiphyDefault}, {0x0C20, 0x00, 0, kCsiphyDefault},
    {0x0C08, 0x19, 0, kCsiphySettleLo}, {0x0C10, 0x52, 0, kCsiphyDefault},
    // Skew cal disable (written as 0x00)
    {0x0094, 0xD7, 0, kCsiphySkewCal}, {0x005C, 0x04, 0, kCsiphySkewCal},
    {0x0060, 0xBD, 0, kCsiphySkewCal}, {0x0064, 0x7F, 0, kCsiphySkewCal},
    {0x0494, 0xD7, 0, kCsiphySkewCal}, {0x045C, 0x04, 0, kCsiphySkewCal},
    {0x0460, 0xBD, 0, kCsiphySkewCal}, {0x0464, 0x7F, 0, kCsiphySkewCal},
    {0x0894, 0xD7, 0, kCsiphySkewCal}, {0x085C, 0x04, 0, kCsiphySkewCal},
    {0x0860, 0xBD, 0, kCsiphySkewCal}, {0x0864, 0x7F, 0, kCsiphySkewCal},
    {0x0C94, 0xD7, 0, kCsiphySkewCal}, {0x0C5C, 0x04, 0, kCsiphySkewCal},
    {0x0C60, 0xBD, 0, kCsiphySkewCal}, {0x0C64, 0x7F, 0, kCsiphySkewCal},
};

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
    uint32_t size = 0;
};

static inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

static bool mapWindow(Window &w, uint64_t phys, uint32_t size)
{
    if (w.va) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return false;
    IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!m) return false;
    w.map = m;
    w.va = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
    w.size = size;
    return w.va != nullptr;
}

static void unmapWindow(Window &w)
{
    if (w.map) { w.map->release(); w.map = nullptr; }
    w.va = nullptr;
    w.size = 0;
}

static inline uint32_t rd(const Window &w, uint32_t off) { return w.va[off / 4]; }
static inline void wr(const Window &w, uint32_t off, uint32_t v) { w.va[off / 4] = v; barrier(); }
static inline void upd(const Window &w, uint32_t off, uint32_t mask, uint32_t val)
{
    wr(w, off, (rd(w, off) & ~mask) | (val & mask));
}

static void cacheInvalidate(void *p, size_t len)
{
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15u);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1), end = reinterpret_cast<uintptr_t>(p) + len;
         a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

struct CaptureStats {
    int32_t  rc = -1;
    uint32_t sensor = 0;         // 1=front SC820CS, 2=rear SC1320CS
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t writeFails = 0;
    uint32_t sofCnt = 0;
    uint32_t eofCnt = 0;
    uint32_t bufDoneCnt = 0;
    uint32_t pktsRcvd = 0;
    uint32_t rxIrqSeen = 0;
    uint32_t rdiIrqSeen = 0;
    uint32_t busIrqSeen = 0;
    uint32_t meas0 = 0;
    uint32_t meas1 = 0;
    uint32_t vfeAddrStatus = 0;
    uint32_t vfeOverflow = 0;
    uint32_t vfeViolation = 0;
    uint32_t phySt0 = 0;
    uint32_t phySt1 = 0;
    uint32_t phySt2 = 0;
    uint32_t changedBytes = 0;
    uint32_t pixMin = 0;
    uint32_t pixMax = 0;
    uint32_t pixAvg = 0;
    uint32_t checksum = 0;
    uint64_t dmaPa = 0;
    uint32_t smmuGfsr = 0;
    uint32_t smmuGfsynr1 = 0;
    uint32_t smmuCbFsr = 0;
    uint32_t vfeDbg0 = 0;
    uint32_t vfeDbg1 = 0;
    uint32_t busDbg = 0;
    uint32_t wmAddrRb = 0;
    uint32_t wmCfgRb = 0;
    uint32_t vfeTopIrq = 0;
    uint32_t sensRb = 0;
    uint32_t phyClkRb = 0;
    uint32_t nocErrVld = 0;
    uint32_t nocSbm = 0;
    uint32_t nocErrLog0 = 0;
};

struct CameraState {
    IOLock  *lock = nullptr;
    uint32_t stage = 0;
    int32_t  err = 0;
    uint32_t rpmhMask = 0;
    uint32_t smmuStatus = 0;
    uint32_t smmuBank = 0;
    uint32_t smmuPages = 0;
    uint32_t gdscVal = 0;
    uint32_t pll0Mode = 0;
    uint32_t pll2Mode = 0;
    uint32_t qchBefore = 0;
    uint32_t qchAfter = 0;
    uint32_t qchCtrl = 0;
    uint32_t gccHfAxi = 0;
    uint32_t gccSfAxi = 0;
    uint32_t nocRcgCmd = 0;
    uint32_t nocRcgCfg = 0;
    uint32_t nocRtCbcr = 0;
    uint32_t nocNrtCbcr = 0;
    uint32_t icpCbcr = 0;
    uint32_t aonSel0 = 0;
    uint32_t aonSel1 = 0;
    uint32_t cciVer = 0;
    uint32_t cpasVer = 0;
    uint32_t csidLite0Ver = 0;
    uint32_t vfeLite0Ver = 0;
    uint32_t frontId = 0;     // SC820CS expected 0xD154
    int32_t  frontRc = -1;
    uint32_t frontIrq = 0;
    uint32_t frontSid = 0;
    uint32_t m0ScanHits = 0;  // packed up to 4 responding 7-bit I2C addrs on M0
    uint32_t gpio7Diag = 0;
    uint32_t rearId = 0;      // SC1320CS expected 0xC658
    int32_t  rearRc = -1;
    uint32_t rearIrq = 0;
    bool     railsLoaded = false;
    bool     subsysMapped = false;
    bool     clocksInit = false;
    bool     smmuReady = false;
    bool     frontPresent = false;
    bool     rearPresent = false;
    // Active streaming state (single hardware IFE-lite0 shared on-demand between Rear/Front)
    bool     streamActive = false;
    bool     streamStopReq = false;
    bool     streamThreadExited = true;
    uint32_t streamCamIdx = 0;       // 0=Rear, 1=Front
    uint32_t streamW = 0;
    uint32_t streamH = 0;
    uint32_t streamStride = 0;
    uint32_t streamFrameBytes = 0;
    uint32_t streamReadySlot = 0;    // 0 or 1 in 6 MiB ping-pong DMA buffer
    uint32_t streamSeq = 0;
    uint32_t streamFramesOk = 0;
    uint32_t streamFramesDrop = 0;
    uint32_t streamExpLines = 2400;  // SmartSens exposure lines (auto-adjusted)
    uint32_t streamGainCode = 256;   // SmartSens gain x64 (64=1x, 256=4x, 1024=16x)
    uint32_t ispGain = 256;          // 8.8 fixed-point post-debayer digital boost (256=1.0x..768=3.0x)
    uint32_t awbRGain = 320;         // 8.8 fixed point (1.25x initial R)
    uint32_t awbBGain = 360;         // 8.8 fixed point (1.41x initial B)
    uint32_t streamMeanR = 0;
    uint32_t streamMeanG = 0;
    uint32_t streamMeanB = 0;
    uint32_t streamYMin = 0;
    uint32_t streamYMax = 0;
    uint32_t arcAddr[4]{};    // mxc, mmcx, mx, MM1
    uint32_t arcNom[4]{};
    uint32_t mm0Addr = 0;
    uint32_t ldoAddr[5]{};    // ldob4, ldob16, ldog2, ldoi2, ldoi3
    Window   gcc, camcc, cpas, camnoc, cci0, csiphy1, csiphy4, ifeLite0, rsc, smmu;
    Window   gpio[8]; // 113,114,115,116,104,7,101,82
    OSSharedPtr<IOBufferMemoryDescriptor> dmaDesc[2];
    uint8_t *dmaVa[2]{};
    uint64_t dmaPa[2]{};
    uint32_t dmaSlotSize = 0;
    uint8_t *snapYuy2 = nullptr;
    size_t   snapBytes = 0;
    CaptureStats lastCap{};
};

static CameraState gCam;
static uint32_t gStarted;

static bool rpmhSend(uint32_t count, const uint32_t *addrs, const uint32_t *vals)
{
    if (!count || count > 4) return false;
    if (!mapWindow(gCam.rsc, kRscBase, 0x10000u)) return false;
    const auto layout = qcom_rsc_layout(rd(gCam.rsc, 0));
    const uint32_t bit = 1u << kOwnedTcs;
    const uint64_t tcs = kRscTcs;
    const uint64_t own = tcs + kOwnedTcs * layout.tcs_stride;

    PadPlatformGuard guard(PadPlatformResource::Rpmh);
    if (!guard) return false;
    const uint32_t irqEn = rd(gCam.rsc, tcs);
    if (irqEn == UINT32_MAX || (rd(gCam.rsc, tcs + layout.irq_status) & bit) ||
        rd(gCam.rsc, own + layout.status) != 1)
        return false;

    QcomRpmhWrite ops[32];
    unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, addrs, vals, count, ops, 32);
    if (!n) return false;
    wr(gCam.rsc, tcs, irqEn | bit);
    for (unsigned i = 0; i < n; ++i) wr(gCam.rsc, tcs + ops[i].offset, ops[i].value);
    bool done = false;
    for (unsigned i = 0; i < 3000; ++i) {
        if ((rd(gCam.rsc, tcs + layout.irq_status) & bit) && rd(gCam.rsc, own + layout.status) == 1) {
            done = true;
            break;
        }
        IODelay(10);
    }
    wr(gCam.rsc, own + layout.control, 1u << 16);
    n = qcom_rpmh_finish(&layout, kOwnedTcs, ops, 32);
    for (unsigned i = 0; i < n; ++i) wr(gCam.rsc, tcs + ops[i].offset, ops[i].value);
    wr(gCam.rsc, own + layout.wait_for_cmpl, 0);
    wr(gCam.rsc, tcs, (rd(gCam.rsc, tcs) & ~bit) | (irqEn & bit));
    return done;
}

static bool loadCmdDb()
{
    if (gCam.railsLoaded) return true;
    Window dbw;
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    bool ok = db && mapWindow(dbw, kCmdDbBase, kCmdDbSize);
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4) {
            const uint32_t w = rd(dbw, i);
            memcpy(db + i, &w, 4);
        }
        static const char *const kArcNames[4] = {"mxc.lvl", "mmcx.lvl", "mx.lvl", "MM1"};
        for (unsigned i = 0; i < 4; ++i) {
            QcomRpmhResource res = {};
            if (qcom_cmd_db_find(db, kCmdDbSize, kArcNames[i], &res)) { ok = false; break; }
            gCam.arcAddr[i] = res.address;
            if (i < 3) {
                if (qcom_rpmh_level_index(&res, kLevelNominal, &gCam.arcNom[i])) { ok = false; break; }
            } else {
                gCam.arcNom[i] = (1u << 30) | (1u << 29) | (0x20u << 14) | 0x20u;
            }
            gCam.rpmhMask |= (1u << i);
        }
        static const char *const kLdoNames[5] = {"ldob4", "ldob16", "ldog2", "ldoi2", "ldoi3"};
        for (unsigned i = 0; i < 5 && ok; ++i) {
            QcomRpmhResource res = {};
            if (qcom_cmd_db_find(db, kCmdDbSize, kLdoNames[i], &res)) { ok = false; break; }
            gCam.ldoAddr[i] = res.address;
            gCam.rpmhMask |= (1u << (4u + i));
        }
        if (ok) {
            QcomRpmhResource mm0 = {};
            if (qcom_cmd_db_find(db, kCmdDbSize, "MM0", &mm0) == 0) {
                gCam.mm0Addr = mm0.address;
                gCam.rpmhMask |= (1u << 9);
            }
        }
    }
    unmapWindow(dbw);
    if (db) IOFreeData(db, kCmdDbSize);
    gCam.railsLoaded = ok;
    return ok;
}

static bool setVrmLdo(uint32_t baseAddr, uint32_t mv, bool enable)
{
    if (!baseAddr) return false;
    if (enable) {
        const uint32_t a[3] = {baseAddr + 8u, baseAddr, baseAddr + 4u};
        const uint32_t v[3] = {7u, mv, 1u};
        return rpmhSend(3, a, v);
    } else {
        const uint32_t a[1] = {baseAddr + 4u};
        const uint32_t v[1] = {0u};
        return rpmhSend(1, a, v);
    }
}

static bool setupCamSmmu()
{
    if (gCam.smmuReady) return true;
    if (!mapWindow(gCam.smmu, kSmmuBase, kSmmuSize)) return false;
    PadPlatformGuard guard(PadPlatformResource::AppsSmmu);
    if (!guard) return false;

    const uint32_t idr0 = rd(gCam.smmu, 0x20u);
    const uint32_t idr1 = rd(gCam.smmu, 0x24u);
    const uint32_t idr2 = rd(gCam.smmu, 0x28u);
    const unsigned count = (idr0 & 255u) > 128u ? 128u : (idr0 & 255u);
    const unsigned banks = idr1 & 255u;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || (idr1 >> 31) ||
        !count || banks < 2 || banks > 128 || (pages + banks) * 4096u > kSmmuSize) {
        gCam.smmuStatus = 0x10000u;
        return false;
    }

    bool usedBank[128]{};
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t smr = rd(gCam.smmu, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        const uint32_t s2cr = rd(gCam.smmu, 0xc00u + 4u * i);
        if (((s2cr >> 16) & 3u) == 0u && (s2cr & 255u) < banks)
            usedBank[s2cr & 255u] = true;
    }

    unsigned bank = banks;
    for (unsigned ub = 0; ub < banks; ++ub) {
        if (usedBank[ub]) continue;
        const uint32_t cb = (pages + ub) * 4096u;
        const uint32_t sctlr = rd(gCam.smmu, cb);
        const uint32_t cbar = rd(gCam.smmu, 0x1000u + 4u * ub);
        const uint32_t cba2r = rd(gCam.smmu, 0x1800u + 4u * ub);
        if (!(sctlr & 1u) && cbar == 0u && cba2r == 0u) {
            bank = ub;
            break;
        }
    }
    if (bank >= banks) {
        gCam.smmuStatus = 0x20000u;
        return false;
    }

    const uint32_t cb = (pages + bank) * 4096u;
    wr(gCam.smmu, cb, 0u);
    wr(gCam.smmu, 0x1800u + 4u * bank, 1u);       // CBA2R.VA64 = 1
    wr(gCam.smmu, 0x1000u + 4u * bank, 0x10000u); // CBAR.TYPE = S1_TRANS_S2_BYPASS
    if (rd(gCam.smmu, cb) != 0u || rd(gCam.smmu, 0x1800u + 4u * bank) != 1u ||
        rd(gCam.smmu, 0x1000u + 4u * bank) != 0x10000u) {
        gCam.smmuStatus = 0x30000u | (bank << 8);
        return false;
    }

    // msm_cam_smmu_ife: iommus = <0x52 0x800 0x20> -> install exact bypass SMRs for 0x800 and 0x820
    static const uint16_t kCamSids[2] = {0x800u, 0x820u};
    uint32_t mask = 0;
    for (unsigned s = 0; s < 2; ++s) {
        const uint16_t sid = kCamSids[s];
        unsigned freeSlot = count;
        bool reused = false, conflict = false;
        for (unsigned i = 0; i < count; ++i) {
            const uint32_t smr = rd(gCam.smmu, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (freeSlot == count) freeSlot = i;
                continue;
            }
            const uint16_t existingId = smr & 0x7fffu;
            const uint16_t existingMask = (smr >> 16) & 0x7fffu;
            if ((existingId & ~existingMask) == (sid & ~existingMask)) {
                const uint32_t s2cr = rd(gCam.smmu, 0xc00u + 4u * i);
                if ((((s2cr >> 16) & 3u) == 1u) || (s2cr == bank)) {
                    reused = true;
                } else {
                    conflict = true;
                }
                break;
            }
        }
        if (conflict || (!reused && freeSlot >= count)) continue;
        if (!reused) {
            wr(gCam.smmu, 0xc00u + 4u * freeSlot, bank);
            if (rd(gCam.smmu, 0xc00u + 4u * freeSlot) != bank) continue;
            wr(gCam.smmu, 0x800u + 4u * freeSlot, 0x80000000u | sid);
            if (rd(gCam.smmu, 0x800u + 4u * freeSlot) != (0x80000000u | sid)) continue;
        }
        mask |= (1u << s);
    }
    gCam.smmuStatus = (bank << 8) | mask;
    gCam.smmuBank = bank;
    gCam.smmuPages = pages;
    gCam.smmuReady = (mask == 3u);
    return gCam.smmuReady;
}

static bool allocDmaBuffer()
{
    if (gCam.dmaVa[0] && gCam.dmaVa[1]) return true;
    constexpr uint32_t kSlotSize = 10u * 1024u * 1024u; // 10 MiB per slot (fits 3264x2448 RAW10 = 9.53 MiB)
    for (unsigned s = 0; s < 2; ++s) {
        if (gCam.dmaVa[s]) continue;
        IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
            kSlotSize,
            0x0000000FFFFFC000ULL);
        if (!desc) return false;
        if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            desc->release();
            return false;
        }
        IOByteCount segLen = 0;
        const addr64_t pa = desc->getPhysicalSegment(0, &segLen, 0);
        if (!pa || segLen < kSlotSize) {
            desc->complete();
            desc->release();
            return false;
        }
        gCam.dmaDesc[s] = OSSharedPtr<IOBufferMemoryDescriptor>(desc, OSNoRetain);
        gCam.dmaVa[s] = static_cast<uint8_t *>(desc->getBytesNoCopy());
        gCam.dmaPa[s] = static_cast<uint64_t>(pa);
    }
    gCam.dmaSlotSize = kSlotSize;
    return gCam.dmaVa[0] != nullptr && gCam.dmaVa[1] != nullptr;
}

static bool cbcrEnable(const Window &w, uint32_t off, bool on)
{
    upd(w, off, 1u, on ? 1u : 0u);
    if (!on) return true;
    for (unsigned i = 0; i < 1000; ++i) {
        if (!(rd(w, off) & 0x80000000u)) return true;
        IODelay(10);
    }
    return !(rd(w, off) & 0x80000000u);
}

static bool rcgSet(uint32_t rcg, uint32_t srcSel, uint32_t hidDiv, uint32_t m = 0, uint32_t n = 0)
{
    upd(gCam.camcc, rcg, 2u, 2u);
    for (unsigned i = 0; i < 500; ++i) {
        if (!(rd(gCam.camcc, rcg) & 0x80000000u)) break;
        IODelay(2);
    }
    uint32_t cfg = ((srcSel & 7u) << 8) | (hidDiv & 0x1fu);
    if (n) {
        cfg |= (2u << 12);
        wr(gCam.camcc, rcg + 0x08u, m & 0xffu);
        wr(gCam.camcc, rcg + 0x0cu, (~(n - m)) & 0xffu);
        wr(gCam.camcc, rcg + 0x10u, (~n) & 0xffu);
    }
    upd(gCam.camcc, rcg + 0x04u, 0x10371fu, cfg);
    upd(gCam.camcc, rcg, 1u, 1u);
    bool ok = false;
    for (unsigned i = 0; i < 500; ++i) {
        if (!(rd(gCam.camcc, rcg) & 1u)) { ok = true; break; }
        IODelay(2);
    }
    upd(gCam.camcc, rcg, 2u, 0u);
    return ok;
}

static bool enableCamPll0()
{
    const uint32_t p = kCamPll0;
    if ((rd(gCam.camcc, p + 0x04u) & 1u) && (rd(gCam.camcc, p + 0x00u) & 0x80000001u) == 0x80000001u) {
        gCam.pll0Mode = rd(gCam.camcc, p);
        return true;
    }
    upd(gCam.camcc, p + 0x00u, 5u, 0u);
    wr(gCam.camcc, p + 0x04u, 0u);
    wr(gCam.camcc, p + 0x10u, 0x3eu | (0x44u << 16) | (0x44u << 24));
    wr(gCam.camcc, p + 0x14u, 0x8000u);
    wr(gCam.camcc, p + 0x20u, 0x20485699u);
    wr(gCam.camcc, p + 0x24u, 0x00182261u);
    wr(gCam.camcc, p + 0x28u, 0x82aa299cu);
    wr(gCam.camcc, p + 0x2cu, 0x00000000u);
    wr(gCam.camcc, p + 0x30u, 0x00000003u);
    wr(gCam.camcc, p + 0x34u, 0x00009000u);
    wr(gCam.camcc, p + 0x38u, 0x00000034u);
    wr(gCam.camcc, p + 0x18u, 0x00008400u);
    wr(gCam.camcc, p + 0x1cu, 0x00000005u);
    upd(gCam.camcc, p + 0x00u, 4u, 4u);
    wr(gCam.camcc, p + 0x04u, 1u);
    for (unsigned i = 0; i < 2000; ++i) {
        if (rd(gCam.camcc, p + 0x00u) & 0x80000000u) break;
        IODelay(2);
    }
    upd(gCam.camcc, p + 0x18u, 7u, 7u);
    upd(gCam.camcc, p + 0x00u, 1u, 1u);
    gCam.pll0Mode = rd(gCam.camcc, p);
    return (gCam.pll0Mode & 0x80000001u) == 0x80000001u;
}

static bool enableCamPll2()
{
    // Rivian OLE cam_cc_pll2: L=0x32 -> 960MHz (drives MCLK1/MCLK4 @ 24.0 MHz); requires RESET_N | BYPASSNL (0x6)
    const uint32_t p = kCamPll2;
    if ((rd(gCam.camcc, p + 0x04u) & 1u) && (rd(gCam.camcc, p + 0x00u) & 0x80000001u) == 0x80000001u) {
        gCam.pll2Mode = rd(gCam.camcc, p);
        return true;
    }
    upd(gCam.camcc, p + 0x00u, 7u, 0u);     // OUTCTRL=0, BYPASSNL=0, RESET_N=0
    wr(gCam.camcc, p + 0x04u, 0u);          // STANDBY
    wr(gCam.camcc, p + 0x1cu, 0x10000030u); // CONFIG_CTL
    wr(gCam.camcc, p + 0x20u, 0x80890263u); // CONFIG_CTL_U
    wr(gCam.camcc, p + 0x24u, 0x00000217u); // CONFIG_CTL_U1
    wr(gCam.camcc, p + 0x10u, 0x32u);       // L_VAL = 0x32 (50 * 19.2 = 960 MHz)
    wr(gCam.camcc, p + 0x14u, 0x00000001u); // USER_CTL
    wr(gCam.camcc, p + 0x18u, 0x00000000u); // USER_CTL_U
    upd(gCam.camcc, p + 0x00u, 6u, 6u);     // RESET_N=1 | BYPASSNL=1
    IODelay(5);
    wr(gCam.camcc, p + 0x04u, 1u);          // RUN
    for (unsigned i = 0; i < 4000; ++i) {
        if (rd(gCam.camcc, p + 0x00u) & 0x80000000u) break;
        IODelay(2);
    }
    upd(gCam.camcc, p + 0x14u, 3u, 3u);     // OUT_MAIN | OUT_EVEN
    upd(gCam.camcc, p + 0x00u, 1u, 1u);     // OUTCTRL=1
    gCam.pll2Mode = rd(gCam.camcc, p);
    return (gCam.pll2Mode & 0x80000001u) == 0x80000001u;
}

static bool mapCameraGpios()
{
    static const uint32_t kPins[8] = {113, 114, 115, 116, 104, 7, 101, 82};
    for (unsigned i = 0; i < 8; ++i) {
        if (!mapWindow(gCam.gpio[i], kTlmmBase + uint64_t(kPins[i]) * 0x1000ULL, 0x1000u))
            return false;
    }
    return true;
}

static void setPinMux(unsigned idx, uint32_t func, uint32_t pull, uint32_t drv, bool oe)
{
    uint32_t v = (pull & 3u) | ((func & 0xfu) << 2) | ((drv & 7u) << 6) | (oe ? (1u << 9) : 0u);
    // gpio7 (idx 5) is an SM8650 EGPIO pin (pinctrl-pineapple.c: egpio_present=11, egpio_enable=12);
    // BIT(12)=1 routes the pin to APPS TLMM (qcom,apps), BIT(12)=0 hands it to AON/LPASS!
    if (idx == 5u) v |= (1u << 12);
    wr(gCam.gpio[idx], 0, v);
}

static void setGpioOut(unsigned idx, bool high)
{
    wr(gCam.gpio[idx], 4, high ? 2u : 0u);
    setPinMux(idx, 0, 0, 0, true);
}

static bool cciReset()
{
    wr(gCam.cci0, kCciIrqMask0, 0x7fff7ff7u);
    wr(gCam.cci0, kCciIrqMask1, 0x00dd0000u);
    wr(gCam.cci0, kCciIrqClear0, 0xffffffffu);
    wr(gCam.cci0, kCciIrqClear1, 0xffffffffu);
    wr(gCam.cci0, kCciIrqGlobalClr, 1u);
    wr(gCam.cci0, kCciResetCmd, 0x0f73f3f7u);
    for (unsigned i = 0; i < 2000; ++i) {
        const uint32_t st = rd(gCam.cci0, kCciIrqStatus0);
        if (st & 0x01000000u) {
            wr(gCam.cci0, kCciIrqClear0, st);
            wr(gCam.cci0, kCciIrqGlobalClr, 1u);
            return true;
        }
        IODelay(10);
    }
    return false;
}

static void cciConfigureTiming(unsigned master)
{
    const uint32_t off = master * 0x100u;
    wr(gCam.cci0, kCciM0SclCtl  + off, (0x26u << 16) | 0x38u);
    wr(gCam.cci0, kCciM0SdaCtl0 + off, (0x28u << 16) | 0x28u);
    wr(gCam.cci0, kCciM0SdaCtl1 + off, (0x16u << 16) | 0x23u);
    wr(gCam.cci0, kCciM0SdaCtl2 + off, 0x3eu);
    wr(gCam.cci0, kCciM0MiscCtl + off, (1u << 8) | (6u << 4) | 3u);
}

static int32_t cciRead16(unsigned master, uint8_t sid7, uint16_t regAddr, uint8_t *outBuf, uint32_t nbytes, uint32_t *outIrq)
{
    if (master > 1 || nbytes == 0 || nbytes > 3) return -EINVAL;
    const uint32_t q = 1u;
    const uint32_t qoff = master * 0x200u + q * 0x100u;
    const uint32_t rdDoneBit = (master == 0) ? 0x00000001u : 0x00001000u;
    const uint32_t errMask   = (master == 0) ? 0x18000ee6u : 0x60ee6000u;

    wr(gCam.cci0, kCciIrqClear0, 0xffffffffu);
    wr(gCam.cci0, kCciIrqClear1, 0xffffffffu);
    wr(gCam.cci0, kCciIrqGlobalClr, 1u);

    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdLock);
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdSetParam | (uint32_t(sid7) << 4) | (3u << 16));
    const uint32_t addrCmd = (kCciCmdWriteDisableP | (2u << 4)) |
                             (uint32_t((regAddr >> 8) & 0xffu) << 8) |
                             (uint32_t(regAddr & 0xffu) << 16);
    wr(gCam.cci0, kCciQ0LoadData + qoff, addrCmd);
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdRead | (nbytes << 4));
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdUnlock);

    const uint32_t cnt = rd(gCam.cci0, kCciQ0CurCnt + qoff);
    wr(gCam.cci0, kCciQ0ExecCnt + qoff, cnt);
    wr(gCam.cci0, kCciQueueStart, 1u << (master * 2u + q));

    uint32_t st = 0;
    for (unsigned i = 0; i < 5000; ++i) {
        st = rd(gCam.cci0, kCciIrqStatus0);
        if (st & (rdDoneBit | errMask)) break;
        IODelay(10);
    }
    if (outIrq) *outIrq = st;
    wr(gCam.cci0, kCciIrqClear0, st);
    wr(gCam.cci0, kCciIrqGlobalClr, 1u);

    if (st & errMask) {
        wr(gCam.cci0, kCciHaltReq, 1u << master);
        IODelay(500);
        wr(gCam.cci0, kCciResetCmd, (master == 0) ? 0x3f1u : 0x3f001u);
        IODelay(500);
        wr(gCam.cci0, kCciIrqClear0, 0xffffffffu);
        wr(gCam.cci0, kCciIrqGlobalClr, 1u);
        return -EIO;
    }
    if (!(st & rdDoneBit)) return -ETIMEDOUT;

    const uint32_t lvl = rd(gCam.cci0, kCciM0ReadBufLvl + master * 0x100u);
    if (lvl == 0) return -ENODATA;
    // Byte 0 of READ_DATA FIFO is always echoed I2C read slave address ((sid7<<1)|1); data starts at byte 1!
    const uint32_t word = rd(gCam.cci0, kCciM0ReadData + master * 0x100u);
    for (uint32_t i = 0; i < nbytes; ++i)
        outBuf[i] = uint8_t((word >> ((i + 1u) * 8u)) & 0xffu);
    return 0;
}

static int32_t cciWrite16(unsigned master, uint8_t sid7, uint16_t regAddr, uint8_t val)
{
    if (master > 1) return -EINVAL;
    const uint32_t q = 0u; // QUEUE_0 for writes
    const uint32_t qoff = master * 0x200u + q * 0x100u;
    const uint32_t rptBit  = (master == 0) ? 0x00000010u : 0x00010000u;
    const uint32_t errMask = (master == 0) ? 0x18000ee6u : 0x60ee6000u;

    wr(gCam.cci0, kCciIrqClear0, 0xffffffffu);
    wr(gCam.cci0, kCciIrqClear1, 0xffffffffu);
    wr(gCam.cci0, kCciIrqGlobalClr, 1u);

    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdLock);
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdSetParam | (uint32_t(sid7) << 4) | (3u << 16));
    const uint32_t wrCmd = (kCciCmdWrite | (3u << 4)) |
                           (uint32_t((regAddr >> 8) & 0xffu) << 8) |
                           (uint32_t(regAddr & 0xffu) << 16) |
                           (uint32_t(val) << 24);
    wr(gCam.cci0, kCciQ0LoadData + qoff, wrCmd);
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdReport | (1u << 8) | (1u << 9));
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdUnlock);

    const uint32_t cnt = rd(gCam.cci0, kCciQ0CurCnt + qoff);
    wr(gCam.cci0, kCciQ0ExecCnt + qoff, cnt);
    wr(gCam.cci0, kCciQueueStart, 1u << (master * 2u + q));

    uint32_t st = 0;
    for (unsigned i = 0; i < 5000; ++i) {
        st = rd(gCam.cci0, kCciIrqStatus0);
        if (st & (rptBit | errMask)) break;
        IODelay(10);
    }
    wr(gCam.cci0, kCciIrqClear0, st);
    wr(gCam.cci0, kCciIrqGlobalClr, 1u);

    if (st & errMask) {
        wr(gCam.cci0, kCciHaltReq, 1u << master);
        IODelay(500);
        wr(gCam.cci0, kCciResetCmd, (master == 0) ? 0x3f1u : 0x3f001u);
        IODelay(500);
        wr(gCam.cci0, kCciIrqClear0, 0xffffffffu);
        wr(gCam.cci0, kCciIrqGlobalClr, 1u);
        return -EIO;
    }
    return (st & rptBit) ? 0 : -ETIMEDOUT;
}

static uint32_t cciWriteTable(unsigned master, uint8_t sid7, const CamRegWrite *tbl, size_t count)
{
    uint32_t fails = 0;
    for (size_t i = 0; i < count; ++i) {
        if (cciWrite16(master, sid7, tbl[i].addr, tbl[i].val) != 0)
            ++fails;
        if (tbl[i].addr == 0x0103u && tbl[i].val == 0x01u)
            IOSleep(6); // Sensor soft-reset settle time
        else if (tbl[i].delayMs)
            IOSleep(tbl[i].delayMs);
    }
    return fails;
}

static bool ensureSubsysReady()
{
    if (!loadCmdDb()) { gCam.err = -1; return false; }

    // 1. Vote RPMh ARC + MNOC BCM rails (non-zero avg+peak BW on MM0 & MM1)
    if (!rpmhSend(4, gCam.arcAddr, gCam.arcNom)) { gCam.err = -2; return false; }
    if (gCam.mm0Addr) {
        const uint32_t mm0Val = (1u << 30) | (1u << 29) | (0x20u << 14) | 0x20u;
        (void)rpmhSend(1, &gCam.mm0Addr, &mm0Val);
    }

    // 2. Map MMIO windows once
    if (!gCam.subsysMapped) {
        if (!mapWindow(gCam.gcc, kGccBase, 0x30000u) ||
            !mapWindow(gCam.camcc, kCamCcBase, kCamCcSize) ||
            !mapWindow(gCam.cpas, kCamCpasBase, 0x1000u) ||
            !mapWindow(gCam.cci0, kCamCci0Base, 0x1000u) ||
            !mapWindow(gCam.csiphy1, kCsiphy1Base, 0x2000u) ||
            !mapWindow(gCam.csiphy4, kCsiphy4Base, 0x2000u) ||
            !mapWindow(gCam.ifeLite0, kIfeLite0Base, 0x2800u) ||
            !mapCameraGpios()) {
            gCam.err = -3;
            return false;
        }
        gCam.subsysMapped = true;
    }

    if (!gCam.clocksInit) {
        // 3. GCC camera clocks: clear HWCG HW_CTL (BIT(1)) and force SW enable (BIT(0)) on hf/sf AXI & QMIP
        upd(gCam.gcc, kGccCamAhb, 1u, 1u);
        upd(gCam.gcc, kGccCamXo, 1u, 1u);
        upd(gCam.gcc, kGccCamQmipN, 3u, 1u);
        upd(gCam.gcc, kGccCamQmipR, 3u, 1u);
        upd(gCam.gcc, kGccCamHfAxi, 3u, 1u);
        upd(gCam.gcc, kGccCamSfAxi, 3u, 1u);
        IODelay(100);
        gCam.gccHfAxi = rd(gCam.gcc, kGccCamHfAxi);
        gCam.gccSfAxi = rd(gCam.gcc, kGccCamSfAxi);

        // 4. CAM_CC GDSC clock + XO + titan_top GDSC
        upd(gCam.camcc, kCamGdscClkCbcr, 1u, 1u);
        (void)rcgSet(kCamXoRcg, 0, 1);
        upd(gCam.camcc, kCamTitanShiftCb, 1u, 1u);
        upd(gCam.camcc, kCamDrvXoCb, 1u, 1u);
        upd(gCam.camcc, kCamDrvAhbCb, 1u, 1u);
        (void)cbcrEnable(gCam.camcc, kCamQdssDebugXoCb, true);
        upd(gCam.camcc, kCamTitanTopGdscr, 1u | (1u << 11), (1u << 11));
        bool gdscOk = false;
        for (unsigned i = 0; i < 2000; ++i) {
            gCam.gdscVal = rd(gCam.camcc, kCamTitanTopGdscr);
            if (gCam.gdscVal & 0x80000000u) { gdscOk = true; break; }
            IODelay(10);
        }
        if (!gdscOk) { gCam.err = -5; return false; }

        // 5. PLL0 & PLL2
        if (!enableCamPll0()) { gCam.err = -6; return false; }
        (void)enableCamPll2();

        // 6. All CAM_CC RCGs + CBCRs (run once so active clocks are never glitched)
        (void)rcgSet(kCamSlowAhbRcg, 2, 14);
        (void)rcgSet(kCamFastAhbRcg, 2, 3);
        (void)rcgSet(kCamNocAxiRtRcg, 2, 3);
        (void)rcgSet(kCamCsidRcg, 1, 5);
        (void)rcgSet(kCamIcpRcg, 3, 1);          // PLL0_OUT_ODD = 400 MHz (needed for CPAS qchannel WA)
        (void)rcgSet(kCamCci0Rcg, 2, 31);
        (void)rcgSet(kCamCphyRxRcg, 1, 5);
        (void)rcgSet(kCamCsi1TimerRcg, 1, 5);
        (void)rcgSet(kCamCsi4TimerRcg, 1, 5);
        (void)rcgSet(kCamIfeLiteRcg, 1, 5);
        (void)rcgSet(kCamIfeLiteCsidRcg, 1, 5);
        if (gCam.pll2Mode & 0x80000000u) {
            (void)rcgSet(kCamMclk4Rcg, 3, 19, 1, 4); // 24.0 MHz
            (void)rcgSet(kCamMclk1Rcg, 3, 19, 1, 4); // 24.0 MHz
        } else {
            (void)rcgSet(kCamMclk4Rcg, 0, 1);        // 19.2 MHz fallback
            (void)rcgSet(kCamMclk1Rcg, 0, 1);
        }

        (void)cbcrEnable(gCam.camcc, kCamCpasAhbCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCoreAhbCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCpasFastAhbCb, true);
        (void)cbcrEnable(gCam.camcc, kCamNocXoCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamNocDcdXoCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamNocAxiRtCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamNocAxiNrtCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCsidCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamIcpAhbCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamIcpCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCci0Cbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCsi1TimerCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCsiphy1Cbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCsi4TimerCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCsiphy4Cbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamIfeLiteAhbCb, true);
        (void)cbcrEnable(gCam.camcc, kCamCpasIfeLiteCb, true);
        (void)cbcrEnable(gCam.camcc, kCamIfeLiteCsidCb, true);
        (void)cbcrEnable(gCam.camcc, kCamIfeLiteCphyCb, true);
        (void)cbcrEnable(gCam.camcc, kCamIfeLiteCbcr, true);

        gCam.nocRcgCmd  = rd(gCam.camcc, kCamNocAxiRtRcg);
        gCam.nocRcgCfg  = rd(gCam.camcc, kCamNocAxiRtRcg + 4u);
        gCam.nocRtCbcr  = rd(gCam.camcc, kCamNocAxiRtCbcr);
        gCam.nocNrtCbcr = rd(gCam.camcc, kCamNocAxiNrtCbcr);
        gCam.icpCbcr    = rd(gCam.camcc, kCamIcpCbcr);

        // 6b. CPAS / CAMNOC Q-channel handshake (cam_cpastop_hw.c:1148 & cpastop_v880_100.h:1273-1340)
        // With cam_cc_icp_clk enabled, force Q-channel ON (0x5C=1) and wait for QACCEPTN (0x60 BIT(0)=1)
        gCam.qchBefore = rd(gCam.cpas, 0x0060u);
        wr(gCam.cpas, 0x005cu, 0x1u);
        gCam.qchCtrl = rd(gCam.cpas, 0x005cu);
        for (unsigned i = 0; i < 5000; ++i) {
            gCam.qchAfter = rd(gCam.cpas, 0x0060u);
            if (gCam.qchAfter & 0x1u) break;
            IODelay(10);
        }

        // 7. Select MainCamera over AON for CSIPHY4 / MCLK4 (cpastop 0x1e0 / 0x1e4)
        upd(gCam.cpas, 0x01e0u, (1u << 0) | (1u << 8), 0u);
        upd(gCam.cpas, 0x01e4u, (1u << 0) | (1u << 8), 0u);
        gCam.aonSel0      = rd(gCam.cpas, 0x01e0u);
        gCam.aonSel1      = rd(gCam.cpas, 0x01e4u);
        gCam.cpasVer      = rd(gCam.cpas, 0x0000u);
        gCam.cciVer       = rd(gCam.cci0, kCciHwVersion);
        gCam.csidLite0Ver = rd(gCam.ifeLite0, 0x0000u);
        gCam.vfeLite0Ver  = rd(gCam.ifeLite0, 0x1000u);

        // 8. CCI0 pins + reset + timing
        setPinMux(0, 1, 3, 0, false); // gpio113 cci_i2c_sda0
        setPinMux(1, 1, 3, 0, false); // gpio114 cci_i2c_scl0
        setPinMux(2, 1, 3, 0, false); // gpio115 cci_i2c_sda1
        setPinMux(3, 1, 3, 0, false); // gpio116 cci_i2c_scl1
        if (!cciReset()) { gCam.err = -9; return false; }
        cciConfigureTiming(0);
        cciConfigureTiming(1);
        gCam.clocksInit = true;
    }
    return true;
}

extern "C" bool opd2404_usb_active(void) __attribute__((weak_import));

static bool powerSensors(bool on, bool withCsiphyLdos)
{
    if (on) {
        setGpioOut(5, false); // gpio7  front RST2 low
        setGpioOut(7, false); // gpio82 rear  RST1 low
        if (withCsiphyLdos) {
            if (!setVrmLdo(gCam.ldoAddr[3], 900u, true)) return false;  // ldoi2 csi_0p9
            if (!setVrmLdo(gCam.ldoAddr[4], 1200u, true)) return false; // ldoi3 csi_1p2
            IOSleep(1);
        }
        if (!setVrmLdo(gCam.ldoAddr[0], 1800u, true)) return false; // ldob4 VIO
        IOSleep(2);
        if (!setVrmLdo(gCam.ldoAddr[1], 2800u, true)) return false; // ldob16 VANA
        IOSleep(2);
        if (!setVrmLdo(gCam.ldoAddr[2], 1200u, true)) return false; // ldog2 VDIG
        IOSleep(2);
        setGpioOut(5, true);
        setGpioOut(7, true);
        IOSleep(2);
        setPinMux(4, 1, 0, 1, false); // gpio104 cam_aon_mclk4
        setPinMux(6, 1, 0, 1, false); // gpio101 cam_mclk (mclk1)
        (void)cbcrEnable(gCam.camcc, kCamMclk4Cbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamMclk1Cbcr, true);
        IOSleep(8);
        return true;
    } else {
        (void)cbcrEnable(gCam.camcc, kCamMclk4Cbcr, false);
        (void)cbcrEnable(gCam.camcc, kCamMclk1Cbcr, false);
        setPinMux(4, 1, 1, 1, false);
        setPinMux(6, 1, 1, 1, false);
        setGpioOut(5, false);
        setGpioOut(7, false);
        IOSleep(2);
        (void)setVrmLdo(gCam.ldoAddr[2], 0, false);
        IOSleep(1);
        (void)setVrmLdo(gCam.ldoAddr[1], 0, false);
        IOSleep(1);
        (void)setVrmLdo(gCam.ldoAddr[0], 0, false);
        if (withCsiphyLdos) {
            // ldoi3 (1.2V) is shared with SM8650 USB PHYs (hsphy vdda12 + ssphy core) and
            // is proxy-consumer-enabled in stock FDT; do not turn it off while USB is active.
            if (!opd2404_usb_active || !opd2404_usb_active()) {
                (void)setVrmLdo(gCam.ldoAddr[4], 0, false);
            }
            (void)setVrmLdo(gCam.ldoAddr[3], 0, false);
        }
        return true;
    }
}

static void csiphyStart4LaneDphy(const Window &phy, uint8_t settleCnt)
{
    // Exact cam_csiphy_core.c CAM_START_DEV order (v2.2.0):
    // 1. reset_enter
    wr(phy, 0x1000u, 0x01u);
    IODelay(5);

    // 2. lane_enable: DPHY_LANE_0(b0) | DPHY_LANE_1(b2) | DPHY_LANE_2(b4) | DPHY_LANE_3(b6) | DPHY_CLK_LN(b7) = 0xD5
    wr(phy, 0x1014u, 0xd5u);

    // 3. csiphy_common_reg_2_2_0
    wr(phy, 0x1084u, 0x00u);
    wr(phy, 0x108cu, 0x00u);
    IODelay(2);
    wr(phy, 0x101cu, 0x7au);
    wr(phy, 0x1018u, 0x01u);

    // 4. csiphy_2ph_v2_2_0_reg (all clock + 4 data lanes)
    for (size_t i = 0; i < sizeof(kCsiphy2phV220) / sizeof(kCsiphy2phV220[0]); ++i) {
        const auto &r = kCsiphy2phV220[i];
        uint32_t v = r.data;
        if (r.type == kCsiphySettleLo) v = settleCnt;
        else if (r.type == kCsiphySkewCal) v = 0x00u;
        wr(phy, r.addr, v);
        if (r.delayUs) IODelay(r.delayUs);
    }

    // 5. release_from_reset_state (2PH D-PHY = 0x02) AFTER lane configuration!
    wr(phy, 0x1000u, 0x02u);
    IODelay(5);
}

static void csiphyStop(const Window &phy)
{
    wr(phy, 0x1014u, 0x00u);
    wr(phy, 0x1000u, 0x01u);
    IODelay(2);
    wr(phy, 0x1018u, 0x00u);
}

static int32_t runCaptureTest(uint32_t sensorSel)
{
    // sensorSel:
    //   1 = Front SC820CS (1632x1224, line-based WM0)
    //   2 = Rear  SC1320CS (1920x1080, line-based WM0)
    //   3 = Front SC820CS (3264x2448 Mode0, frame-based WM0)
    //   4 = Rear  SC1320CS (1920x1080, frame-based WM0)
    const bool rear = (sensorSel == 2u || sensorSel == 4u);
    const bool frameBased = (sensorSel == 4u);
    const bool frontMode0 = (sensorSel == 3u);
    CaptureStats st{};
    st.sensor = sensorSel;
    st.width  = rear ? 1920u : (frontMode0 ? 3264u : 1632u);
    st.height = rear ? 1080u : (frontMode0 ? 2448u : 1224u);
    st.stride = rear ? 2400u : (frontMode0 ? 4080u : 2048u); // ALIGNUP(width * 5 / 4, 16)

    IOLockLock(gCam.lock);

    if (!setupCamSmmu()) { st.rc = -20; gCam.lastCap = st; IOLockUnlock(gCam.lock); return st.rc; }
    if (!allocDmaBuffer()) { st.rc = -21; gCam.lastCap = st; IOLockUnlock(gCam.lock); return st.rc; }
    if (!ensureSubsysReady()) { st.rc = -22; gCam.lastCap = st; IOLockUnlock(gCam.lock); return st.rc; }
    if (!powerSensors(true, true)) { st.rc = -23; gCam.lastCap = st; IOLockUnlock(gCam.lock); return st.rc; }

    // Clear any stale Apps SMMU global/CB fault flags before capture
    const uint32_t cbOff = (gCam.smmuPages + gCam.smmuBank) * 4096u;
    wr(gCam.smmu, 0x48u, 0xffffffffu);
    wr(gCam.smmu, cbOff + 0x58u, 0xffffffffu);

    st.dmaPa = gCam.dmaPa[0];
    const uint32_t frameBytes = frameBased ? (3u * 1024u * 1024u) : (st.stride * st.height);
    const uint32_t clearBytes = gCam.dmaSlotSize;
    memset(gCam.dmaVa[0], 0x5Au, clearBytes);
    cacheInvalidate(gCam.dmaVa[0], clearBytes);

    // 1. Configure CSIPHY (CSIPHY4 front / CSIPHY1 rear)
    const Window &phy = rear ? gCam.csiphy1 : gCam.csiphy4;
    const uint32_t phyIdx = rear ? 1u : 4u;
    const uint8_t settle = rear ? 0x14u : 0x28u;
    csiphyStart4LaneDphy(phy, settle);

    // 2. Configure CSID-lite0 (0xaccb000): SW reset
    const Window &ife = gCam.ifeLite0;
    wr(ife, 0x0200u, 0u); // CSI2 RX cfg0 off
    wr(ife, 0x0204u, 0u); // CSI2 RX cfg1 off
    wr(ife, 0x000cu, (1u << 4) | 1u); // complete CSID, immediate
    wr(ife, 0x0010u, 2u);             // SW reset
    for (unsigned i = 0; i < 2000; ++i) {
        if (rd(ife, 0x007cu) & 1u) break;
        IODelay(5);
    }
    wr(ife, 0x0084u, 0xffffffffu);
    wr(ife, 0x0094u, 0xffffffffu);
    wr(ife, 0x00a4u, 0xffffffffu);
    wr(ife, 0x00f4u, 0xffffffffu);
    wr(ife, 0x0014u, 1u); // global IRQ clear

    // Override VFE-lite0 clock gating so WM0 is never clock-gated
    wr(ife, 0x1014u, 0xffffffffu); // core_cgc_ovd_0
    wr(ife, 0x1018u, 0xffffffffu); // ahb_cgc_ovd
    wr(ife, 0x1208u, 0xffffffffu); // bus cgc_ovd
    wr(ife, 0x102cu, 0xffffffffu); // top irq0 clear
    wr(ife, 0x1030u, 0xffffffffu); // top irq1 clear
    wr(ife, 0x1038u, 1u);          // top global irq clear
    wr(ife, 0x1024u, 0xffffffffu); // top irq0 mask

    // 3. Configure CSID-lite0 RDI0 path (RAW10 DT=0x2B, VC=0, payload-only decode_fmt=0xF)
    const uint32_t rdi0Cfg0 = (0u << 22) | (0x2bu << 16) | (0xfu << 12) |
                              (1u << 6) | (2u << 8) | (1u << 31);
    wr(ife, 0x0500u, rdi0Cfg0);
    wr(ife, 0x0510u, (1u << 3)); // format_measure_en = 1
    wr(ife, 0x0514u, 0x9u);      // err_recovery_cfg0
    wr(ife, 0x0580u, 0x3u);      // format_measure_cfg0: pixel & line measure enable
    wr(ife, 0x0504u, 1u);        // rdi0_ctrl: RESUME_FRAME_BOUNDARY = 1

    // 4. Configure VFE-lite0 RDI0 Write Master 0 (+0x1400, 36-bit expanded memory >> 8)
    wr(ife, 0x1220u, 0xffffffffu);
    wr(ife, 0x1230u, 1u);
    wr(ife, 0x1218u, 0xffffffffu);
    wr(ife, 0x1260u, 0xffffffffu);
    wr(ife, 0x1404u, uint32_t(gCam.dmaPa[0] >> 8));    // image_addr (36-bit >> 8)
    wr(ife, 0x1470u, uint32_t(gCam.dmaPa[0] & 0xffu)); // addr_cfg (low 8 bits)
    wr(ife, 0x1408u, uint32_t(frameBytes >> 8));       // frame_incr (>> 8)
    if (frameBased) {
        wr(ife, 0x140cu, 0x0000ffffu);                 // frame-based: width=0xffff, height=0
        wr(ife, 0x1410u, 0u);
        wr(ife, 0x1414u, 0x0000ffffu);                 // frame-based: stride=0xffff
    } else {
        wr(ife, 0x140cu, (st.height << 16) | (st.stride / 16u)); // image_cfg_0: height | width_in_16B
        wr(ife, 0x1410u, 0u);                          // image_cfg_1: h_init = 0
        wr(ife, 0x1414u, st.stride);                   // image_cfg_2: stride bytes
    }
    wr(ife, 0x1418u, 0u);                              // packer_cfg: PLAIN_128 (0)
    wr(ife, 0x1460u, 0u);                              // disable mmu_prefetch in bypass
    wr(ife, 0x1488u, 11u << 8);                        // debug_status_cfg (constraint error monitor)
    wr(ife, 0x1400u, frameBased ? ((1u << 16) | 1u) : 1u); // cfg: frame-based or line-based WM enable

    // 5. Latch CSID-lite0 RUP/AUP + enable CSI2 RX
    wr(ife, 0x0080u, 0xffffffffu);
    wr(ife, 0x0090u, 0xffffffffu);
    wr(ife, 0x00a0u, 0xffffffffu);
    wr(ife, 0x00f0u, 0xffffffffu);
    wr(ife, 0x0018u, 0x00100010u); // RDI0 RUP + AUP

    const uint32_t rxCfg0 = (3u << 0) | (0x3210u << 4) | ((phyIdx + 1u) << 20); // 4-lane D-PHY
    wr(ife, 0x0200u, rxCfg0);
    wr(ife, 0x0204u, (1u << 6) | (1u << 0)); // MISR + ECC
    wr(ife, 0x0018u, 0x00100010u); // re-issue RUP + AUP after RX enable

    // 6. Program sensor init + resolution mode + streamOn over CCI0
    const unsigned master = rear ? 1u : 0u;
    const uint8_t sid7 = rear ? 0x36u : uint8_t(gCam.frontSid ? gCam.frontSid : 0x10u);
    if (rear) {
        st.writeFails += cciWriteTable(master, sid7, kSc1320csInit, sizeof(kSc1320csInit) / sizeof(kSc1320csInit[0]));
        st.writeFails += cciWriteTable(master, sid7, kSc1320csMode1920x1080, sizeof(kSc1320csMode1920x1080) / sizeof(kSc1320csMode1920x1080[0]));
        st.writeFails += cciWriteTable(master, sid7, kSc1320csStreamOn, sizeof(kSc1320csStreamOn) / sizeof(kSc1320csStreamOn[0]));
    } else {
        st.writeFails += cciWriteTable(master, sid7, kSc820csInit, sizeof(kSc820csInit) / sizeof(kSc820csInit[0]));
        if (frontMode0)
            st.writeFails += cciWriteTable(master, sid7, kSc820csMode3264x2448, sizeof(kSc820csMode3264x2448) / sizeof(kSc820csMode3264x2448[0]));
        else
            st.writeFails += cciWriteTable(master, sid7, kSc820csMode1632x1224, sizeof(kSc820csMode1632x1224) / sizeof(kSc820csMode1632x1224[0]));
        st.writeFails += cciWriteTable(master, sid7, kSc820csStreamOn, sizeof(kSc820csStreamOn) / sizeof(kSc820csStreamOn[0]));
    }

    // 7. Poll for frames up to 500 ms
    for (unsigned ms = 0; ms < 500 && st.bufDoneCnt < 6; ++ms) {
        const uint32_t rxIrq  = rd(ife, 0x009cu);
        const uint32_t rdiIrq = rd(ife, 0x00ecu);
        const uint32_t bdIrq  = rd(ife, 0x008cu);
        const uint32_t busIrq = rd(ife, 0x1228u);
        if (rxIrq)  { st.rxIrqSeen  |= rxIrq;  wr(ife, 0x00a4u, rxIrq); }
        if (rdiIrq) {
            st.rdiIrqSeen |= rdiIrq;
            if (rdiIrq & 0x10u) st.sofCnt++;
            if (rdiIrq & 0x08u) st.eofCnt++;
            wr(ife, 0x00f4u, rdiIrq);
        }
        if (bdIrq)  { st.bufDoneCnt++; wr(ife, 0x0094u, bdIrq); }
        if (busIrq) {
            st.busIrqSeen |= busIrq;
            if ((busIrq & 0x2u) && !bdIrq) st.bufDoneCnt++; // COMP_GRP_1 done (RDI0)
            wr(ife, 0x1220u, busIrq);
            wr(ife, 0x1230u, 1u);
        }
        if (rxIrq || rdiIrq || bdIrq) {
            wr(ife, 0x0014u, 1u);
            if (rdiIrq & 0x10u) {
                // Re-arm RDI0 address & RUP/AUP for next frame
                wr(ife, 0x1404u, uint32_t(gCam.dmaPa[0] >> 8));
                wr(ife, 0x0018u, 0x00100010u);
            }
        }
        IOSleep(1);
    }

    st.pktsRcvd      = rd(ife, 0x0240u);
    st.meas0         = rd(ife, 0x0588u);
    st.meas1         = rd(ife, 0x058cu);
    st.vfeAddrStatus = rd(ife, 0x1478u);
    st.vfeOverflow   = rd(ife, 0x1268u);
    st.vfeViolation  = rd(ife, 0x1264u);
    st.vfeDbg0       = rd(ife, 0x148cu);
    st.vfeDbg1       = rd(ife, 0x1490u);
    st.busDbg        = rd(ife, 0x12f4u);
    st.wmAddrRb      = rd(ife, 0x1404u);
    st.wmCfgRb       = rd(ife, 0x1400u);
    st.vfeTopIrq     = rd(ife, 0x101cu);
    st.smmuGfsr      = rd(gCam.smmu, 0x48u);
    st.smmuGfsynr1   = rd(gCam.smmu, 0x54u);
    st.smmuCbFsr     = rd(gCam.smmu, cbOff + 0x58u);
    st.phySt0        = rd(phy, 0x00c0u);
    st.phySt1        = rd(phy, 0x00c4u);
    st.phySt2        = rd(phy, 0x1014u);
    st.phyClkRb      = (rd(gCam.camcc, rear ? kCamCsiphy1Cbcr : kCamCsiphy4Cbcr) & 0xffffu) |
                       ((rd(gCam.camcc, rear ? kCamCsi1TimerCbcr : kCamCsi4TimerCbcr) & 0xffffu) << 16);
    {
        uint8_t r0 = 0xffu, r1 = 0xffu, r2 = 0xffu;
        (void)cciRead16(master, sid7, 0x0100u, &r0, 1, nullptr);
        (void)cciRead16(master, sid7, 0x36e9u, &r1, 1, nullptr);
        (void)cciRead16(master, sid7, 0x301fu, &r2, 1, nullptr);
        st.sensRb = (uint32_t(r0) << 16) | (uint32_t(r1) << 8) | uint32_t(r2);
    }

    // 8. Stop sensor + VFE + CSID + CSIPHY + power down cleanly
    if (rear)
        (void)cciWriteTable(master, sid7, kSc1320csStreamOff, sizeof(kSc1320csStreamOff) / sizeof(kSc1320csStreamOff[0]));
    else
        (void)cciWriteTable(master, sid7, kSc820csStreamOff, sizeof(kSc820csStreamOff) / sizeof(kSc820csStreamOff[0]));
    IOSleep(2);
    wr(ife, 0x1400u, 0u); // VFE WM0 off
    wr(ife, 0x0200u, 0u); // CSID RX off
    wr(ife, 0x0500u, 0u); // CSID RDI0 off
    csiphyStop(phy);
    (void)powerSensors(false, true);

    // 9. Inspect captured RAW10 DMA buffer
    cacheInvalidate(gCam.dmaVa[0], clearBytes);
    uint32_t changed = 0, pmin = 255, pmax = 0, csum = 0;
    uint64_t psum = 0;
    uint32_t samples = 0;
    const uint32_t scanH = frontMode0 ? 1080u : st.height;
    const uint32_t scanW = frontMode0 ? 1920u : st.width;
    for (uint32_t y = 0; y < scanH; y += 4) {
        const uint8_t *row = gCam.dmaVa[0] + size_t(y) * st.stride;
        for (uint32_t x = 0; x < (scanW * 5u) / 4u; x += 5) {
            const uint8_t b = row[x]; // MSBs of RAW10 pixel
            if (b != 0x5Au) ++changed;
            if (b < pmin) pmin = b;
            if (b > pmax) pmax = b;
            psum += b;
            csum = csum * 33u + b;
            ++samples;
        }
    }
    st.changedBytes = changed;
    st.pixMin = samples ? pmin : 0;
    st.pixMax = samples ? pmax : 0;
    st.pixAvg = samples ? uint32_t(psum / samples) : 0;
    st.checksum = csum;
    st.rc = (st.changedBytes > 1000 && (st.eofCnt > 0 || st.bufDoneCnt > 0)) ? 0 : -EIO;

    gCam.lastCap = st;
    IOLockUnlock(gCam.lock);
    return st.rc;
}

// sRGB-like gamma 2.2 LUT for natural 8-bit luma/chroma from linear RAW10 MSBs
static const uint8_t kGammaLut[256] = {
      0,  21,  28,  34,  39,  43,  46,  50,  53,  56,  59,  61,  64,  66,  68,  70,
     72,  74,  76,  78,  80,  82,  84,  85,  87,  89,  90,  92,  93,  95,  96,  98,
     99, 100, 102, 103, 104, 106, 107, 108, 109, 111, 112, 113, 114, 115, 116, 118,
    119, 120, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134,
    135, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 145, 146, 147, 148, 149,
    150, 151, 151, 152, 153, 154, 155, 156, 156, 157, 158, 159, 160, 160, 161, 162,
    163, 164, 164, 165, 166, 167, 167, 168, 169, 170, 170, 171, 172, 172, 173, 174,
    175, 175, 176, 177, 177, 178, 179, 179, 180, 181, 181, 182, 183, 183, 184, 185,
    185, 186, 187, 187, 188, 189, 189, 190, 191, 191, 192, 192, 193, 194, 194, 195,
    196, 196, 197, 197, 198, 199, 199, 200, 200, 201, 202, 202, 203, 203, 204, 205,
    205, 206, 206, 207, 207, 208, 209, 209, 210, 210, 211, 211, 212, 212, 213, 214,
    214, 215, 215, 216, 216, 217, 217, 218, 218, 219, 219, 220, 221, 221, 222, 222,
    223, 223, 224, 224, 225, 225, 226, 226, 227, 227, 228, 228, 229, 229, 230, 230,
    231, 231, 232, 232, 233, 233, 234, 234, 235, 235, 236, 236, 237, 237, 238, 238,
    239, 239, 240, 240, 241, 241, 242, 242, 243, 243, 244, 244, 245, 245, 245, 246,
    246, 247, 247, 248, 248, 249, 249, 250, 250, 251, 251, 252, 252, 253, 253, 255
};

static inline uint8_t clampU8(int32_t v)
{
    return v < 0 ? 0u : (v > 255 ? 255u : uint8_t(v));
}

static inline uint8_t raw10Msb(const uint8_t *row, uint32_t x)
{
    return row[(x >> 2) * 5u + (x & 3u)];
}

static void applySmartSensAe(bool rear, unsigned master, uint8_t sid7, uint32_t expLines, uint32_t gainX64)
{
    // Factory-verified SmartSens SC1320CS (Rear) & SC820CS (Front) exposure + gain encoding
    // from com.qti.sensor.sc1320cs.so and com.qti.sensor.sc820cs.so:
    //   Exposure (half-lines = expLines * 2):
    //     0x3e00 = (expLines >> 11) & 0xff
    //     0x3e01 = (expLines >>  3) & 0xff
    //     0x3e02 = (expLines <<  5) & 0xe0
    //   Gain (gainX1024 = gainX64 * 16, table: 1x=0x00, 2x=0x08, 4x=0x09, 8x=0x0b, 16x=0x0f):
    //     SC1320CS Rear : coarse -> 0x3e09, fine (0x80..0xff) -> 0x3e07
    //     SC820CS  Front: coarse -> 0x3e08, fine (0x80..0xff) -> 0x3e07
    (void)cciWrite16(master, sid7, 0x3e00u, uint8_t((expLines >> 11) & 0xffu));
    (void)cciWrite16(master, sid7, 0x3e01u, uint8_t((expLines >> 3) & 0xffu));
    (void)cciWrite16(master, sid7, 0x3e02u, uint8_t((expLines << 5) & 0xe0u));

    uint32_t g10 = gainX64 * 16u; // 1.0x = 1024
    if (g10 < 1024u) g10 = 1024u;
    if (g10 > 16384u) g10 = 16384u;
    uint8_t coarse = 0x00u;
    uint32_t div = 1024u;
    if (g10 >= 16384u)     { coarse = 0x0fu; div = 16384u; }
    else if (g10 >= 8192u) { coarse = 0x0bu; div = 8192u;  }
    else if (g10 >= 4096u) { coarse = 0x09u; div = 4096u;  }
    else if (g10 >= 2048u) { coarse = 0x08u; div = 2048u;  }
    uint32_t fine = (g10 << 7) / div;
    if (fine < 0x80u) fine = 0x80u;
    if (fine > 0xffu) fine = 0xffu;
    (void)cciWrite16(master, sid7, rear ? 0x3e09u : 0x3e08u, coarse);
    (void)cciWrite16(master, sid7, 0x3e07u, uint8_t(fine));
}

static void debayerRaw10ToYuy2(const uint8_t *raw, uint32_t srcW, uint32_t srcH, uint32_t stride,
                               bool mirrorX, uint8_t *dstYuy2)
{
    // Center-crop to 16:9 if source is 4:3 (e.g. Front 1632x1224 -> crop 1632x918)
    uint32_t cropH = (srcW * 9u) / 16u;
    if (cropH > srcH) cropH = srcH;
    cropH &= ~1u;
    const uint32_t yOff = ((srcH - cropH) / 2u) & ~1u;
    const uint32_t rGain = (gCam.awbRGain * gCam.ispGain) >> 8;
    const uint32_t gGain = gCam.ispGain;
    const uint32_t bGain = (gCam.awbBGain * gCam.ispGain) >> 8;

    uint64_t sumR = 0, sumG = 0, sumB = 0;
    uint32_t statN = 0;
    uint32_t yMin = 255u, yMax = 0u;

    for (uint32_t oy = 0; oy < kOpdCamOutHeight; ++oy) {
        const uint32_t sy = (yOff + (oy * cropH) / kOpdCamOutHeight) & ~1u;
        const uint8_t *row0 = raw + size_t(sy) * stride;
        const uint8_t *row1 = row0 + stride;
        uint8_t *out = dstYuy2 + size_t(oy) * kOpdCamOutWidth * 2u;
        const bool sampleRow = ((oy & 15u) == 0u);

        for (uint32_t ox = 0; ox < kOpdCamOutWidth; ox += 2u) {
            int32_t r2[2], g2[2], b2[2];
            for (uint32_t k = 0; k < 2u; ++k) {
                const uint32_t dx = mirrorX ? (kOpdCamOutWidth - 1u - (ox + k)) : (ox + k);
                const uint32_t sx = ((dx * srcW) / kOpdCamOutWidth) & ~1u;
                // BGGR Bayer 2x2 quad: (0,0)=B, (1,0)=Gb, (0,1)=Gr, (1,1)=R
                int32_t bVal = int32_t(raw10Msb(row0, sx)) - 16;
                int32_t gVal = (int32_t(raw10Msb(row0, sx + 1u)) + int32_t(raw10Msb(row1, sx)) - 32) >> 1;
                int32_t rVal = int32_t(raw10Msb(row1, sx + 1u)) - 16;
                if (bVal < 0) bVal = 0;
                if (gVal < 0) gVal = 0;
                if (rVal < 0) rVal = 0;

                if (sampleRow && k == 0 && ((ox & 31u) == 0u)) {
                    sumR += uint32_t(rVal);
                    sumG += uint32_t(gVal);
                    sumB += uint32_t(bVal);
                    ++statN;
                }

                r2[k] = kGammaLut[clampU8((rVal * int32_t(rGain)) >> 8)];
                g2[k] = kGammaLut[clampU8((gVal * int32_t(gGain)) >> 8)];
                b2[k] = kGammaLut[clampU8((bVal * int32_t(bGain)) >> 8)];
            }

            // BT.601 full-range RGB -> YUY2 (Y0 U Y1 V)
            const int32_t y0 = (77 * r2[0] + 150 * g2[0] + 29 * b2[0]) >> 8;
            const int32_t y1 = (77 * r2[1] + 150 * g2[1] + 29 * b2[1]) >> 8;
            const int32_t rm = (r2[0] + r2[1]) >> 1;
            const int32_t gm = (g2[0] + g2[1]) >> 1;
            const int32_t bm = (b2[0] + b2[1]) >> 1;
            const int32_t u  = ((-43 * rm - 85 * gm + 128 * bm) >> 8) + 128;
            const int32_t v  = ((128 * rm - 107 * gm - 21 * bm) >> 8) + 128;

            out[ox * 2u + 0u] = clampU8(y0);
            out[ox * 2u + 1u] = clampU8(u);
            out[ox * 2u + 2u] = clampU8(y1);
            out[ox * 2u + 3u] = clampU8(v);
            if (sampleRow && ((ox & 31u) == 0u)) {
                const uint32_t cy = clampU8(y0);
                if (cy < yMin) yMin = cy;
                if (cy > yMax) yMax = cy;
            }
        }
    }

    // Smooth Grey-World AWB + Auto-Exposure + Low-Light ISP Gain update
    if (statN > 32u) {
        const uint32_t mR = uint32_t(sumR / statN);
        const uint32_t mG = uint32_t(sumG / statN);
        const uint32_t mB = uint32_t(sumB / statN);
        gCam.streamMeanR = mR;
        gCam.streamMeanG = mG;
        gCam.streamMeanB = mB;
        gCam.streamYMin = yMin;
        gCam.streamYMax = yMax;
        if (mR > 2u && mG > 2u && mB > 2u) {
            uint32_t tgtR = (mG * 256u) / mR;
            uint32_t tgtB = (mG * 256u) / mB;
            if (tgtR < 192u) tgtR = 192u; else if (tgtR > 580u) tgtR = 580u;
            if (tgtB < 192u) tgtB = 192u; else if (tgtB > 620u) tgtB = 620u;
            gCam.awbRGain = (gCam.awbRGain * 3u + tgtR) >> 2;
            gCam.awbBGain = (gCam.awbBGain * 3u + tgtB) >> 2;
        }
        // Target post-ISP linear green ~50 (maps to ~138 mid-grey after gamma 2.2)
        const uint32_t effG = (mG * gCam.ispGain) >> 8;
        const uint32_t maxExp = (gCam.streamCamIdx == kOpdCamRear) ? 3100u : 2420u;
        if (effG < 34u) {
            if (gCam.streamExpLines < maxExp)
                gCam.streamExpLines = (gCam.streamExpLines * 5u) / 4u + 32u;
            else if (gCam.streamGainCode < 1024u)
                gCam.streamGainCode = (gCam.streamGainCode * 5u) / 4u + 16u;
            else if (gCam.ispGain < 768u)
                gCam.ispGain = (gCam.ispGain * 9u) / 8u + 8u;
        } else if (effG > 72u) {
            if (gCam.ispGain > 256u)
                gCam.ispGain = (gCam.ispGain * 7u) / 8u;
            else if (gCam.streamGainCode > 64u)
                gCam.streamGainCode = (gCam.streamGainCode * 4u) / 5u;
            else if (gCam.streamExpLines > 32u)
                gCam.streamExpLines = (gCam.streamExpLines * 4u) / 5u;
            if (gCam.ispGain < 256u) gCam.ispGain = 256u;
            if (gCam.streamGainCode < 64u) gCam.streamGainCode = 64u;
            if (gCam.streamExpLines < 24u) gCam.streamExpLines = 24u;
        }
        if (gCam.streamExpLines > maxExp) gCam.streamExpLines = maxExp;
        if (gCam.streamGainCode > 1024u) gCam.streamGainCode = 1024u;
        if (gCam.ispGain > 768u) gCam.ispGain = 768u;
    }
}

static void streamCaptureLoop(void *, wait_result_t)
{
    uint32_t writeSlot = 0;
    uint32_t lastAppliedExp = gCam.streamExpLines;
    uint32_t lastAppliedGain = gCam.streamGainCode;
    uint32_t frameTick = 0;
    const bool rear = (gCam.streamCamIdx == kOpdCamRear);
    const unsigned master = rear ? 1u : 0u;
    const uint8_t sid7 = rear ? 0x36u : 0x10u;
    const Window &ife = gCam.ifeLite0;

    while (!__atomic_load_n(&gCam.streamStopReq, __ATOMIC_ACQUIRE)) {
        const uint32_t rxIrq  = rd(ife, 0x009cu);
        const uint32_t rdiIrq = rd(ife, 0x00ecu);
        const uint32_t bdIrq  = rd(ife, 0x008cu);
        const uint32_t busIrq = rd(ife, 0x1228u);

        if (rxIrq)  wr(ife, 0x00a4u, rxIrq);
        if (rdiIrq) wr(ife, 0x00f4u, rdiIrq);
        if (bdIrq)  wr(ife, 0x0094u, bdIrq);
        if (busIrq) {
            wr(ife, 0x1220u, busIrq);
            wr(ife, 0x1230u, 1u);
        }
        if (rxIrq || rdiIrq || bdIrq)
            wr(ife, 0x0014u, 1u);

        if ((rdiIrq & 0x08u) || bdIrq || (busIrq & 0x2u)) {
            // Frame completed into writeSlot -> publish as readySlot and flip to other slot
            __atomic_store_n(&gCam.streamReadySlot, writeSlot, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gCam.streamSeq, 1u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gCam.streamFramesOk, 1u, __ATOMIC_RELAXED);
            writeSlot ^= 1u;
            const uint64_t nextPa = gCam.dmaPa[writeSlot];
            wr(ife, 0x1404u, uint32_t(nextPa >> 8));
            wr(ife, 0x1470u, uint32_t(nextPa & 0xffu));
            wr(ife, 0x0018u, 0x00100010u);

            if ((++frameTick & 1u) == 0u) {
                const uint32_t wantExp = gCam.streamExpLines;
                const uint32_t wantGain = gCam.streamGainCode;
                if (wantExp != lastAppliedExp || wantGain != lastAppliedGain) {
                    applySmartSensAe(rear, master, sid7, wantExp, wantGain);
                    lastAppliedExp = wantExp;
                    lastAppliedGain = wantGain;
                }
            }
        } else if (rdiIrq & 0x10u) {
            // SOF without prior EOF: re-arm RUP/AUP for current slot
            const uint64_t curPa = gCam.dmaPa[writeSlot];
            wr(ife, 0x1404u, uint32_t(curPa >> 8));
            wr(ife, 0x1470u, uint32_t(curPa & 0xffu));
            wr(ife, 0x0018u, 0x00100010u);
        }
        IOSleep(2);
    }

    __atomic_store_n(&gCam.streamThreadExited, true, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

static bool bringUpSubsysForProbe()
{
    IOLockLock(gCam.lock);
    gCam.stage = 1;
    if (!ensureSubsysReady()) { IOLockUnlock(gCam.lock); return false; }

    gCam.stage = 10;
    if (!powerSensors(true, false)) { gCam.err = -10; IOLockUnlock(gCam.lock); return false; }

    // Probe Front SC820CS on Master 0 (7-bit 0x10, reg 0x3107 -> 0xD154)
    gCam.stage = 11;
    gCam.gpio7Diag = (rd(gCam.gpio[5], 0) & 0xffffu) | ((rd(gCam.gpio[5], 4) & 0xfu) << 16) |
                     ((rd(gCam.gpio[4], 0) & 0xfffu) << 20);
    uint8_t idBuf[2] = {};
    gCam.frontSid = 0x10u;
    gCam.frontRc = cciRead16(0, 0x10u, 0x3107u, idBuf, 2, &gCam.frontIrq);
    if (gCam.frontRc == 0) gCam.frontId = (uint32_t(idBuf[0]) << 8) | idBuf[1];
    gCam.frontPresent = (gCam.frontRc == 0 && gCam.frontId == 0xd154u);

    // Probe Rear SC1320CS on Master 1 (7-bit 0x36, reg 0x3107 -> 0xC658)
    gCam.stage = 12;
    idBuf[0] = idBuf[1] = 0;
    gCam.rearRc = cciRead16(1, 0x36u, 0x3107u, idBuf, 2, &gCam.rearIrq);
    if (gCam.rearRc == 0) gCam.rearId = (uint32_t(idBuf[0]) << 8) | idBuf[1];
    gCam.rearPresent = (gCam.rearRc == 0 && gCam.rearId == 0xc658u);

    // Pre-configure Apps SMMU bypass + two independent 10 MiB ping-pong DMA buffers at boot
    // while physical memory is unfragmented, so on-demand camera opens never fail after long uptime.
    (void)setupCamSmmu();
    (void)allocDmaBuffer();

    // Keep sensors/MCLK/LDOs OFF when idle!
    (void)powerSensors(false, false);
    gCam.stage = 13;
    IOLockUnlock(gCam.lock);
    return true;
}

static void cameraWorker(void *, wait_result_t)
{
    IOSleep(5000);
    (void)bringUpSubsysForProbe();
    // Start Virtual UVC 1.1 USB Host Controller once sensor presence is known & IOUSBHostFamily is ready
    opd2404_uvc_start();
    thread_terminate(current_thread());
}

} // namespace

extern "C" void opd2404_camera_start(void)
{
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    gCam.lock = IOLockAlloc();
    thread_t thr = nullptr;
    if (kernel_thread_start(cameraWorker, nullptr, &thr) == KERN_SUCCESS)
        thread_deallocate(thr);
}

extern "C" bool opd2404_camera_is_present(uint32_t camIdx)
{
    if (camIdx == kOpdCamRear)  return gCam.rearPresent;
    if (camIdx == kOpdCamFront) return gCam.frontPresent;
    return false;
}

extern "C" int opd2404_camera_stream_open(uint32_t camIdx)
{
    if (!gCam.lock || camIdx >= kOpdCamCount) return EINVAL;
    IOLockLock(gCam.lock);
    if (gCam.streamActive) {
        if (gCam.streamCamIdx == camIdx) {
            IOLockUnlock(gCam.lock);
            return 0;
        }
        IOLockUnlock(gCam.lock);
        opd2404_camera_stream_close(gCam.streamCamIdx);
        IOLockLock(gCam.lock);
    }

    if (!setupCamSmmu() || !allocDmaBuffer() || !ensureSubsysReady() || !powerSensors(true, true)) {
        IOLockUnlock(gCam.lock);
        return EIO;
    }

    const bool rear = (camIdx == kOpdCamRear);
    gCam.streamCamIdx = camIdx;
    gCam.streamW      = rear ? 1920u : 3264u;
    gCam.streamH      = rear ? 1080u : 2448u;
    gCam.streamStride = rear ? 2400u : 4080u;
    gCam.streamFrameBytes = gCam.streamStride * gCam.streamH;
    gCam.streamReadySlot = 0;
    gCam.streamSeq = 0;
    gCam.streamExpLines = rear ? 2400u : 2000u;
    gCam.streamGainCode = 256u;
    gCam.ispGain = 256u;
    gCam.awbRGain = 320u;
    gCam.awbBGain = 360u;

    for (unsigned s = 0; s < 2; ++s) {
        memset(gCam.dmaVa[s], 0x10, gCam.streamFrameBytes);
        cacheInvalidate(gCam.dmaVa[s], gCam.streamFrameBytes);
    }

    const Window &phy = rear ? gCam.csiphy1 : gCam.csiphy4;
    const uint32_t phyIdx = rear ? 1u : 4u;
    const uint8_t settle = rear ? 0x14u : 0x28u;
    csiphyStart4LaneDphy(phy, settle);

    const Window &ife = gCam.ifeLite0;
    wr(ife, 0x0200u, 0u);
    wr(ife, 0x0204u, 0u);
    wr(ife, 0x000cu, (1u << 4) | 1u);
    wr(ife, 0x0010u, 2u);
    for (unsigned i = 0; i < 2000; ++i) {
        if (rd(ife, 0x007cu) & 1u) break;
        IODelay(5);
    }
    wr(ife, 0x0084u, 0xffffffffu);
    wr(ife, 0x0094u, 0xffffffffu);
    wr(ife, 0x00a4u, 0xffffffffu);
    wr(ife, 0x00f4u, 0xffffffffu);
    wr(ife, 0x0014u, 1u);

    const uint32_t rdi0Cfg0 = (0u << 22) | (0x2bu << 16) | (0xfu << 12) |
                              (1u << 6) | (2u << 8) | (1u << 31);
    wr(ife, 0x0500u, rdi0Cfg0);
    wr(ife, 0x0510u, (1u << 3));
    wr(ife, 0x0514u, 0x9u);
    wr(ife, 0x0580u, 0x3u);
    wr(ife, 0x0504u, 1u);

    wr(ife, 0x1014u, 0xffffffffu);
    wr(ife, 0x1018u, 0xffffffffu);
    wr(ife, 0x1208u, 0xffffffffu);
    wr(ife, 0x1220u, 0xffffffffu);
    wr(ife, 0x1230u, 1u);
    wr(ife, 0x1218u, 0xffffffffu);
    wr(ife, 0x1260u, 0xffffffffu);
    wr(ife, 0x1404u, uint32_t(gCam.dmaPa[0] >> 8));
    wr(ife, 0x1470u, uint32_t(gCam.dmaPa[0] & 0xffu));
    wr(ife, 0x1408u, uint32_t(gCam.streamFrameBytes >> 8));
    wr(ife, 0x140cu, (gCam.streamH << 16) | (gCam.streamStride / 16u));
    wr(ife, 0x1410u, 0u);
    wr(ife, 0x1414u, gCam.streamStride);
    wr(ife, 0x1418u, 0u);
    wr(ife, 0x1460u, 0u);
    wr(ife, 0x1400u, 1u);

    wr(ife, 0x0080u, 0xffffffffu);
    wr(ife, 0x0090u, 0xffffffffu);
    wr(ife, 0x00a0u, 0xffffffffu);
    wr(ife, 0x00f0u, 0xffffffffu);
    wr(ife, 0x0018u, 0x00100010u);

    const uint32_t rxCfg0 = (3u << 0) | (0x3210u << 4) | ((phyIdx + 1u) << 20);
    wr(ife, 0x0200u, rxCfg0);
    wr(ife, 0x0204u, (1u << 6) | (1u << 0));
    wr(ife, 0x0018u, 0x00100010u);

    const unsigned master = rear ? 1u : 0u;
    const uint8_t sid7 = rear ? 0x36u : 0x10u;
    if (rear) {
        (void)cciWriteTable(master, sid7, kSc1320csInit, sizeof(kSc1320csInit) / sizeof(kSc1320csInit[0]));
        (void)cciWriteTable(master, sid7, kSc1320csMode1920x1080, sizeof(kSc1320csMode1920x1080) / sizeof(kSc1320csMode1920x1080[0]));
        applySmartSensAe(true, master, sid7, gCam.streamExpLines, gCam.streamGainCode);
        (void)cciWriteTable(master, sid7, kSc1320csStreamOn, sizeof(kSc1320csStreamOn) / sizeof(kSc1320csStreamOn[0]));
    } else {
        (void)cciWriteTable(master, sid7, kSc820csInit, sizeof(kSc820csInit) / sizeof(kSc820csInit[0]));
        (void)cciWriteTable(master, sid7, kSc820csMode3264x2448, sizeof(kSc820csMode3264x2448) / sizeof(kSc820csMode3264x2448[0]));
        applySmartSensAe(false, master, sid7, gCam.streamExpLines, gCam.streamGainCode);
        (void)cciWriteTable(master, sid7, kSc820csStreamOn, sizeof(kSc820csStreamOn) / sizeof(kSc820csStreamOn[0]));
    }

    __atomic_store_n(&gCam.streamStopReq, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gCam.streamThreadExited, false, __ATOMIC_RELEASE);
    gCam.streamActive = true;
    thread_t thr = nullptr;
    if (kernel_thread_start(streamCaptureLoop, nullptr, &thr) == KERN_SUCCESS) {
        thread_deallocate(thr);
    } else {
        __atomic_store_n(&gCam.streamThreadExited, true, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gCam.lock);
    return 0;
}

extern "C" int opd2404_camera_stream_grab_yuy2(uint32_t camIdx, uint8_t *dstYuy2, uint32_t *outSeq)
{
    if (!dstYuy2 || camIdx >= kOpdCamCount) return EINVAL;
    if (!gCam.streamActive || gCam.streamCamIdx != camIdx) return ENODEV;

    const uint32_t wantPrev = outSeq ? *outSeq : 0u;
    uint32_t seq = __atomic_load_n(&gCam.streamSeq, __ATOMIC_ACQUIRE);
    for (unsigned wait = 0; wait < 40 && seq == wantPrev && gCam.streamActive; ++wait) {
        IOSleep(2);
        seq = __atomic_load_n(&gCam.streamSeq, __ATOMIC_ACQUIRE);
    }
    if (outSeq) *outSeq = seq;

    if (seq == 0u || !gCam.dmaVa[0] || !gCam.dmaVa[1]) {
        // Warmup dark-neutral frame while sensor emits its first frame
        for (size_t i = 0; i < kOpdCamOutYuy2Bytes; i += 2) {
            dstYuy2[i] = 0x18u;
            dstYuy2[i + 1] = 0x80u;
        }
        return 0;
    }

    const uint32_t slot = __atomic_load_n(&gCam.streamReadySlot, __ATOMIC_ACQUIRE) & 1u;
    uint8_t *raw = gCam.dmaVa[slot];
    cacheInvalidate(raw, gCam.streamFrameBytes);
    // Front selfie camera is horizontally mirrored to match FaceTime/macOS convention
    debayerRaw10ToYuy2(raw, gCam.streamW, gCam.streamH, gCam.streamStride, camIdx == kOpdCamFront, dstYuy2);
    return 0;
}

extern "C" void opd2404_camera_stream_close(uint32_t camIdx)
{
    if (!gCam.lock) return;
    IOLockLock(gCam.lock);
    if (!gCam.streamActive || (camIdx < kOpdCamCount && gCam.streamCamIdx != camIdx)) {
        IOLockUnlock(gCam.lock);
        return;
    }
    __atomic_store_n(&gCam.streamStopReq, true, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 200; ++i) {
        if (__atomic_load_n(&gCam.streamThreadExited, __ATOMIC_ACQUIRE)) break;
        IOSleep(2);
    }
    const bool rear = (gCam.streamCamIdx == kOpdCamRear);
    const unsigned master = rear ? 1u : 0u;
    const uint8_t sid7 = rear ? 0x36u : 0x10u;
    const Window &phy = rear ? gCam.csiphy1 : gCam.csiphy4;
    const Window &ife = gCam.ifeLite0;

    if (rear)
        (void)cciWriteTable(master, sid7, kSc1320csStreamOff, sizeof(kSc1320csStreamOff) / sizeof(kSc1320csStreamOff[0]));
    else
        (void)cciWriteTable(master, sid7, kSc820csStreamOff, sizeof(kSc820csStreamOff) / sizeof(kSc820csStreamOff[0]));
    IOSleep(2);
    wr(ife, 0x1400u, 0u);
    wr(ife, 0x0200u, 0u);
    wr(ife, 0x0500u, 0u);
    csiphyStop(phy);
    (void)powerSensors(false, true);
    gCam.streamActive = false;
    IOLockUnlock(gCam.lock);
}

extern "C" int opd2404_camera_capture_test(int sensorSel)
{
    if (!gCam.lock) return EINVAL;
    if (sensorSel == 10 || sensorSel == 11) {
        // Live end-to-end streaming snapshot via exact UVC streaming path:
        // 10 = Rear SC1320CS (kOpdCamRear), 11 = Front SC820CS (kOpdCamFront)
        const uint32_t camIdx = (sensorSel == 10) ? kOpdCamRear : kOpdCamFront;
        if (!gCam.snapYuy2) {
            gCam.snapYuy2 = static_cast<uint8_t *>(IOMallocData(kOpdCamOutYuy2Bytes));
            if (!gCam.snapYuy2) return ENOMEM;
        }
        gCam.snapBytes = 0;
        int rc = opd2404_camera_stream_open(camIdx);
        if (rc != 0) return rc;
        uint32_t seq = 0;
        for (int f = 0; f < 25; ++f) {
            rc = opd2404_camera_stream_grab_yuy2(camIdx, gCam.snapYuy2, &seq);
            if (rc != 0) break;
        }
        if (rc == 0) gCam.snapBytes = kOpdCamOutYuy2Bytes;
        opd2404_camera_stream_close(camIdx);
        return rc;
    }
    if (sensorSel < 1 || sensorSel > 4) return EINVAL;
    if (gCam.streamActive) opd2404_camera_stream_close(gCam.streamCamIdx);
    (void)runCaptureTest(uint32_t(sensorSel));
    return 0;
}

extern "C" const void *opd2404_camera_snapshot_buf(size_t *outLen)
{
    if (!outLen || !gCam.snapYuy2 || !gCam.snapBytes) return nullptr;
    *outLen = gCam.snapBytes;
    return gCam.snapYuy2;
}

extern "C" size_t opd2404_camera_report(char *dst, size_t cap)
{
    if (!dst || !cap) return 0;
    const auto &c = gCam.lastCap;
    int n = snprintf(dst, cap,
        "OPD2404 camera: stage=%u err=%d rpmh=0x%x smmu=0x%x gdsc=0x%x pll0=0x%x pll2=0x%x "
        "gcc_axi=0x%x/0x%x qch=0x%x->0x%x(c=0x%x) noc_rcg=0x%x/0x%x noc_clk=0x%x/0x%x/0x%x aon=0x%x/0x%x "
        "cpas=0x%x cci0=0x%x csid_lite0=0x%x vfe_lite0=0x%x "
        "front_sc820cs=(rc=%d sid=0x%02x id=0x%04x irq=0x%x g7=0x%08x present=%u) "
        "rear_sc1320cs=(rc=%d id=0x%04x irq=0x%x present=%u)\n"
        "stream: active=%u cam=%u seq=%u ok=%u exp=%u gain=0x%x awb=(%u,%u) rgb=(%u,%u,%u) y=(%u..%u)\n"
        "capture: rc=%d sens=%u %ux%u/%u pa=0x%llx wr_fail=%u sof=%u eof=%u bd=%u pkts=%u "
        "irq=(rx=0x%x rdi=0x%x bus=0x%x top=0x%x) meas=(0x%x,0x%x) "
        "vfe=(addr=0x%x rb=0x%x/0x%x ovf=0x%x vio=0x%x dbg=0x%x/0x%x/0x%x) "
        "noc=(err=0x%x sbm=0x%x log0=0x%x) smmu_flt=(gfsr=0x%x synr1=0x%x cbfsr=0x%x) phy=(0x%x,0x%x,0x%x clk=0x%x) sens_rb=0x%06x "
        "pix=(chg=%u min=%u max=%u avg=%u csum=0x%08x)\n",
        gCam.stage, gCam.err, gCam.rpmhMask, gCam.smmuStatus, gCam.gdscVal, gCam.pll0Mode, gCam.pll2Mode,
        gCam.gccHfAxi, gCam.gccSfAxi, gCam.qchBefore, gCam.qchAfter, gCam.qchCtrl,
        gCam.nocRcgCmd, gCam.nocRcgCfg, gCam.nocRtCbcr, gCam.nocNrtCbcr, gCam.icpCbcr,
        gCam.aonSel0, gCam.aonSel1,
        gCam.cpasVer, gCam.cciVer, gCam.csidLite0Ver, gCam.vfeLite0Ver,
        gCam.frontRc, gCam.frontSid, gCam.frontId, gCam.frontIrq, gCam.gpio7Diag, unsigned(gCam.frontPresent),
        gCam.rearRc, gCam.rearId, gCam.rearIrq, unsigned(gCam.rearPresent),
        unsigned(gCam.streamActive), gCam.streamCamIdx, gCam.streamSeq, gCam.streamFramesOk,
        gCam.streamExpLines, gCam.streamGainCode, gCam.awbRGain, gCam.awbBGain,
        gCam.streamMeanR, gCam.streamMeanG, gCam.streamMeanB, gCam.streamYMin, gCam.streamYMax,
        c.rc, c.sensor, c.width, c.height, c.stride, (unsigned long long)c.dmaPa,
        c.writeFails, c.sofCnt, c.eofCnt, c.bufDoneCnt, c.pktsRcvd,
        c.rxIrqSeen, c.rdiIrqSeen, c.busIrqSeen, c.vfeTopIrq, c.meas0, c.meas1,
        c.vfeAddrStatus, c.wmAddrRb, c.wmCfgRb, c.vfeOverflow, c.vfeViolation, c.vfeDbg0, c.vfeDbg1, c.busDbg,
        c.nocErrVld, c.nocSbm, c.nocErrLog0,
        c.smmuGfsr, c.smmuGfsynr1, c.smmuCbFsr, c.phySt0, c.phySt1, c.phySt2, c.phyClkRb, c.sensRb,
        c.changedBytes, c.pixMin, c.pixMax, c.pixAvg, c.checksum);
    size_t used = n > 0 ? (size_t(n) < cap ? size_t(n) : cap - 1) : 0;
    if (used + 1 < cap)
        used += opd2404_uvc_report(dst + used, cap - used);
    return used;
}
