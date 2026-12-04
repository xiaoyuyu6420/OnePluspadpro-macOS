// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 (SM8650 / caihong) DWC3 Dual-Role USB 3.x Controller Driver behind
// Apple's stock AppleUSBXDCI (device) and AppleUSBXHCI (host) stacks on macOS 27.3.
//
// Hardware inputs verified from bound OPD2404 stock FDT (opd2404-stock.dts) and
// SM8650 GCC/TCSR definitions:
//   - DWC3 core:      0x0a600000 (xHCI 0x0000..0x7fff, Apple XDCI window +0xc000, QSCRATCH +0xf8800)
//   - IRQ:            GIC SPI 133 -> INTID 165 (level-high)
//   - Apps SMMU:      0x15000000, stream ID 0x40 (dma-coherent Stage-1 1 GiB WB-ISH identity map)
//   - GCC:            0x00100000 (USB30_PRIM_GDSC 0x39004, USB3_PHY_GDSC 0x50018, resets 0x39000/0x12000/0x50000/0x50008)
//   - TCSR clkref:    0x01ff1000 (USB3_CLKREF_EN +0x108, USB2_CLKREF_EN +0x118)
//   - eUSB2 HS PHY:   0x088e3000 + PM8550B repeater (SPMI SID 7, 0xfd00)
//   - QMP USB3 PHY:   0x088e8000 (165-pair OPD2404 init table; orientation via PMIC GLINK altmode)
//   - RPMh rails:     ldoi1 (880 mV), ldoi3 (1200 mV), ldog3 (880 mV), ldob15 (1800 mV), ldob5 (3104 mV), xo.lvl (3), SN2
#include "OriginalUsbXdciABI.h"
#include "OriginalUsbXhciABI.h"
#include "PadUsbPhyTables.h"
#include "QcomUcsi.h"
#include "QcomRpmh.h"
#include "PadPlatformLock.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);
boolean_t ml_at_interrupt_context(void);
volatile uint32_t native_usb_stats[54];
}

namespace {
constexpr uint64_t kCore        = 0x0a600000ULL;
constexpr uint64_t kAppleWindow = kCore + 0xc000ULL;
constexpr uint64_t kQscratch    = kCore + 0xf8800ULL;
constexpr uint64_t kGcc         = 0x00100000ULL;
constexpr uint64_t kTcsr        = 0x01ff1000ULL; // SM8650 TCSR clkref page (0x1fc0000 + 0x31000)
constexpr uint64_t kPhy         = 0x088e3000ULL; // eUSB2 HS PHY
constexpr uint64_t kQmpPhy      = 0x088e8000ULL; // QMP USB3/DP combo PHY
constexpr uint64_t kSmmu        = 0x15000000ULL;
constexpr uint64_t kRsc         = 0x17a20000ULL;
constexpr uint64_t kCmdDb       = 0x81c60000ULL;
constexpr uint32_t kCmdDbSize   = 0x00020000u;
constexpr uint32_t kIrq         = 133u + 32u;    // GIC SPI 133 -> INTID 165
constexpr uint32_t kSid         = 0x40u;
constexpr unsigned kOwnedTcs    = 2u;

struct Region {
    IOMemoryMap *map;
    volatile uint32_t *va;
};

Region gGcc, gScratch, gPhy, gTcsrMap, gSmmu;
bool gSuperSpeed = false;
int gOrientation = -1; // -1 unknown, 0 normal (CC1), 1 reverse (CC2)
uint32_t gAltmodeNotifyCount = 0;
uint32_t gAltmodeLastMux = 0;
uint32_t gHostPowerForced = 0;
uint32_t gHostPortsPowered = 0;
uint32_t gXdciPowerForced = 0;
uint32_t gGpio29State = 0;
uint32_t gQmpTypecStatus = 0;
uint32_t gSmmuIdr2 = 0, gSmmuTcr2 = 0, gSmmuSctlr = 0;
uint64_t gSmmuTablePa = 0;
volatile uint32_t gNubReg = 0, gNubEn = 0, gNubDis = 0;
uint64_t gXhciDcbaap = 0, gXhciCrcr = 0, gXhciErstba = 0, gXhciErdp = 0;
uint32_t gXhciIman = 0, gXhciErstsz = 0, gXhciPagesize = 0, gXhciDbOff = 0, gXhciRtsOff = 0, gXhciHcc1 = 0;
uint32_t gDwc3Ver = 0;

void stage(int value) {
    __atomic_store_n(&native_usb_stats[0], static_cast<uint32_t>(value), __ATOMIC_RELEASE);
}

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes) {
    IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
    r.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    return r.va != nullptr;
}

inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

bool waitBits(volatile uint32_t *reg, uint32_t mask, uint32_t value, unsigned ms) {
    for (unsigned i = 0; i < ms * 10u; ++i) {
        if ((*reg & mask) == value) return true;
        IODelay(100);
    }
    return (*reg & mask) == value;
}

bool gccUpdate32(volatile uint32_t *reg, uint32_t clearMask, uint32_t setMask) {
    if (!reg) return false;
    const uint32_t v = (*reg & ~clearMask) | setMask;
    *reg = v;
    barrier();
    return true;
}

// SM8650 OPD2404 USB power rails & interconnect vote via RPMh active TCS 2.
bool powerRails() {
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db) return false;
    Region dbw = {}, rsc = {};
    bool ok = mapRegion(dbw, kCmdDb, kCmdDbSize) && mapRegion(rsc, kRsc, 0x10000);
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4) {
            const uint32_t w = dbw.va[i / 4];
            memcpy(db + i, &w, 4);
        }
        const QcomRscLayout layout = qcom_rsc_layout(rsc.va[0]);
        PadPlatformGuard guard(PadPlatformResource::Rpmh);
        if (!guard) {
            ok = false;
        } else {
            auto send = [&](uint32_t address, uint32_t value) {
                QcomRpmhWrite writes[16];
                const unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, &address, &value, 1, writes, 16);
                for (unsigned i = 0; i < n; ++i) rsc.va[(0xd00 + writes[i].offset) / 4] = writes[i].value;
                barrier();
                IOSleep(2);
                const unsigned m = qcom_rpmh_finish(&layout, kOwnedTcs, writes, 16);
                for (unsigned i = 0; i < m; ++i) rsc.va[(0xd00 + writes[i].offset) / 4] = writes[i].value;
                barrier();
            };
            // OPD2404 stock FDT rails:
            //   hsphy@88e3000:  vdd=ldoi1 (880 mV), vdda12=ldoi3 (1200 mV)
            //   ssphy@88e8000:  vdd=ldog3 (880 mV), core=ldoi3 (1200 mV)
            //   repeater@fd00:  vdd18=ldob15 (1800 mV), vdd3=ldob5 (3104 mV)
            static const struct { const char *name; uint32_t mv; } rails[] = {
                {"ldoi1", 880},
                {"ldoi3", 1200},
                {"ldog3", 880},
                {"ldob15", 1800},
                {"ldob5", 3104},
            };
            for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]) && ok; ++i) {
                QcomRpmhResource res{};
                if (qcom_cmd_db_find(db, kCmdDbSize, rails[i].name, &res)) {
                    ok = false;
                    break;
                }
                send(res.address + 8, 7);          // NPM mode
                send(res.address, rails[i].mv);    // voltage in mV
                send(res.address + 4, 1);          // enable
                native_usb_stats[9] = native_usb_stats[9] | (1u << i);
            }
            QcomRpmhResource res{};
            if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "xo.lvl", &res)) {
                send(res.address, 3);
                native_usb_stats[9] = native_usb_stats[9] | (1u << 8);
            } else {
                ok = false;
            }
            // SN2 carries qnm_aggre1_noc (usb-ddr path): 2500 MB/s peak.
            if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "SN2", &res)) {
                uint32_t vote = 0x400;
                if (res.level_count >= 3 && (res.levels[0] | (uint32_t)res.levels[1] << 16) && res.levels[2]) {
                    const uint64_t unit = res.levels[0] | ((uint64_t)res.levels[1] << 16);
                    const uint64_t x = (((2500000ULL * res.levels[2] + 15ULL) / 16ULL) * 1000ULL + unit - 1ULL) / unit;
                    vote = x < 1 ? 1u : (x > 0x3fff ? 0x3fffu : static_cast<uint32_t>(x));
                }
                send(res.address, (1u << 30) | (1u << 29) | (vote << 14) | vote);
                native_usb_stats[9] = native_usb_stats[9] | 0x80000000u;
            } else if (ok) {
                // Non-fatal if SN2 alias differs; keep proceeding with rails up.
                native_usb_stats[9] = native_usb_stats[9] | 0x40000000u;
            }
        }
    }
    if (dbw.map) dbw.map->release();
    if (rsc.map) rsc.map->release();
    IOFreeData(db, kCmdDbSize);
    return ok;
}

