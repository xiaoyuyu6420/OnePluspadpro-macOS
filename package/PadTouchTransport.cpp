// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 SPI0 handoff. Take the QUP1 S4 branch votes before querying GENI.
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/crypto/sha2.h>
#include <libkern/OSByteOrder.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "PadQupSerialVote.h"
extern "C" {
#include "GeniSpi.h"
#include "NvtProtocol.h"
}

namespace {
struct TouchTransport {
    uint32_t voteBefore, voteHeld, branches[5], gpio[6];
    geni_spi_info engine;
    uint32_t serialStatus;
    uint32_t gpiContext[3], smmuControl, streamMatches, streamMatch, streamRoute;
    uint32_t smmuId0, smmuId1, globalFault, invalidFaultSlots, firstInvalidFaultSlot;
    bool gpiRead, streamScanned;
    int result;
};

TouchTransport observed;
int stage;

void mark(int next) { __atomic_store_n(&stage, next, __ATOMIC_RELEASE); }

OSSharedPtr<IOMemoryMap> mapRegion(uint64_t address, size_t bytes, bool writable = false)
{
    OSSharedPtr<IOMemoryDescriptor> desc(IOMemoryDescriptor::withPhysicalAddress(
        address, bytes, writable ? kIODirectionInOut : kIODirectionIn), OSNoRetain);
    return OSSharedPtr<IOMemoryMap>(desc ? desc->map(kIOMapInhibitCache |
        (writable ? 0 : kIOMapReadOnly)) : nullptr, OSNoRetain);
}

uint32_t readRegister(void *base, uint32_t offset)
{
    return *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(base) + offset);
}

