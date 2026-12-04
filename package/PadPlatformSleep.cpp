// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 wake source for macOS platform sleep (boot argument platform-sleep=1). ArmCpu keeps the boot core in a masked wait with the
// other cores off; this file registers the PMK8550 power key as the wake source and acknowledges everything else behind the same line.
//
// The stock FDT places the power key on PMK8550 PON interrupt bit 7. The SPMI arbiter (spmi@c42d000, EE 0) gathers the PMIC
// peripheral interrupts into its periph_irq: PDC pin 1, which the PDC
// (qcom,pdc-ranges 0 -> 480) forwards as SPI 481, INTID 513. The layout is the mainline spmi-pmic-arb version 7 and qcom-pdc 3.2 one:
// per APID in the "chnls" window +0x100 ACC_ENABLE, +0x104 IRQ_STATUS, +0x108 IRQ_CLEAR; owner status words at "intr" + 0x1000 * EE;
// in the peripheral 0x10 RT_STS, 0x11 SET_TYPE, 0x12 POLARITY_HIGH, 0x13 POLARITY_LOW, 0x14 LATCHED_CLR, 0x15 EN_SET.
//
// The service runs only with platform-sleep=1, so the stock boot keeps sleep-disabled and never reaches this path. The interrupt is
// attached while awake too: the handler clears the arbiter statuses so the shared line drops, and the button monitor keeps polling the
// PON levels as before. The wake check runs on the boot core with interrupts masked and must not sleep.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "ArmCpuSleep.h"
#include "PadGunyahWatchdog.h"
extern "C" {
#include "BootResetCore.h"
}

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" int armcpu_sleep_register(const struct armcpu_sleep_board *) __attribute__((weak_import));
extern "C" uint32_t arm64_opd2404_platform_sleep_ready;
extern "C" volatile struct armcpu_sleep_stats armcpu_sleep_stats __attribute__((weak_import));

extern "C" {
// Stage, will-sleep notifications, power-key wakes, wake checks, other APIDs acknowledged, register result,
// interrupt attach result, PDC version, timer wakes, other wakes, successful and failed watchdog refreshes, GIC readback.
volatile int32_t opd2404_platform_sleep_stats[13];
}