bool gdsc(uint32_t offset, unsigned statIndex) {
    volatile uint32_t *reg = gGcc.va + offset / 4;
    // Clear SW_COLLAPSE (bit 0), set RETAIN_FF_ENABLE (bit 11).
    if (!gccUpdate32(reg, 1u, 1u << 11)) return false;
    const bool ok = waitBits(reg, 0x80000000u, 0x80000000u, 100);
    native_usb_stats[statIndex] = *reg;
    return ok;
}

bool branch(uint32_t offset) {
    volatile uint32_t *reg = gGcc.va + offset / 4;
    if (!gccUpdate32(reg, 0u, 1u)) return false;
    return waitBits(reg, 0x80000000u, 0u, 100);
}

bool rcg(uint32_t cmd, uint32_t cfg) {
    volatile uint32_t *c = gGcc.va + cmd / 4;
    if ((c[1] & 0x71fu) == cfg) return true;
    c[1] = (c[1] & ~0x71fu) | cfg;
    barrier();
    c[0] = c[0] | 1u;
    barrier();
    return waitBits(c, 1u, 0u, 10);
}

bool clocksAndResets() {
    // SM8650 gcc-sm8650.c: USB30_PRIM_BCR 0x39000, QUSB2PHY_PRIM_BCR 0x12000.
    volatile uint32_t *core = gGcc.va + 0x39000 / 4;
    volatile uint32_t *phy  = gGcc.va + 0x12000 / 4;
    *core = *core | 1u; barrier(); IODelay(20);
    *core = *core & ~1u; barrier();
    // Master 200 MHz from GPLL0_OUT_MAIN (src=1, hid_div=5 -> /3), mock UTMI 19.2 MHz from XO (0).
    if (!rcg(0x3902c, (1u << 8) | 5u) || !rcg(0x39044, 0u)) return false;
    // cfg_noc_usb3_prim_axi, usb30_prim_master, aggre_usb3_prim_axi, usb30_prim_sleep, usb30_prim_mock_utmi
    if (!branch(0x39088) || !branch(0x39018) || !branch(0x3908c) || !branch(0x39024) || !branch(0x39028)) return false;
    // SM8650 TCSR clkref: 0x01ff1000 + 0x118 (TCSR_USB2_CLKREF_EN), + 0x108 (TCSR_USB3_CLKREF_EN)
    gTcsrMap.va[0x118 / 4] = gTcsrMap.va[0x118 / 4] | 1u;
    gTcsrMap.va[0x108 / 4] = gTcsrMap.va[0x108 / 4] | 1u;
    barrier();
    *phy = *phy | 1u; barrier(); IODelay(150);
    *phy = *phy & ~1u; barrier();
    return true;
}

// SPMI arbiter v7 (spmi@c400000, EE 0) for PM8550B eUSB2 repeater (SID 7, peripheral 0xfd).
struct Spmi {
    volatile uint32_t *core, *cnfg, *obs, *chn;
    int apid;
};

uint32_t spmiCmd(uint8_t op, uint8_t addr) {
    return (static_cast<uint32_t>(op) << 27) | (static_cast<uint32_t>(addr) << 4);
}

bool spmiWait(volatile uint32_t *ch) {
    for (unsigned i = 0; i < 100; ++i) {
        const uint32_t status = ch[2];
        if (status) return status == 1u;
        IODelay(10);
    }
    return false;
}

bool spmiRead(const Spmi &s, uint8_t addr, uint8_t *out) {
    volatile uint32_t *ch = s.obs + (0x20u * static_cast<uint32_t>(s.apid)) / 4;
    ch[0] = spmiCmd(1, addr);
    if (!spmiWait(ch)) return false;
    *out = static_cast<uint8_t>(ch[6]);
    return true;
}

bool spmiWrite(const Spmi &s, uint8_t addr, uint8_t value) {
    volatile uint32_t *ch = s.chn + (0x1000u * static_cast<uint32_t>(s.apid)) / 4;
    ch[4] = value;
    barrier();
    ch[0] = spmiCmd(0, addr);
    return spmiWait(ch);
}

bool repeater(bool init, bool host) {
    Region core = {}, cnfg = {}, obs = {}, chn = {};
    if (!mapRegion(core, 0xc400000, 0x3000) || !mapRegion(cnfg, 0xc42d000, 0x2000)) {
        if (core.map) core.map->release();
        if (cnfg.map) cnfg.map->release();
        return false;
    }
    Spmi s = {core.va, cnfg.va, nullptr, nullptr, -1};
    const uint32_t count = core.va[0x4 / 4] & 0x7ffu;
    for (uint32_t i = 0; i < count && i < 1024; ++i) {
        const uint32_t map = core.va[(0x2000 + 4 * i) / 4];
        if (((map >> 8) & 0xfffu) != 0x7fdu) continue; // PM8550B SID 7, 0xfd00
        const int owner = static_cast<int>(cnfg.va[i] & 7u);
        if (s.apid < 0 || owner == 0) s.apid = static_cast<int>(i);
    }
    bool ok = s.apid >= 0 &&
              mapRegion(obs, 0xc440000, 0x20ULL * static_cast<uint32_t>(s.apid + 1)) &&
              mapRegion(chn, 0xc500000, 0x1000ULL * static_cast<uint32_t>(s.apid + 1));
    if (ok) {
        s.obs = obs.va;
        s.chn = chn.va;
        if (init) {
            ok = spmiWrite(s, kPadRepeaterEnable, kPadRepeaterEnableBit);
        }
        const auto *tune = host ? kPadRepeaterTuneHost : kPadRepeaterTuneDevice;
        const size_t tuneCount = host ? (sizeof(kPadRepeaterTuneHost) / sizeof(kPadRepeaterTuneHost[0]))
                                      : (sizeof(kPadRepeaterTuneDevice) / sizeof(kPadRepeaterTuneDevice[0]));
        for (size_t i = 0; i < tuneCount && ok; ++i) {
            ok = spmiWrite(s, tune[i].offset, tune[i].value);
        }
        const uint8_t force = host ? static_cast<uint8_t>(1u << 6) : 0u; // F_CLK_19P2M_EN / V_CLK_19P2M_EN
        ok = ok && spmiWrite(s, kPadRepeaterForceEn5, force) && spmiWrite(s, kPadRepeaterForceVal5, force);
        if (init) {
            IODelay(50);
            uint8_t status = 0;
            ok = ok && spmiRead(s, kPadRepeaterStatus, &status);
            native_usb_stats[8] = static_cast<uint32_t>(status) | (static_cast<uint32_t>(s.apid) << 16);
            ok = ok && ((status & kPadRepeaterOk) != 0);
        }
    }
    Region *regions[] = {&core, &cnfg, &obs, &chn};
    for (Region *r : regions) {
        if (r->map) r->map->release();
    }
    return ok;
}