void writeRegister(void *base, uint32_t offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(base) + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

void *base(const OSSharedPtr<IOMemoryMap> &mapping)
{
    return reinterpret_cast<void *>(mapping->getVirtualAddress());
}

void inspectGpiHandoff(TouchTransport &s)
{
    // For the two SPI0 DMA specifiers, the stock driver selects static GPII 0.
    // Its context offsets are relative to gpi-top minus qcom,gpi-ee-offset.
    constexpr uint64_t eeBase = 0xa00000 - 0x10000;
    auto contexts = mapRegion(eeBase + 0x20000, 0x2000);
    if (!contexts) { s.result = -12; return; }
    s.gpiContext[0] = readRegister(base(contexts), 0);       // TX context 0
    s.gpiContext[1] = readRegister(base(contexts), 0x80);    // RX context 0
    s.gpiContext[2] = readRegister(base(contexts), 0x1000);  // event context 0
    for (uint32_t context : s.gpiContext) {
        if (context == UINT32_MAX) { s.result = -19; return; }
    }
    s.gpiRead = true;

    // The GPI master has its own apps_smmu stream. Inspect the legacy match
    // table used by the running UFS driver without changing any stream or bank.
    auto global = mapRegion(0x15000000, 0x1000);
    if (!global) { s.result = -12; return; }
    void *regs = base(global);
    s.smmuControl = readRegister(regs, 0);
    s.smmuId0 = readRegister(regs, 0x20);
    s.smmuId1 = readRegister(regs, 0x24);
    s.globalFault = readRegister(regs, 0x48);
    s.firstInvalidFaultSlot = UINT32_MAX;
    const unsigned groups = s.smmuId0 & 255u;
    if ((s.smmuControl & 9u) || s.smmuId0 == UINT32_MAX || !(s.smmuId0 & (1u << 27)) ||
        !groups || groups > 128) { s.result = -95; return; }
    constexpr uint32_t stream = 0xb6;
    for (unsigned index = 0; index < groups; ++index) {
        const uint32_t match = readRegister(regs, 0x800 + 4 * index);
        if (match == UINT32_MAX) { s.result = -19; return; }
        if (!(match & (1u << 31))) {
            const uint32_t route = readRegister(regs, 0xc00 + 4 * index);
            if (route == UINT32_MAX) { s.result = -19; return; }
            // The shared ArmSmmu4K attach path requires the target slot to fault.
            if (route == (2u << 16)) {
                if (!s.invalidFaultSlots) s.firstInvalidFaultSlot = index;
                ++s.invalidFaultSlots;
            }
            continue;
        }
        const uint32_t mask = (match >> 16) & 0x7fff;
        if ((match ^ stream) & ~mask & 0xffff) continue;
        if (++s.streamMatches == 1) {
            s.streamMatch = match;
            s.streamRoute = readRegister(regs, 0xc00 + 4 * index);
            if (s.streamRoute == UINT32_MAX) { s.result = -19; return; }
        }
    }
    s.streamScanned = true;
}

void inspect(TouchTransport &s)
{
    // GCC offsets and vote bits are from the stock pineapple clock driver.
    auto vote = mapRegion(0x152000, 0x1000, true);
    auto wrapperClocks = mapRegion(0x123000, 0x1000);
    auto serialClock = mapRegion(0x118000, 0x1000);
    if (!vote || !wrapperClocks || !serialClock) { s.result = -12; return; }
    s.voteBefore = readRegister(base(vote), 8);
    if (s.voteBefore == UINT32_MAX) { s.result = -19; return; }
    constexpr uint32_t clocks = (0xfu << 18) | (1u << 26);
    writeRegister(base(vote), 8, s.voteBefore | clocks);
    s.voteHeld = readRegister(base(vote), 8);
    mark(2);
    bool running = false;
    for (unsigned retry = 0; retry < 25; ++retry) {
        const uint32_t offsets[] = {0x154, 0x144, 0x13c, 0x140};
        for (unsigned i = 0; i < 4; ++i)
            s.branches[i] = readRegister(base(wrapperClocks), offsets[i]);
        s.branches[4] = readRegister(base(serialClock), 0x3bc);
        running = (s.voteHeld & clocks) == clocks;
        for (unsigned i = 0; i < 5; ++i) {
            const uint32_t cb = s.branches[i];
            const bool ahbHardwareGating = (i == 2 || i == 3) && (cb & 2);
            running &= cb != UINT32_MAX && (!(cb & (1u << 31)) || ahbHardwareGating);
        }
        if (running) break;
        IOSleep(1);
    }
    if (!running) { s.result = -110; }
    else {
        // pineapple TLMM has a 1 MiB register prefix within its FDT window.
        mark(3);
        auto spiPins = mapRegion(0x0f130000, 4 * 0x1000);
        auto panelPins = mapRegion(0x0f1a1000, 2 * 0x1000);
        auto wrapper = mapRegion(0xac0000, 0x2000);
        auto engine = mapRegion(0xa90000, 0x4000);
        if (!spiPins || !panelPins || !wrapper || !engine) s.result = -12;
        else {
            for (unsigned i = 0; i < 4; ++i)
                s.gpio[i] = readRegister(base(spiPins), i * 0x1000);
            s.gpio[4] = readRegister(base(panelPins), 0);
            s.gpio[5] = readRegister(base(panelPins), 0x1000);
            mark(4);
            geni_spi spi{};
            spi.se = {base(engine), readRegister, nullptr, nullptr};
            spi.wrapper = {base(wrapper), readRegister, nullptr, nullptr};
            s.serialStatus = readRegister(base(engine), SE_GENI_STATUS);
            s.result = geni_spi_read_info(&spi);
            s.engine = spi.info;
            if (!s.result && s.engine.protocol != GENI_PROTO_SPI) s.result = GENI_ERR_PROTO;
            if (!s.result && (s.engine.if_disable & GENI_FIFO_IF_DISABLE)) inspectGpiHandoff(s);
        }
    }
    // Only the bits acquired by this observation are released.
    const uint32_t acquired = clocks & ~s.voteBefore;
    if (acquired)
        writeRegister(base(vote), 8, readRegister(base(vote), 8) & ~acquired);
}

#include "PadTouchGpio.inc"
#include "PadPogoUart.inc"

void observe(void *context, wait_result_t)
{
    thread_set_thread_name(current_thread(), "caihong-touch");
    // The desktop watchdog and UFS trace are active before reading the bus.
    IOSleep(6000);
    TouchTransport result{};
    mark(1);
    const uintptr_t flags = reinterpret_cast<uintptr_t>(context);
    if (flags & 1) {
        inspect(result);
        observed = result;
        mark(5);
    }
    if (flags & 2) opd2404_hid_start(true);
    if (flags & 1) padRunTouchWire(result);
    thread_terminate(current_thread());
}
}