namespace {
constexpr uint64_t kCore = 0xc400000, kObsrvr = 0xc440000, kChnls = 0xc500000, kIntr = 0xc4c0000, kCnfg = 0xc42d000, kPdc = 0xb220000;
constexpr uint32_t kPonPpid = 0x013;
constexpr uint8_t kPowerBit = 1u << 7;
constexpr uint32_t kAccEnable = 0x100, kIrqStatus = 0x104, kIrqClear = 0x108;
constexpr uint8_t kSetType = 0x11, kPolHigh = 0x12, kPolLow = 0x13, kLatchedClr = 0x14, kEnSet = 0x15;
constexpr uint32_t kPdcPin = 1, kSpi = 481, kPdcVersion = 0x1000, kPdcCfg = 0x110, kPdcEnableBank = 0x10;
constexpr uint32_t kWakeEventSource = 0x1;   // kIOPMWakeEventSource (IOPMPrivate.h)

struct Window { IOMemoryMap *map; volatile uint32_t *va; };
Window gCore, gCnfg, gObs, gChn, gIntr, gPdc;
br_arbiter gArb;
int gPon = -1;
uint32_t gApids;

void count(unsigned index) {
    __atomic_add_fetch(&opd2404_platform_sleep_stats[index], 1, __ATOMIC_RELAXED);
}

bool mapWindow(Window &w, uint64_t base, uint64_t size) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
volatile uint32_t *apidReg(int apid, uint32_t reg) {
    return gChn.va + (BR_CHNL_APID_STRIDE * (uint32_t)apid + reg) / 4;
}
void fail(int step, int error) {
    opd2404_platform_sleep_stats[0] = -step;
    IOLog("caihong sleep: stage %d failed (%d)\n", step, error);
}
int findApid(uint32_t ppid) {
    int found = -1;
    for (uint32_t i = 0; i < gApids; ++i) {
        const uint32_t map = gCore.va[(BR_APID_MAP + 4 * i) / 4];
        if (!map || ((map >> 8) & 0xfff) != ppid) continue;
        const bool irqOwner = (map >> 24) & 1;
        if (irqOwner && (gCnfg.va[(BR_CNFG_OWNER + 4 * i) / 4] & 7u) == gArb.ee) found = (int)i;
    }
    return found;
}
// Rising edge of the active-high power key, latched state cleared, then enabled in the peripheral and arbiter.
// A command that ends with an error (the peripheral NACKs while its power state settles) retries the whole sequence.
int armPowerKey(int apid) {
    for (unsigned attempt = 0;; ++attempt) {
        uint8_t type = 0, high = 0, low = 0;
        int rc = br_read8(gObs.va, &gArb, apid, kSetType, &type);
        unsigned step = 1;
        if (!rc) { step = 2; rc = br_read8(gObs.va, &gArb, apid, kPolHigh, &high); }
        if (!rc) { step = 3; rc = br_read8(gObs.va, &gArb, apid, kPolLow, &low); }
        if (!rc) { step = 4; rc = br_write8(gChn.va, apid, kSetType, type | kPowerBit); }
        if (!rc) { step = 5; rc = br_write8(gChn.va, apid, kPolHigh, high | kPowerBit); }
        if (!rc) { step = 6; rc = br_write8(gChn.va, apid, kPolLow, low & ~kPowerBit); }
        if (!rc) { step = 7; rc = br_write8(gChn.va, apid, kLatchedClr, kPowerBit); }
        if (!rc) { step = 8; rc = br_write8(gChn.va, apid, kEnSet, kPowerBit); }
        if (!rc) {
            uint8_t enabled = 0;
            step = 9;
            rc = br_read8(gObs.va, &gArb, apid, kEnSet, &enabled);
            if (!rc && !(enabled & kPowerBit)) rc = 3;
        }
        if (!rc) {
            *apidReg(apid, kAccEnable) = 1;
            __asm__ volatile("dsb sy" ::: "memory");
            if (*apidReg(apid, kAccEnable) & 1u) return 0;
            step = 10;
            rc = 3;
        }
        if (attempt == 3) return (int)((step << 2) | (unsigned)rc);
        IOSleep(25);   // setup runs on its own thread, not during a sleep
    }
}

// A genuine wake remains pending until the awake handler acknowledges it. Latched status catches short presses as well.
bool handlePending(bool asleep) {
    bool wake = false;
    for (uint32_t word = 0; word * 32 < gApids; ++word) {
        uint32_t pending = gIntr.va[word];
        while (pending) {
            const int apid = (int)(word * 32 + __builtin_ctz(pending));
            pending &= pending - 1;
            if (uint32_t(apid) >= gApids) continue;
            if (apid != gPon) {
                *apidReg(apid, kIrqClear) = 0xff;
                count(4);
                continue;
            }
            const uint32_t status = *apidReg(apid, kIrqStatus);
            if (asleep && (status & kPowerBit)) {
                wake = true;
                continue;
            }
            *apidReg(apid, kIrqClear) = status;
            if (status) br_write8(gChn.va, apid, kLatchedClr, (uint8_t)status);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return wake;
}

void sleepIrq(void *) { (void)handlePending(false); }

int shouldWake(uint32_t intid) {
    if (intid != 32u + kSpi) return 0;
    count(3);
    return handlePending(true);
}

// Every 10 s while asleep: the Gunyah watchdog the desktop keepalive refreshes is not serviced by a frozen userspace thread, so the
// boot core keeps feeding it (0x86000007, the same SMC the firmware handoff uses).
bool refreshWatchdog() {
    const bool refreshed = PadGunyahWatchdog::refresh();
    count(refreshed ? 10 : 11);
    return refreshed;
}
void tick() { (void)refreshWatchdog(); }

const uint32_t kWakeSpis[] = {32u + kSpi};
const armcpu_sleep_board kBoard = {tick, shouldWake, nullptr, kWakeSpis, 1, tick, 10};

const char *wakeReason() {
    if (armcpu_sleep_stats.last_reason == ArmcpuWakeSource && armcpu_sleep_stats.last_intid == 32u + kSpi)
        return "caihong power key";
    if (armcpu_sleep_stats.last_reason == ArmcpuWakeTimer)
        return "caihong qualification timer";
    return nullptr;
}

IOReturn sleepWake(void *, void *, UInt32 message, IOService *, void *, vm_size_t) {
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (message == kIOMessageSystemWillSleep) {
        count(1);
    } else if (message == kIOMessageSystemWillPowerOn) {
        const char *reason = wakeReason();
        if (root && reason) root->claimSystemWakeEvent(root, kWakeEventSource, reason);
    } else if (message == kIOMessageSystemHasPoweredOn) {
        const char *reason = wakeReason();
        if (armcpu_sleep_stats.last_reason == ArmcpuWakeSource && reason) count(2);
        else if (armcpu_sleep_stats.last_reason == ArmcpuWakeTimer) count(8);
        else count(9);
        IOLog("caihong sleep: resumed (reason %u, INTID %u)\n", armcpu_sleep_stats.last_reason, armcpu_sleep_stats.last_intid);
        if (root && reason) root->requestUserActive(root, reason);
    }
    return kIOReturnSuccess;
}

void sleepThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "caihong sleep");
    if (!armcpu_spi_attach || !armcpu_sleep_register || !&armcpu_sleep_stats) {
        fail(1, -78);
        return;
    }
    gArb.ee = 0;
    if (!mapWindow(gCore, kCore, 0x3000) || !mapWindow(gCnfg, kCnfg, 0x4000) ||
        !mapWindow(gIntr, kIntr, 0x1000) || !mapWindow(gPdc, kPdc, 0x2000)) {
        fail(1, -12);
        return;
    }
    gArb.core = gCore.va;
    gArb.cnfg = gCnfg.va;
    const uint32_t version = gCore.va[0];
    gApids = gCore.va[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
    if (version < BR_VERSION_V7_MIN || version >= BR_VERSION_V8_MIN || !gApids || gApids > 1024) {
        fail(2, (int)version);
        return;
    }
    if (!mapWindow(gObs, kObsrvr, ((uint64_t)BR_OBS_APID_STRIDE * gApids + 0xfff) & ~0xfffull) ||
        !mapWindow(gChn, kChnls, (uint64_t)BR_CHNL_APID_STRIDE * gApids)) {
        fail(3, -12);
        return;
    }
    gPon = findApid(kPonPpid);
    if (gPon < 0) {
        fail(4, -2);
        return;
    }
    IONotifier *notifier = nullptr;
    for (unsigned tries = 0; tries <= 240 && !notifier; ++tries) {
        if (IOService::getPMRootDomain()) notifier = registerSleepWakeInterest(&sleepWake, nullptr, nullptr);
        if (!notifier) IOSleep(250);
    }
    if (!notifier) {
        fail(8, -4);
        return;
    }
    if (!refreshWatchdog()) {
        notifier->remove();
        fail(9, -5);
        return;
    }
    int rc = armcpu_sleep_register(&kBoard);
    opd2404_platform_sleep_stats[5] = rc;
    if (rc) {
        notifier->remove();
        fail(7, rc);
        return;
    }
    rc = armPowerKey(gPon);
    if (rc) {
        notifier->remove();
        fail(5, rc);
        return;
    }
    // PDC pin 1: level high, enabled. Version 3.2 keeps the enable in the pin's own config word.
    const uint32_t pdcVersion = gPdc.va[kPdcVersion / 4];
    opd2404_platform_sleep_stats[7] = (int32_t)pdcVersion;
    volatile uint32_t &pdcPin = gPdc.va[(kPdcCfg + 4 * kPdcPin) / 4];
    volatile uint32_t &pdcBank = gPdc.va[(kPdcEnableBank + 4 * (kPdcPin / 32)) / 4];
    const uint32_t pdcBankBit = 1u << (kPdcPin % 32);
    if (pdcVersion >= 0x30200) {
        pdcPin = (pdcPin & ~7u) | (1u << 3) | 4u;
    } else {
        pdcPin = (pdcPin & ~7u) | 4u;
        pdcBank = pdcBank | pdcBankBit;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    const bool pdcEnabled = pdcVersion >= 0x30200 ? (pdcPin & (1u << 3)) != 0 : (pdcBank & pdcBankBit) != 0;
    if (!pdcEnabled || (pdcPin & 7u) != 4u) {
        notifier->remove();
        fail(11, -5);
        return;
    }
    uint32_t gicFlags = 0;
    for (unsigned tries = 0;; ++tries) {
        rc = armcpu_spi_attach(32u + kSpi, false, sleepIrq, nullptr, &gicFlags, nullptr);
        if (rc != kIOReturnNotReady || tries == 240) break;
        IOSleep(250);
    }
    opd2404_platform_sleep_stats[6] = rc;
    opd2404_platform_sleep_stats[12] = int32_t(gicFlags);
    if (rc || (gicFlags & 7u) != 3u) {   // enabled, group 1, level
        notifier->remove();
        fail(6, rc ? rc : -5);
        return;
    }
    if (!refreshWatchdog()) {
        notifier->remove();
        fail(9, -5);
        return;
    }
    __atomic_store_n(&arm64_opd2404_platform_sleep_ready, 1u, __ATOMIC_RELEASE);
    opd2404_platform_sleep_stats[0] = 2;
    IOLog("caihong sleep: power key armed (APID %d, SPI %u, PDC %x)\n", gPon, kSpi, pdcVersion);
}
}  // namespace

extern "C" void opd2404_platform_sleep_start(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("platform-sleep", &enabled, sizeof enabled) || enabled != 1) return;
    int32_t idle = 0;
    if (!__atomic_compare_exchange_n(&opd2404_platform_sleep_stats[0], &idle, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(sleepThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else fail(10, -12);
}

extern "C" unsigned opd2404_platform_sleep_report(char *out, size_t room) {
    if (!out || !room) return 0;
    const int n = snprintf(out, room,
        "OPD2404 sleep: stage=%d sleeps=%d key_wakes=%d checks=%d cleared=%d register=%d attach=%d pdc=%x "
        "timer_wakes=%d other_wakes=%d watchdog_refreshes=%d watchdog_failures=%d gic=%x\n",
        opd2404_platform_sleep_stats[0], opd2404_platform_sleep_stats[1], opd2404_platform_sleep_stats[2],
        opd2404_platform_sleep_stats[3], opd2404_platform_sleep_stats[4], opd2404_platform_sleep_stats[5],
        opd2404_platform_sleep_stats[6], (unsigned)opd2404_platform_sleep_stats[7], opd2404_platform_sleep_stats[8],
        opd2404_platform_sleep_stats[9], opd2404_platform_sleep_stats[10], opd2404_platform_sleep_stats[11],
        (unsigned)opd2404_platform_sleep_stats[12]);
    return n <= 0 ? 0 : (size_t)n < room ? (unsigned)n : 0;
}