void phyInit() {
    for (const auto &w : kPadEusb2Init) {
        volatile uint32_t *reg = gPhy.va + w.offset / 4;
        *reg = (*reg & ~static_cast<uint32_t>(w.mask)) | w.value;
        barrier();
    }
}

void selectUtmiClock() {
    volatile uint32_t *cfg = gScratch.va + 0x8 / 4;
    *cfg = *cfg | (1u << 8); barrier(); IOSleep(1);
    *cfg = *cfg | 1u | (1u << 3); barrier(); IOSleep(1);
    *cfg = *cfg & ~(1u << 8); barrier();
}

void vbusOverride(bool on) {
    volatile uint32_t *ss = gScratch.va + 0x30 / 4;
    volatile uint32_t *hs = gScratch.va + 0x10 / 4;
    const uint32_t ssBits = (1u << 24);
    const uint32_t hsBits = (1u << 20) | (1u << 28);
    if (on) {
        *ss = *ss | ssBits;
        *hs = *hs | hsBits;
    } else {
        *ss = *ss & ~ssBits;
        *hs = *hs & ~hsBits;
    }
    barrier();
    native_usb_stats[10] = *hs;
}

// SM8650 QMP USB3/DP combo PHY at 0x088e8000 in USB3-only mode (no external retimer on OPD2404).
// OPD2404 stock DTS wires GPIO29 as function "usb_phy" (hardware TYPEC portselect).
// When PMIC GLINK altmode explicitly provides orientation (useSwOri == true), drive SW_PORTSELECT;
// otherwise leave SW_PORTSELECT_MUX=0 so QMP follows the hardware GPIO29 usb_phy pin directly.
bool qmpInit(bool useSwOri, bool reverse) {
    Region tlmm = {};
    if (mapRegion(tlmm, 0x0f100000ULL, 0x20000)) {
        const uint32_t cfg = tlmm.va[(29u * 0x1000u) / 4];
        const uint32_t io  = tlmm.va[(29u * 0x1000u + 4u) / 4];
        gGpio29State = (cfg & 0xffffu) | ((io & 0x3u) << 16);
        tlmm.map->release();
    }
    Region phy = {};
    if (!mapRegion(phy, kQmpPhy, 0x3000)) return false;
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(phy.va);
    auto rd = [&](uint32_t o) -> uint32_t { return *reinterpret_cast<volatile uint32_t *>(base + o); };
    auto wr = [&](uint32_t o, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(base + o) = v; barrier(); };

    volatile uint32_t *reset  = gGcc.va + 0x50000 / 4; // GCC_USB3_PHY_PRIM_BCR
    volatile uint32_t *common = gGcc.va + 0x50008 / 4; // GCC_USB3_DP_PHY_PRIM_BCR
    *reset = *reset | 1u;
    *common = *common | 1u;
    barrier();
    IODelay(20);
    *reset = *reset & ~1u;
    *common = *common & ~1u;
    barrier();

    if (!rcg(0x39070, 0u) || !branch(0x39060) || !branch(0x39064)) {
        phy.map->release();
        return false;
    }
    // Select PHY pipe clock (mux 0x3906c = 0) and enable gcc_usb3_prim_phy_pipe_clk (0x39068).
    gccUpdate32(gGcc.va + 0x3906c / 4, 3u, 0u);
    gccUpdate32(gGcc.va + 0x39068 / 4, 0u, 1u);

    wr(kPadQmpComPower, rd(kPadQmpComPower) | 1u);
    wr(kPadQmpComResetOvrd, rd(kPadQmpComResetOvrd) | 0xfu);
    if (useSwOri) {
        wr(kPadQmpComTypec, (1u << 1) | (reverse ? 1u : 0u));
    } else {
        wr(kPadQmpComTypec, 0u); // hardware usb_phy portselect via GPIO29
    }
    wr(kPadQmpComMode, 1u); // USB3_MODE
    wr(kPadQmpComResetOvrd, rd(kPadQmpComResetOvrd) & ~0xcu);
    wr(kPadQmpComSwi, rd(kPadQmpComSwi) & ~3u);
    wr(kPadQmpComReset, rd(kPadQmpComReset) & ~1u);
    wr(kPadQmpPowerDown, rd(kPadQmpPowerDown) | 1u);
    for (const auto &w : kPadQmpUsb3Init) {
        wr(w.offset, w.value);
    }
    wr(kPadQmpReset, rd(kPadQmpReset) & ~1u);
    wr(kPadQmpStart, rd(kPadQmpStart) | 3u);
    bool ok = false;
    for (unsigned i = 0; i < 1000 && !ok; ++i) {
        ok = (rd(kPadQmpStatus) & (1u << 6)) == 0;
        if (!ok) IODelay(200);
    }
    native_usb_stats[33] = rd(kPadQmpStatus);
    native_usb_stats[34] = useSwOri ? (reverse ? 1u : 0u) : 2u;
    gQmpTypecStatus = rd(kPadQmpComTypec + 0x4u);
    phy.map->release();
    return ok;
}

// Apps SMMU Stage-1 coherent identity map (1 GiB blocks, Normal WB Inner-Shareable, 2 GiB..64 GiB) for SID 0x40.
IOBufferMemoryDescriptor *gSmmuTable = nullptr;
unsigned gSmmuBank = 0, gSmmuPages = 0;
constexpr uint32_t kCbSctlr = 0x0, kCbTcr2 = 0x10, kCbTtbr0 = 0x20, kCbTtbr1 = 0x28, kCbTcr = 0x30,
                   kCbMair0 = 0x38, kCbMair1 = 0x3c, kCbFsr = 0x58, kCbFar = 0x60, kCbFsynr0 = 0x68,
                   kCbTlbiAsid = 0x610, kCbTlbSync = 0x7f0, kCbTlbStatus = 0x7f4;