extern "C" void opd2404_touch_start(void)
{
    unsigned touch = 0, pogo = 0;
    PE_get_default("opd2404-touch-transport", &touch, sizeof(touch));
    PE_get_default("opd2404-pogo-keyboard", &pogo, sizeof(pogo));
    uintptr_t flags = (touch == 1 ? 1u : 0u) | (pogo == 1 ? 2u : 0u);
    if (!flags) return;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(observe, reinterpret_cast<void *>(flags), &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
}

extern "C" unsigned opd2404_touch_report(char *text, size_t size, bool includeHandoff)
{
    const int current = __atomic_load_n(&stage, __ATOMIC_ACQUIRE);
    if (!current || !size) return 0;
    int n = 0;
    if (current < 5) n = snprintf(text, size, "OPD2404 touch: stage=%d\n", current);
    else if (includeHandoff) {
        const TouchTransport &s = observed;
        n = snprintf(text, size, "OPD2404 touch: stage=%d result=%d vote=%08x,%08x "
          "branches=%08x,%08x,%08x,%08x,%08x pins=%08x,%08x,%08x,%08x,%08x,%08x "
          "wrapper=%08x revision=%08x protocol=%u if_disable=%08x fifo=%u,%u "
          "gpi_read=%u gpi_ctx=%08x,%08x,%08x stream_scanned=%u scr0=%08x "
          "sid_b6_matches=%u smr=%08x s2cr=%08x id0=%08x id1=%08x gfsr=%08x "
          "invalid_fault_slots=%u first_invalid_fault=%08x\n",
          current, s.result, s.voteBefore, s.voteHeld, s.branches[0], s.branches[1],
          s.branches[2], s.branches[3], s.branches[4], s.gpio[0], s.gpio[1], s.gpio[2],
          s.gpio[3], s.gpio[4], s.gpio[5], s.engine.qup_hw_version, s.engine.fw_revision,
          s.engine.protocol, s.engine.if_disable, s.engine.tx_fifo_depth, s.engine.fifo_width_bits,
          unsigned(s.gpiRead), s.gpiContext[0], s.gpiContext[1], s.gpiContext[2],
          unsigned(s.streamScanned), s.smmuControl, s.streamMatches, s.streamMatch, s.streamRoute,
          s.smmuId0, s.smmuId1, s.globalFault, s.invalidFaultSlots, s.firstInvalidFaultSlot);
    }
    if (n < 0 || static_cast<size_t>(n) >= size) return 0;
    const int extra = snprintf(text + n, size - n,
        "OPD2404 touch-wire: stage=%u reset=%u trim=%06x fw=%02x protocol=%02x probe_fw=%02x packets=%u contacts=%u bad=%u id=%06x dl_stage=%u dl_rc=%d attempt=%u written=%u fw_inv=%02x pid=%04x heartbeat=%u wdt=%u idle=%u sum=%02x irq_hi=%u sense=%u edges=%u state=%02x acks=%u recovery=%u fault_code=%02x fault_state=%02x fw_history=%08x bad_head=%08x deferred=%u suspend_acks=%u resumes=%u resume_errors=%u gesture_wakes=%u panel_irqs=%u waits=%u timeouts=%u polls=%u idle_waits=%u state_changes=%u",
        __atomic_load_n(&padTouchBusState, __ATOMIC_ACQUIRE), __atomic_load_n(&padTouchReset, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchTrim, __ATOMIC_RELAXED), __atomic_load_n(&padTouchFw, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchProtocol, __ATOMIC_RELAXED), __atomic_load_n(&padTouchProbeFw, __ATOMIC_RELAXED), __atomic_load_n(&padTouchPackets, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchContacts, __ATOMIC_RELAXED), __atomic_load_n(&padTouchBadPackets, __ATOMIC_RELAXED), padTouchId,
        __atomic_load_n(&padTouchDownloadStage, __ATOMIC_RELAXED), padTouchDownloadResult,
        __atomic_load_n(&padTouchAttempt, __ATOMIC_RELAXED), __atomic_load_n(&padTouchWritten, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchFwInverse, __ATOMIC_RELAXED), __atomic_load_n(&padTouchPid, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchHeartbeat, __ATOMIC_RELAXED), __atomic_load_n(&padTouchWdt, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchEmptyBus, __ATOMIC_RELAXED), __atomic_load_n(&padTouchChecksum, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchIrqHigh, __ATOMIC_RELAXED), __atomic_load_n(&padTouchSense, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchEdges, __ATOMIC_RELAXED), __atomic_load_n(&padTouchControllerState, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchModeAcks, __ATOMIC_RELAXED), __atomic_load_n(&padTouchRecovery, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchFaultCode, __ATOMIC_RELAXED), __atomic_load_n(&padTouchFaultState, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchHistory, __ATOMIC_RELAXED), __atomic_load_n(&padTouchBadHeader, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchRecoveryDeferred, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchSuspendAcks, __ATOMIC_RELAXED), __atomic_load_n(&padTouchResumes, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchResumeErrors, __ATOMIC_RELAXED), __atomic_load_n(&padTouchGestureWakes, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchIrqs, __ATOMIC_RELAXED), __atomic_load_n(&padTouchWaits, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchTimeouts, __ATOMIC_RELAXED), __atomic_load_n(&padTouchPolls, __ATOMIC_RELAXED),
        __atomic_load_n(&padTouchIdleWaits, __ATOMIC_RELAXED), __atomic_load_n(&padTouchStateChanges, __ATOMIC_RELAXED));
    if (extra <= 0 || static_cast<size_t>(extra) >= size - n) return n;
    n += extra;
    n += opd2404_digitizer_report(text + n, size - n);
    if (static_cast<size_t>(n + 1) < size) { text[n++] = '\n'; text[n] = 0; }
    return n;
}

extern "C" unsigned opd2404_pogo_report(char *out, size_t size)
{
#define FIELD(name) __atomic_load_n(&pogoStats.name, __ATOMIC_RELAXED)
    if (!FIELD(stage) || !size) return 0;
    int n = snprintf(out, size, "OPD2404 pogo: stage=%u fw=%x if=%x clkdiv=%u status=%x wake=%u power=%u bytes=%u frames=%u sync=%u bad=%u attach=%u reports=%u rejected=%u awake=%u down=%u up=%u clients=%u pad=%u contacts=%u move=%u scroll=%u clicks=%u taps=%u gestures=%u media=%u pad_bad=%u pad_err=%u pad_reports=%u lifts=%u batt=%u:%u%% chg=%u raw=%02x ma=%u batt_pkts=%u batt_q=%u batt_sub=%02x irq=%u irq_ready=%u waits=%u timeouts=%u polls=%u\n",
        FIELD(stage), FIELD(firmware), FIELD(interface), FIELD(clock), FIELD(status), FIELD(wake),
        FIELD(power), FIELD(bytes), FIELD(frames), FIELD(syncs), FIELD(bad), FIELD(attaches),
        FIELD(reports), FIELD(rejected), FIELD(awakeAcks), FIELD(presses), FIELD(releases), FIELD(clients),
        FIELD(padFrames), FIELD(padContacts), FIELD(padMoves), FIELD(padScrolls), FIELD(padClicks), FIELD(padTaps),
        FIELD(padGestures), FIELD(mediaKeys),
        FIELD(padBad), FIELD(padRejected), FIELD(padTouchReports), FIELD(padLifts),
        FIELD(battValid), FIELD(battLevel), FIELD(battCharge), FIELD(battRawState), FIELD(battCurrentMa),
        FIELD(battPackets), FIELD(battQueries), FIELD(battLastSub),
        __atomic_load_n(&pogoIrqs, __ATOMIC_RELAXED),
        FIELD(irqReady), FIELD(waits), FIELD(timeouts), FIELD(polls));
    const unsigned activeWatchdogMs = FIELD(activeWatchdogMs);
    if (activeWatchdogMs && n > 0 && size_t(n) < size) {
        // Extend the existing line so both the input sysctl and trace parser
        // can read these fields. Keep the original line if it is all that fits.
        const size_t room = size - size_t(n) + 1;
        const int extra = snprintf(out + n - 1, room, " active_wd_ms=%u active_wd_data=%u active_wd_empty=%u active_wd_data_irq=%u\n",
            activeWatchdogMs, FIELD(activeWatchdogData), FIELD(activeWatchdogEmpty), FIELD(activeWatchdogDataIrq));
        if (extra > 0 && size_t(extra) < room) {
            n += extra - 1;
        } else {
            out[n - 1] = '\n';
            out[n] = 0;
        }
    }
#undef FIELD
    return n > 0 && size_t(n) < size ? unsigned(n) : 0;
}