bool smmuIdentity() {
    if (!mapRegion(gSmmu, kSmmu, 0x100000)) return false;
    PadPlatformGuard guard(PadPlatformResource::AppsSmmu);
    if (!guard) return false;
    const uint32_t idr0 = gSmmu.va[0x20 / 4];
    const uint32_t idr1 = gSmmu.va[0x24 / 4];
    const uint32_t idr2 = gSmmu.va[0x28 / 4];
    const uint32_t oas  = (idr2 >> 4) & 7u; // SM8650 Apps SMMU reports OAS=1 (36-bit = 64 GiB)
    gSmmuIdr2 = idr2;
    unsigned groups = idr0 & 255u;
    if (groups > 128u) groups = 128u;
    const unsigned banks = idr1 & 255u;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || !groups || banks < 2 || banks > 128 || pages > 128 || (pages + banks) * 4096u > 0x100000u)
        return false;

    uint64_t used[2] = {};
    unsigned slot = 0xffffffffu;
    unsigned existingSlot = 0xffffffffu;
    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t smr = gSmmu.va[(0x800 + 4 * i) / 4];
        if (!(smr & 0x80000000u)) {
            if (slot == 0xffffffffu) slot = i;
            continue;
        }
        const uint32_t s2cr = gSmmu.va[(0xc00 + 4 * i) / 4];
        if (((smr ^ kSid) & 0xffffu & ~((smr >> 16) & 0x7fffu)) == 0) {
            if ((smr & 0x7fff7fffu) == kSid && existingSlot == 0xffffffffu) {
                existingSlot = i;
            } else {
                IOLog("pad-usb: stream 0x40 overlaps SMR[%u]=0x%x S2CR=0x%x\n", i, smr, s2cr);
                return false;
            }
        }
        if (((s2cr >> 16) & 3u) == 0) {
            used[(s2cr & 127u) / 64u] |= 1ULL << ((s2cr & 127u) % 64u);
        }
    }
    if (existingSlot != 0xffffffffu) slot = existingSlot;
    if (slot == 0xffffffffu) return false;

    // Pick a free bank not referenced by any SMR and untouched by firmware (prefer clean cbar==0 && cba2r==0).
    unsigned bank = 0xffffffffu;
    for (unsigned pass = 0; pass < 2 && bank == 0xffffffffu; ++pass) {
        for (unsigned b = banks - 1; b-- > 0;) {
            if ((used[b / 64u] >> (b % 64u)) & 1ULL) continue;
            if (gSmmu.va[(pages + b) * 1024u] & 1u) continue;
            if (pass == 0 && (gSmmu.va[(0x1000 + 4 * b) / 4] != 0u || gSmmu.va[(0x1800 + 4 * b) / 4] != 0u)) continue;
            bank = b;
            break;
        }
    }
    if (bank == 0xffffffffu) return false;

    gSmmuTable = IOBufferMemoryDescriptor::withOptions(
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        4096, 4096);
    if (!gSmmuTable || gSmmuTable->prepare() != kIOReturnSuccess) return false;
    uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
    bzero(table, 4096);
    // T0SZ=28 -> 64 GiB VA space, L1 walk (1 GiB blocks). Map 2 GiB .. 64 GiB as Normal WB-ISH.
    for (uint64_t i = 2; i < 64; ++i) {
        table[i] = (i << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
    }
    for (uintptr_t at = reinterpret_cast<uintptr_t>(table);
         at < reinterpret_cast<uintptr_t>(table) + 4096u; at += 64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    }
    barrier();
    const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, nullptr, 0);
    gSmmuTablePa = tablePa;
    volatile uint32_t *cb = gSmmu.va + (pages + bank) * 1024u;
    gSmmu.va[(0x1800 + 4 * bank) / 4] = 1u;                                        // CBA2R: AArch64
    gSmmu.va[(0x1000 + 4 * bank) / 4] = (1u << 16) | (0xfu << 12) | (3u << 8);     // CBAR: S1 + S2 bypass, WB-ISH
    cb[kCbTcr2 / 4] = oas | (7u << 15);                                            // PA matches IDR2.OAS (36-bit on SM8650), SEP=7
    cb[kCbTcr / 4]  = 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);      // 4 KiB granule, WB-ISH walk, EPD1
    cb[kCbTtbr0 / 4]     = static_cast<uint32_t>(tablePa);
    cb[kCbTtbr0 / 4 + 1] = static_cast<uint32_t>(tablePa >> 32);
    cb[kCbTtbr1 / 4]     = 0u;
    cb[kCbTtbr1 / 4 + 1] = 0u;
    cb[kCbMair0 / 4]     = 0xffu; // Attr0 = Normal WB-RWA
    cb[kCbMair1 / 4]     = 0u;
    barrier();
    cb[kCbTlbiAsid / 4] = 0u;
    cb[kCbTlbSync / 4]  = 0u;
    barrier();
    for (unsigned i = 0; i < 1000 && (cb[kCbTlbStatus / 4] & 1u); ++i) IODelay(10);
    cb[kCbFsr / 4] = cb[kCbFsr / 4];
    cb[kCbSctlr / 4] = 1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12); // M, TRE, AFE, CFRE, ASIDPNE
    barrier();
    gSmmu.va[(0xc00 + 4 * slot) / 4] = bank;
    barrier();
    gSmmu.va[(0x800 + 4 * slot) / 4] = 0x80000000u | kSid;
    barrier();
    native_usb_stats[7] = slot | (bank << 16);
    gSmmuBank = bank;
    gSmmuPages = pages;
    gSmmuTcr2 = cb[kCbTcr2 / 4];
    gSmmuSctlr = cb[kCbSctlr / 4];
    const bool ok = ((cb[kCbSctlr / 4] & 1u) != 0) &&
                    ((gSmmu.va[(0xc00 + 4 * slot) / 4] & 255u) == bank) &&
                    (gSmmu.va[(0x800 + 4 * slot) / 4] == (0x80000000u | kSid));
    if (!ok) {
        IOLog("pad-usb: SMMU readback failed sctlr=%x s2cr=%x smr=%x\n",
              cb[kCbSctlr / 4], gSmmu.va[(0xc00 + 4 * slot) / 4], gSmmu.va[(0x800 + 4 * slot) / 4]);
    }
    return ok;
}
} // namespace

static Region gGlobals = {}, gXhciRegs = {};

// Provider nub for both device and host roles; routes shared GIC SPI 133 (INTID 165) to active role.
class QcomDwc3Nub;
static QcomDwc3Nub *volatile gActiveNub = nullptr;
static bool gLineAttached = false;

class QcomDwc3Nub : public IOService {
    OSDeclareDefaultStructors(QcomDwc3Nub)
    IOInterruptAction action = nullptr;
    OSObject *target = nullptr;
    void *refcon = nullptr;
    bool enabled = false;

    static void primary(void *) {
        QcomDwc3Nub *self = gActiveNub;
        native_usb_stats[11] = native_usb_stats[11] + 1;
        if (self && self->action) self->action(self->target, self->refcon, self, 0);
    }
    void unmask() {
        if (gActiveNub == this) armcpu_spi_mask(kIrq, !enabled);
    }
public:
    static void route(QcomDwc3Nub *nub) {
        armcpu_spi_mask(kIrq, true);
        gActiveNub = nub;
        __asm__ volatile("dmb ish" ::: "memory");
        if (nub) nub->unmask();
    }
    IOReturn getInterruptType(int source, int *type) override {
        if (source != 0 || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (source != 0 || !handler) return kIOReturnNoInterrupt;
        if (action) return kIOReturnNoResources;
        target = owner;
        refcon = context;
        action = handler;
        enabled = false;
        gNubReg = gNubReg + 1;
        __asm__ volatile("dmb ish" ::: "memory");
        if (!gLineAttached) {
            if (armcpu_spi_attach(kIrq, false, primary, nullptr, nullptr, nullptr) != kIOReturnSuccess) {
                action = nullptr;
                return kIOReturnNoResources;
            }
            gLineAttached = true;
        }
        unmask();
        return kIOReturnSuccess;
    }
    IOReturn unregisterInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = false;
        unmask();
        action = nullptr;
        target = nullptr;
        refcon = nullptr;
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = true;
        gNubEn = gNubEn + 1;
        unmask();
        return kIOReturnSuccess;
    }
    IOReturn disableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = false;
        gNubDis = gNubDis + 1;
        unmask();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(QcomDwc3Nub, IOService)

static volatile bool gDeviceStackAllowed = true;

class QcomDwc3Xdci : public AppleUSBXDCI {
    OSDeclareDefaultStructors(QcomDwc3Xdci)
    uint32_t read(uint32_t offset) {
        return (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4];
    }
    void write(uint32_t offset, uint32_t value) {
        (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4] = value;
        barrier();
    }
public:
    bool start(IOService *provider) override {
        uint8_t *self = reinterpret_cast<uint8_t *>(this);
        IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!map) return false;
        *reinterpret_cast<IOMemoryMap **>(self + 0x448) = map;
        *reinterpret_cast<uint64_t *>(self + 0x450) = map->getVirtualAddress();
        return AppleUSBXDCI::start(provider);
    }
    bool XDCI_KEEP_CONFIGURATIONS() override { return false; }
    bool XDCI_TRANSPORT_ACTIVE() override { return true; }
    uint32_t XDCI_DESIRED_POWER() override { return gDeviceStackAllowed ? AppleUSBXDCI::XDCI_DESIRED_POWER() : 0u; }
    IOReturn XDCI_POWER_ON() override {
        native_usb_stats[12] = native_usb_stats[12] + 1;
        vbusOverride(true);
        native_usb_stats[15] = read(0x70c);
        return kIOReturnSuccess;
    }
    IOReturn XDCI_POWER_OFF() override {
        native_usb_stats[13] = native_usb_stats[13] + 1;
        vbusOverride(false);
        return kIOReturnSuccess;
    }
    void XDCI_PARAMETERS() override {
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        fields[0] = 1;
        fields[1] = 0;
        fields[2] = 4;
        fields[3] = 4;
    }
    IOReturn XDCI_CONTROLLER_RESET() override {
        const IOReturn result = AppleUSBXDCI::XDCI_CONTROLLER_RESET();
        native_usb_stats[14] = static_cast<uint32_t>(result);
        if (result != kIOReturnSuccess) return result;
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        const uint32_t gctl = read(0x110);
        fields[1] = gctl >> 19;
        // snps,disable-clk-gating (bit 0 = DSBLCLKGTNG) + PRTCAPDIR = Device (2 << 12)
        write(0x110, (gctl & ~(3u << 12)) | (2u << 12) | 1u);
        const uint32_t hw0 = read(0x140), hw6 = read(0x158), hw7 = read(0x15c);
        const uint32_t mdwidth = ((hw0 >> 8) & 0xffu) | (((hw6 >> 8) & 3u) << 8);
        const uint32_t ram2 = hw7 >> 16;
        uint32_t nump = (ram2 * mdwidth / 8u > 40u) ? ((ram2 * mdwidth / 8u - 40u) / 1024u) : 1u;
        fields[2] = nump > 16u ? 16u : (nump ? nump : 1u);
        native_usb_stats[2] = hw0;
        native_usb_stats[3] = read(0x14c);
        native_usb_stats[4] = hw7;
        // snps,dis_u2_susphy_quirk, snps,dis_enblslpm_quirk, snps,dis_u3_susphy
        write(0x200, read(0x200) & ~((1u << 6) | (1u << 8)));
        write(0x2c0, read(0x2c0) & ~(1u << 17));
        if (!gSuperSpeed) write(0x700, read(0x700) & ~7u); // High Speed fallback
        native_usb_stats[16] = read(0x700);
        native_usb_stats[17] = read(0x110);
        native_usb_stats[18] = read(0x200);
        return result;
    }
    IOReturn cable(bool connected) { return changePowerStateTo(connected ? 4 : 0); }
    uint32_t XDCI_PERIODIC_USAGE() override {
        return *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x58c) != 0;
    }
    void XDCI_PERIODIC_SET(uint32_t) override {}
};
OSDefineMetaClassAndStructors(QcomDwc3Xdci, AppleUSBXDCI)

class QcomDwc3Xhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(QcomDwc3Xhci)
public:
    uint32_t XHCI_DESIRED_POWER() override { return 3u; } // kPowerStateOn
    uint64_t XHCI_READ64(void *base, uint32_t offset) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        const uint64_t low = at[0];
        return low | (static_cast<uint64_t>(at[1]) << 32);
    }
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        const uint32_t rel = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(at) & 0x3fffu);
        const uint32_t rts = gXhciRegs.va ? (gXhciRegs.va[0x18 / 4] & ~0x1fu) : 0x1000u;
        const bool isErstba = (rts != 0u) && (rel >= rts + 0x20u) && (((rel - rts) & 0x1fu) == 0x10u);
        if (isErstba) {
            // Linux xhci-mem.c: ERSTBA writes HI then LO; other 64-bit xHCI registers write LO then HI.
            at[1] = static_cast<uint32_t>(value >> 32);
            barrier();
            at[0] = static_cast<uint32_t>(value);
            barrier();
        } else {
            at[0] = static_cast<uint32_t>(value);
            barrier();
            at[1] = static_cast<uint32_t>(value >> 32);
            barrier();
        }
    }
};
OSDefineMetaClassAndStructors(QcomDwc3Xhci, AppleUSBXHCI)

namespace {
bool bringUp() {
    stage(1);
    if (!mapRegion(gGcc, kGcc, 0x1f0000) ||
        !mapRegion(gTcsrMap, kTcsr, 0x1000) ||
        !mapRegion(gPhy, kPhy, 0x1000) ||
        !mapRegion(gScratch, kQscratch & ~0xfffULL, 0x1000)) {
        stage(-1);
        return false;
    }
    gScratch.va += (kQscratch & 0xfffu) / 4u;
    stage(2);
    if (!powerRails()) { stage(-2); return false; }
    stage(3);
    if (!gdsc(0x50018, 6) || !gdsc(0x39004, 5)) { stage(-3); return false; }
    stage(4);
    if (!clocksAndResets()) { stage(-4); return false; }
    stage(5);
    if (!smmuIdentity()) { stage(-5); return false; }
    stage(6);
    if (!repeater(true, false)) { stage(-6); return false; }
    stage(7);
    phyInit();
    IOSleep(2);
    const int ori = __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE);
    gSuperSpeed = qmpInit(ori >= 0, ori == 1);
    if (!gSuperSpeed) selectUtmiClock();
    stage(8);
    Region window = {};
    if (!mapRegion(window, kAppleWindow, 0x1000)) { stage(-8); return false; }
    const uint32_t id = window.va[0x120 / 4];
    native_usb_stats[1] = id;
    window.map->release();
    if ((id & 0xffff0000u) != 0x55330000u &&
        (id & 0xffff0000u) != 0x33310000u &&
        (id & 0xffff0000u) != 0x33320000u) {
        stage(-9);
        return false;
    }
    stage(9);
    return true;
}
} // namespace

static QcomDwc3Xdci *gController = nullptr;
static int gVbusOn = -1;
static QcomUcsi gUcsi{};
enum Role { kRoleNone = 0, kRoleDevice = 1, kRoleHost = 2 };
static IOLock *gRoleLock = nullptr;
static int gRoleWanted = kRoleNone, gRoleApplied = kRoleNone, gCoreRole = kRoleDevice;
static int gRoleOverride = 0; // 0=auto(UCSI/VBUS), 1=force device, 2=force host, 3=force none
static QcomDwc3Nub *gDeviceNub = nullptr, *gHostNub = nullptr;
static QcomDwc3Xhci *gHost = nullptr;

static void wantRole(int role) {
    if (!gRoleLock) return;
    IOLockLock(gRoleLock);
    gRoleWanted = role;
    IOLockWakeup(gRoleLock, &gRoleWanted, false);
    IOLockUnlock(gRoleLock);
}

static void cableChanged() {
    const int ov = __atomic_load_n(&gRoleOverride, __ATOMIC_ACQUIRE);
    if (ov == 1) { wantRole(kRoleDevice); return; }
    if (ov == 2) { wantRole(kRoleHost);   return; }
    if (ov == 3) { wantRole(kRoleNone);   return; }

    int role = gVbusOn > 0 ? kRoleDevice : kRoleNone;
    if (gUcsi.status_valid) {
        role = kRoleNone;
        if (gUcsi.connected && gUcsi.usb) {
            if (gUcsi.partner == kUcsiPartnerDfp) role = kRoleDevice;
            else if (gUcsi.partner == kUcsiPartnerUfp || gUcsi.partner == kUcsiPartnerCableUfp) role = kRoleHost;
        }
    }
    wantRole(role);
}

static void forceHostThread(void *seconds, wait_result_t) {
    IOSleep(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(seconds)) * 1000u);
    __atomic_store_n(&gRoleOverride, 2, __ATOMIC_RELEASE);
    cableChanged();
    unsigned back = 0;
    if (PE_parse_boot_argn("usb-back", &back, sizeof(back)) && back) {
        IOSleep(back * 1000u);
        __atomic_store_n(&gRoleOverride, 0, __ATOMIC_RELEASE);
        cableChanged();
    }
    thread_terminate(current_thread());
}

static IOService *gPoweredHostObjs[16]{};
static uint32_t gPoweredHostCount = 0;

static bool hostObjAlreadyPowered(IOService *svc) {
    for (uint32_t i = 0; i < gPoweredHostCount; ++i) {
        if (gPoweredHostObjs[i] == svc) return true;
    }
    return false;
}

static void recordHostObjPowered(IOService *svc) {
    if (gPoweredHostCount < 16u) gPoweredHostObjs[gPoweredHostCount++] = svc;
}

static void leaveRole(int role) {
    if (role == kRoleDevice && gController) {
        IOService::getResourceService()->removeProperty("AppleUSBCableType");
        const uint32_t before = native_usb_stats[13];
        native_usb_stats[20] = static_cast<uint32_t>(gController->cable(false));
        for (unsigned i = 0; i < 15 && native_usb_stats[13] == before; ++i) IOSleep(10);
        if (native_usb_stats[13] == before && native_usb_stats[12] > native_usb_stats[13]) {
            (void)gController->powerStateWillChangeTo(0, 0, gController);
            native_usb_stats[20] = static_cast<uint32_t>(gController->setPowerState(0, gController));
            (void)gController->powerStateDidChangeTo(0, 0, gController);
        }
    } else if (role == kRoleHost && gHostNub) {
        gHostNub->terminate(kIOServiceSynchronous);
        gHostNub->release();
        gHostNub = nullptr;
        gHost = nullptr;
        gHostPortsPowered = 0;
        gPoweredHostCount = 0;
        QcomDwc3Nub::route(nullptr);
    }
}

static void setCoreRole(int role) {
    if (gCoreRole == role) return;
    volatile uint32_t *gctl = gGlobals.va + 0x110 / 4;
    const uint32_t id = native_usb_stats[1];
    gDwc3Ver = gGlobals.va[0x1a0 / 4];
    QcomDwc3Nub::route(nullptr);
    // Mainline Linux __dwc3_set_mode(): only assert GCTL.CORESOFTRESET on DWC3 or DWC31 < 1.90a.
    // On DWC31 >= 1.90a (SM8650), switch PRTCAPDIR directly without CORESOFTRESET.
    const bool isDwc3 = (id & 0xffff0000u) == 0x55330000u;
    const bool isDwc31Prior190a = ((id & 0xffff0000u) == 0x33310000u) && (gDwc3Ver < 0x31393061u);
    if (isDwc3 || isDwc31Prior190a) {
        *gctl = *gctl | (1u << 11);
        barrier();
        IOSleep(100);
        *gctl = *gctl & ~(1u << 11);
        barrier();
    }
    // OPD2404 DTS: snps,disable-clk-gating (GCTL bit 0 = DSBLCLKGTNG)
    *gctl = (*gctl & ~(3u << 12)) | ((role == kRoleHost ? 1u : 2u) << 12) | 1u;
    barrier();
    gGlobals.va[0x200 / 4] = gGlobals.va[0x200 / 4] & ~((1u << 6) | (1u << 8));
    gGlobals.va[0x2c0 / 4] = gGlobals.va[0x2c0 / 4] & ~(1u << 17);
    barrier();
    gCoreRole = role;
    gDeviceStackAllowed = (role == kRoleDevice);
    repeater(false, role == kRoleHost);
}

static void followOrientation() {
    const int ori = __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE);
    if (ori < 0) return;
    const uint32_t reverse = (ori == 1) ? 1u : 0u;
    if (gSuperSpeed && reverse != native_usb_stats[34]) {
        gSuperSpeed = qmpInit(true, reverse != 0);
        if (!gSuperSpeed) selectUtmiClock();
    }
}

static void attachNubPower(QcomDwc3Nub *nub) {
    static IOPMPowerState kStates[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    IOService *platform = IOService::getPlatform();
    if (!nub || !platform) return;
    nub->PMinit();
    platform->joinPMtree(nub);
    if (nub->registerPowerDriver(nub, kStates, 2) == kIOReturnSuccess) {
        nub->makeUsable();
        nub->changePowerStateTo(1);
        nub->changePowerStateToPriv(1);
    }
}

// On OPD2404, IOPMrootDomain stays at CurrentPowerState=0, so IOPM does not dispatch
// power transitions automatically to xHCI root ports or attached IOUSBHostDevices.
// Advance child root ports to kPowerStateOn (3) and child USB devices to kPowerStateOn (2).
static void ensureHostTreePower(QcomDwc3Xhci *host) {
    if (!host) return;
    OSIterator *ports = host->getChildIterator(gIOServicePlane);
    if (!ports) return;
    uint32_t powered = 0;
    while (OSObject *obj = ports->getNextObject()) {
        IOService *port = OSDynamicCast(IOService, obj);
        if (!port || !port->metaCast("AppleUSBHostPort")) continue;
        if (port->getPowerState() < 3 && !hostObjAlreadyPowered(port)) {
            (void)port->powerStateWillChangeTo(kIOPMPowerOn, 3, port);
            (void)port->setPowerState(3, port);
            (void)port->powerStateDidChangeTo(kIOPMPowerOn, 3, port);
            recordHostObjPowered(port);
        }
        ++powered;
        OSIterator *devs = port->getChildIterator(gIOServicePlane);
        if (devs) {
            while (OSObject *dobj = devs->getNextObject()) {
                IOService *dev = OSDynamicCast(IOService, dobj);
                if (!dev || !dev->metaCast("IOUSBHostDevice")) continue;
                if (dev->getPowerState() < 2 && !hostObjAlreadyPowered(dev)) {
                    (void)dev->powerStateDidChangeTo(kIOPMPowerOn, 3, port);
                    (void)dev->setPowerState(2, dev);
                    recordHostObjPowered(dev);
                }
            }
            devs->release();
        }
    }
    ports->release();
    gHostPortsPowered = powered;
}

static void hostStats();

static void enterHost() {
    QcomDwc3Nub *nub = OSTypeAlloc(QcomDwc3Nub);
    IODeviceMemory *range = IODeviceMemory::withRange(kCore, 0x8000);
    const OSObject *rangeObj = range;
    OSArray *ranges = range ? OSArray::withObjects(&rangeObj, 1) : nullptr;
    OSData *zero = OSData::withBytes("\0\0\0\0", 4);
    bool done = false;
    if (nub && nub->init() && ranges && zero) {
        nub->setDeviceMemory(ranges);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", zero);
        if (nub->attach(IOService::getPlatform())) {
            attachNubPower(nub);
            nub->registerService();
            QcomDwc3Nub::route(nub);
            QcomDwc3Xhci *host = OSTypeAlloc(QcomDwc3Xhci);
            if (host && host->init() && host->attach(nub)) {
                done = host->start(nub);
                if (!done) {
                    host->detach(nub);
                } else {
                    gHost = host;
                    // On OPD2404, IOPMrootDomain remains at state 0; allow brief IOPM grace,
                    // then drive the balanced IOPM transition to kPowerStateOn (3).
                    for (unsigned w = 0; w < 15 && host->getPowerState() < 3; ++w) IOSleep(10);
                    if (host->getPowerState() < 3) {
                        (void)host->powerStateWillChangeTo(kIOPMPowerOn, 3, host);
                        (void)host->setPowerState(3, host);
                        (void)host->powerStateDidChangeTo(kIOPMPowerOn, 3, host);
                        gHostPowerForced++;
                    }
                    IOSleep(100);
                    ensureHostTreePower(host);
                }
            }
            OSSafeReleaseNULL(host);
        }
    }
    native_usb_stats[46] = (native_usb_stats[46] & 0xffff0000u) | (done ? 1u : 2u);
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(range);
    OSSafeReleaseNULL(zero);
    if (done) {
        gHostNub = nub;
    } else if (nub) {
        QcomDwc3Nub::route(nullptr);
        nub->terminate(kIOServiceSynchronous);
        nub->release();
    }
}

static void enterRole(int role) {
    if (role == kRoleNone) return;
    followOrientation();
    setCoreRole(role);
    if (role == kRoleHost) {
        vbusOverride(false);
        enterHost();
    } else if (gController) {
        QcomDwc3Nub::route(gDeviceNub);
        IOService::getResourceService()->setProperty("AppleUSBCableType", "USBHost");
        const uint32_t before = native_usb_stats[12];
        native_usb_stats[20] = static_cast<uint32_t>(gController->cable(true));
        for (unsigned w = 0; w < 15 && native_usb_stats[12] == before; ++w) IOSleep(10);
        if (native_usb_stats[12] == before) {
            (void)gController->powerStateWillChangeTo(kIOPMPowerOn, 4, gController);
            native_usb_stats[20] = static_cast<uint32_t>(gController->setPowerState(4, gController));
            (void)gController->powerStateDidChangeTo(kIOPMPowerOn, 4, gController);
            gXdciPowerForced++;
        }
    }
}

static void hostStats() {
    if (gCoreRole != kRoleHost || !gXhciRegs.va) return;
    if (gHost) ensureHostTreePower(gHost);
    const uint32_t cap = gXhciRegs.va[0];
    const volatile uint32_t *op = gXhciRegs.va + (cap & 0xffu) / 4;
    native_usb_stats[47] = op[0];
    native_usb_stats[48] = op[1];
    native_usb_stats[49] = op[0x400 / 4];
    native_usb_stats[50] = op[0x410 / 4];
    native_usb_stats[51] = gXhciRegs.va[1];
    gXhciPagesize = op[0x08 / 4];
    gXhciHcc1     = gXhciRegs.va[0x10 / 4];
    gXhciCrcr     = static_cast<uint64_t>(op[0x18 / 4]) | (static_cast<uint64_t>(op[0x1c / 4]) << 32);
    gXhciDcbaap   = static_cast<uint64_t>(op[0x30 / 4]) | (static_cast<uint64_t>(op[0x34 / 4]) << 32);
    gXhciDbOff    = gXhciRegs.va[0x14 / 4] & ~3u;
    gXhciRtsOff   = gXhciRegs.va[0x18 / 4] & ~0x1fu;
    if (gXhciRtsOff && gXhciRtsOff + 0x40u <= 0x8000u) {
        const volatile uint32_t *ir0 = gXhciRegs.va + (gXhciRtsOff + 0x20u) / 4;
        gXhciIman   = ir0[0];
        gXhciErstsz = ir0[2];
        gXhciErstba = static_cast<uint64_t>(ir0[4]) | (static_cast<uint64_t>(ir0[5]) << 32);
        gXhciErdp   = static_cast<uint64_t>(ir0[6]) | (static_cast<uint64_t>(ir0[7]) << 32);
    }
    if (gHost) {
        native_usb_stats[46] = (native_usb_stats[46] & 0xffff00ffu) | (static_cast<uint32_t>(gHost->getPowerState()) << 8);
    }
    OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
    OSIterator *devices = match ? IOService::getMatchingServices(match) : nullptr;
    uint32_t count = 0;
    while (OSObject *object = devices ? devices->getNextObject() : nullptr) {
        ++count;
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, object);
        OSNumber *vendor = entry ? OSDynamicCast(OSNumber, entry->getProperty("idVendor")) : nullptr;
        OSNumber *product = entry ? OSDynamicCast(OSNumber, entry->getProperty("idProduct")) : nullptr;
        if (vendor && product) {
            native_usb_stats[53] = (vendor->unsigned32BitValue() << 16) | (product->unsigned32BitValue() & 0xffffu);
        }
    }
    native_usb_stats[52] = count;
    OSSafeReleaseNULL(devices);
    OSSafeReleaseNULL(match);
}

static void roleThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "caihong-usb-role");
    for (;;) {
        IOLockLock(gRoleLock);
        while (gRoleWanted == gRoleApplied) {
            if (gRoleApplied != kRoleHost) {
                IOLockSleep(gRoleLock, &gRoleWanted, THREAD_UNINT);
            } else {
                uint64_t deadline;
                clock_interval_to_deadline(1, kSecondScale, &deadline);
                IOLockSleepDeadline(gRoleLock, &gRoleWanted, deadline, THREAD_UNINT);
                hostStats();
            }
        }
        const int role = gRoleWanted;
        IOLockUnlock(gRoleLock);
        if (role == kRoleHost) gDeviceStackAllowed = false;
        leaveRole(gRoleApplied);
        gRoleApplied = kRoleNone;
        enterRole(role);
        gRoleApplied = role;
        if (role == kRoleHost) hostStats();
        native_usb_stats[44] = static_cast<uint32_t>(role) |
                               (static_cast<uint32_t>(gRoleWanted) << 8) |
                               (static_cast<uint32_t>(gCoreRole) << 16);
        native_usb_stats[45] = native_usb_stats[45] + 1;
        native_usb_stats[35] = ((native_usb_stats[35] & 0xffffu) + 1u) | (static_cast<uint32_t>(role == kRoleDevice) << 16);
    }
}

extern "C" void qcom_dwc3_vbus(int online) {
    gVbusOn = (online != 0) ? 1 : 0;
    cableChanged();
}

extern "C" void qcom_dwc3_orientation(int orientation, uint32_t muxCtrl) {
    __atomic_fetch_add(&gAltmodeNotifyCount, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gAltmodeLastMux, muxCtrl, __ATOMIC_RELAXED);
    if (orientation == 0 || orientation == 1) {
        __atomic_store_n(&gOrientation, orientation, __ATOMIC_RELEASE);
    }
}

extern "C" void qcom_dwc3_host_load(int result) {
    native_usb_stats[46] = static_cast<uint32_t>(result) << 16;
}

static void ucsiStats() {
    native_usb_stats[40] = static_cast<uint32_t>(gUcsi.state) | (gUcsi.version << 16);
    native_usb_stats[41] = gUcsi.status;
    native_usb_stats[42] = gUcsi.cci;
    native_usb_stats[43] = gUcsi.changes | (gUcsi.errors << 16);
}

extern "C" uint32_t qcom_ucsi_start(uint8_t *out) {
    const uint32_t n = ucsi_start(&gUcsi, out);
    ucsiStats();
    return n;
}

extern "C" uint32_t qcom_ucsi_receive(const uint8_t *data, uint32_t length, uint8_t *out) {
    const uint32_t n = ucsi_receive(&gUcsi, data, length, out);
    ucsiStats();
    if (gUcsi.state == kUcsiReady && !n) cableChanged();
    return n;
}

extern "C" uint32_t qcom_ucsi_tick(uint8_t *out) {
    const uint32_t n = ucsi_tick(&gUcsi, out);
    ucsiStats();
    return n;
}

extern "C" bool qcom_ucsi_polling(void) { return gUcsi.polling != 0; }

extern "C" bool opd2404_usb_active(void) {
    return static_cast<int>(__atomic_load_n(&native_usb_stats[0], __ATOMIC_ACQUIRE)) >= 2;
}

extern "C" bool qcom_dwc3_bring_up(void) { return bringUp(); }

extern "C" void qcom_dwc3_publish(void) {
    do {
        OSData *zero = OSData::withBytes("\0\0\0\0", 1);
        QcomDwc3Nub *nub = OSTypeAlloc(QcomDwc3Nub);
        IOService *platform = IOService::getPlatform();
        IODeviceMemory *range = IODeviceMemory::withRange(kAppleWindow, 0x1000);
        const OSObject *rangeObj = range;
        OSArray *ranges = range ? OSArray::withObjects(&rangeObj, 1) : nullptr;
        if (!nub || !nub->init() || !ranges || !zero) { stage(-12); break; }
        nub->setDeviceMemory(ranges);
        nub->setName("usb-drd0");
        nub->setProperty("bus-number", zero);
        nub->setProperty("configuration-string", const_cast<char *>("standardMuxOnly"), 16);
        nub->setProperty("u1-init-disable", true);
        nub->setProperty("u2-init-disable", true);
        if (!nub->attach(platform)) { stage(-13); break; }
        attachNubPower(nub);
        nub->registerService();
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(range);
        OSSafeReleaseNULL(zero);
        stage(10);

        QcomDwc3Xdci *controller = OSTypeAlloc(QcomDwc3Xdci);
        if (!controller || !controller->init()) { stage(-14); break; }
        if (!controller->attach(nub)) { stage(-15); break; }
        const bool started = controller->start(nub);
        native_usb_stats[19] = started ? 1u : 0u;
        if (!started) { stage(-16); break; }
        stage(11);
        gController = controller;
        gDeviceNub = nub;
        gActiveNub = nub;

        thread_t thread = nullptr;
        unsigned forced = 0;
        PE_parse_boot_argn("usb-host", &forced, sizeof(forced));
        gRoleLock = IOLockAlloc();
        if (!gRoleLock ||
            !mapRegion(gGlobals, kAppleWindow, 0x1000) ||
            !mapRegion(gXhciRegs, kCore, 0x8000) ||
            kernel_thread_start(roleThread, nullptr, &thread) != KERN_SUCCESS) {
            stage(-17);
            break;
        }
        gDwc3Ver = gGlobals.va[0x1a0 / 4];
        thread_deallocate(thread);
        if (forced && kernel_thread_start(forceHostThread, reinterpret_cast<void *>(static_cast<uintptr_t>(forced)), &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        if (gVbusOn < 0 && !gUcsi.status_valid) gVbusOn = 1;
        cableChanged();
        stage(12);
    } while (false);
}

extern "C" int opd2404_usb_get_role(void) {
    return __atomic_load_n(&gRoleOverride, __ATOMIC_ACQUIRE);
}

extern "C" int opd2404_usb_set_role(int mode) {
    if (mode < 0 || mode > 3) return 22; // EINVAL
    __atomic_store_n(&gRoleOverride, mode, __ATOMIC_RELEASE);
    cableChanged();
    return 0;
}

extern "C" unsigned opd2404_usb_report(char *out, size_t room) {
    if (!out || room < 64) return 0;
    uint32_t gfsr = 0, cbfsr = 0, fsynr0 = 0;
    uint64_t cbfar = 0;
    if (gSmmu.va) {
        gfsr = gSmmu.va[0x48 / 4];
        const volatile uint32_t *cb = gSmmu.va + (gSmmuPages + gSmmuBank) * 1024u;
        cbfsr = cb[kCbFsr / 4];
        cbfar = static_cast<uint64_t>(cb[kCbFar / 4]) | (static_cast<uint64_t>(cb[kCbFar / 4 + 1]) << 32);
        fsynr0 = cb[kCbFsynr0 / 4];
    }
    uint32_t dsts = 0, gctl = 0, ltssm = 0;
    if (gGlobals.va) {
        gctl = gGlobals.va[0x110 / 4];
        ltssm = gGlobals.va[0x164 / 4];
        dsts = gGlobals.va[0x70c / 4];
    }
    uint32_t xdciDesc = 0, xdciPend = 0, xdciPs = 0;
    if (gController) {
        const uint8_t *raw = reinterpret_cast<const uint8_t *>(gController);
        xdciDesc = (*reinterpret_cast<const uint64_t *>(raw + 360) != 0) ? 1u : 0u;
        xdciPend = (*reinterpret_cast<const uint64_t *>(raw + 384) != 0) ? 1u : 0u;
        xdciPs   = static_cast<uint32_t>(gController->getPowerState());
    }
    if (gCoreRole == kRoleHost) hostStats();
    int n = snprintf(out, room,
        "OPD2404 usb: stage=%d id=0x%x(ver=0x%x) ss=%u rails=0x%x gdsc=0x%x/0x%x smmu=0x%x(id2=0x%x,tcr2=0x%x) flt=0x%x/0x%x(far=0x%llx,syn=0x%x) rep=0x%x qmp=0x%x ori=%d(alt=%u,mux=%u,g29=0x%x,tc=0x%x)\n"
        "  role: applied=%d wanted=%d core=%d override=%d chg=%u vbus=%d irqs=%u(reg=%u,en=%u,dis=%u) kext=0x%x/0x%x\n"
        "  ucsi: st=%u ver=0x%x conn=%d usb=%d partner=%d status=0x%x cci=0x%x chg=%u err=%u\n"
        "  xdci: start=%u pwr_on=%u pwr_off=%u forced=%u rc=0x%x ps=%u desc=%u/%u rst=0x%x dsts=0x%x gctl=0x%x ltssm=0x%x\n"
        "  xhci: st=0x%x forced_pwr=%u ports=%u cmd=0x%x sts=0x%x pg=0x%x rts=0x%x db=0x%x p1=0x%x p2=0x%x hcs1=0x%x iman=0x%x crcr=0x%llx erdp=0x%llx devs=%u last=0x%x\n",
        static_cast<int>(native_usb_stats[0]), native_usb_stats[1], gDwc3Ver, gSuperSpeed ? 1u : 0u,
        native_usb_stats[9], native_usb_stats[5], native_usb_stats[6],
        native_usb_stats[7], gSmmuIdr2, gSmmuTcr2,
        gfsr, cbfsr, (unsigned long long)cbfar, fsynr0, native_usb_stats[8], native_usb_stats[33],
        __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gAltmodeNotifyCount, __ATOMIC_RELAXED),
        __atomic_load_n(&gAltmodeLastMux, __ATOMIC_RELAXED),
        gGpio29State, gQmpTypecStatus,
        gRoleApplied, gRoleWanted, gCoreRole, __atomic_load_n(&gRoleOverride, __ATOMIC_ACQUIRE),
        native_usb_stats[45], gVbusOn, native_usb_stats[11], gNubReg, gNubEn, gNubDis, native_usb_stats[21], native_usb_stats[46],
        static_cast<unsigned>(gUcsi.state), gUcsi.version, gUcsi.connected, gUcsi.usb, gUcsi.partner,
        gUcsi.status, gUcsi.cci, gUcsi.changes, gUcsi.errors,
        native_usb_stats[19], native_usb_stats[12], native_usb_stats[13], gXdciPowerForced,
        native_usb_stats[20], xdciPs, xdciDesc, xdciPend, native_usb_stats[14],
        dsts, gctl, ltssm,
        native_usb_stats[46], gHostPowerForced, gHostPortsPowered,
        native_usb_stats[47], native_usb_stats[48],
        gXhciPagesize, gXhciRtsOff, gXhciDbOff,
        native_usb_stats[49], native_usb_stats[50], native_usb_stats[51],
        gXhciIman, (unsigned long long)gXhciCrcr, (unsigned long long)gXhciErdp,
        native_usb_stats[52], native_usb_stats[53]);
    return (n > 0 && static_cast<size_t>(n) < room) ? static_cast<unsigned>(n) : 0u;
}
