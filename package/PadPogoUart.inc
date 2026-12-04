// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 Tinno one-wire cover, QUP1 SE7. The worker is the sole UART/HID owner.
#include <sys/errno.h>
extern "C" IOService *opd2404_pogo_attach(IOService *, void *, void *, const uint8_t *, unsigned);
extern "C" void opd2404_pogo_close(IOService *);
extern "C" IOReturn opd2404_pogo_send(IOService *, const uint8_t *, unsigned);
extern "C" void opd2404_pogo_sync_status(IOService *, const uint8_t *, unsigned);
extern "C" bool opd2404_pogo_keys(IOService *, const uint8_t *);
extern "C" bool opd2404_pogo_consumer(IOService *, uint16_t);
extern "C" void opd2404_pogo_set_serial(IOService *, const char *);
extern "C" void opd2404_pogo_battery(IOService *, uint8_t, uint8_t, uint8_t, int);
extern "C" void opd2404_cover_wireless_set_provider(IOService *);
extern "C" void opd2404_cover_wired_state(bool);

extern "C" unsigned opd2404_hid_clients(IOService *);
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool);

// Stock interrupts-extended on QUP1 SE7: GIC SPI 579, level high.
static constexpr unsigned pogoIntid = 32 + 579;
static constexpr uint32_t pogoRxEvents = (1u << 26) | (1u << 27); // watermark and last word
static unsigned pogoIrqs;

struct PadPogoStats {
    unsigned stage, firmware, interface, clock, status, wake, power, bytes, frames;
    unsigned syncs, bad, attaches, reports, rejected, awakeAcks, presses, releases, clients;
    unsigned padFrames, padContacts, padBad, padMoves, padScrolls, padClicks, padTaps, padRejected;
    unsigned padGestures, mediaKeys, padTouchReports, padLifts;
    unsigned battValid, battLevel, battCharge, battRawState, battCurrentMa, battPackets, battQueries, battLastSub;
    unsigned irqReady, waits, timeouts, polls;
    unsigned activeWatchdogMs, activeWatchdogData, activeWatchdogEmpty, activeWatchdogDataIrq;
};
static PadPogoStats pogoStats;
#define POGO_SET(field, value) __atomic_store_n(&pogoStats.field, unsigned(value), __ATOMIC_RELAXED)
#define POGO_COUNT(field) __atomic_add_fetch(&pogoStats.field, 1u, __ATOMIC_RELAXED)

static uint16_t pogoCrc(const uint8_t *data, unsigned length)
{
    uint16_t crc = 0xc596;
    while (length--) {
        crc ^= uint16_t(*data++) << 8;
        for (unsigned i = 0; i < 8; ++i)
            crc = (crc & 0x8000) ? uint16_t((crc << 1) ^ 0x8005) : uint16_t(crc << 1);
    }
    return crc;
}

struct PadPogoRx {
    uint8_t frame[5 + 255 + 5]{}; // start, addresses, command, size, payload, CRC, FE AA AA
    unsigned preamble = 0, used = 0;
    bool feed(uint8_t b) {
        if (!used) {
            if (b == 0x55) { if (preamble < 8) ++preamble; return false; }
            bool start = preamble >= 4 && (b == 0xf1 || b == 0xf2);
            preamble = 0;
            if (!start) return false;
        }
        frame[used++] = b;
        if ((used == 2 && b != 0xa1) || (used == 3 && b != 0xa2)) { used = 0; return false; }
        if (used < 5 || used != 10u + frame[4]) return false;
        unsigned end = 5u + frame[4];
        used = 0;
        bool valid = frame[end + 2] == 0xfe && frame[end + 3] == 0xaa && b == 0xaa &&
                     pogoCrc(frame, end) == ((uint16_t(frame[end]) << 8) | frame[end + 1]);
        if (!valid) POGO_COUNT(bad);
        return valid;
    }
};

// Tinno power-up and heartbeat packets put the cover's wireless identity at
// different offsets. Publish one complete value so a quick swap cannot mix the
// name of one cover with the address of another. Bytes are in HCI wire order.
static constexpr char pogoLastIdentity[] = "CaihongLastContactCoverIdentity";
static void pogoWirelessIdentity(IOService *keyboard, IORegistryEntry *radioNode,
                                 const uint8_t *data, unsigned size)
{
    if (size < 2 || data[1] != 2 || (data[0] != 1 && data[0] != 5)) return;
    const unsigned brandAt = data[0] == 1 ? 2 : 3;
    if (size < brandAt + 7) return;
    static const char *const names[] = {
        "OPPO Pad 3 Pro Keyboard", "OnePlus Pad Pro Keyboard", "OnePlus Pad Smart Keyboard"
    };
    const unsigned brand = data[brandAt];
    const uint8_t *addr = data + brandAt + 1;
    static const uint8_t zero[6]{}, ones[6] = {255,255,255,255,255,255};
    static const char property[] = "CaihongCoverBluetoothIdentity";
    auto *prior = OSDynamicCast(OSDictionary, keyboard->getProperty(property));
    if (!memcmp(addr, zero, 6) || !memcmp(addr, ones, 6)) {
        if (prior) keyboard->removeProperty(property);
        if (radioNode) radioNode->removeProperty(pogoLastIdentity);
        return;
    }
    if (prior) {
        auto *bytes = OSDynamicCast(OSData, prior->getObject("AddressLE"));
        auto *number = OSDynamicCast(OSNumber, prior->getObject("Brand"));
        if (bytes && number && bytes->getLength() == 6 && number->unsigned8BitValue() == brand &&
            !memcmp(bytes->getBytesNoCopy(), addr, 6)) {
            if (radioNode && radioNode->getProperty(pogoLastIdentity) != prior)
                radioNode->setProperty(pogoLastIdentity, prior);
            return;
        }
        keyboard->removeProperty(property);
        if (radioNode) radioNode->removeProperty(pogoLastIdentity);
    }
    auto *identity = OSDictionary::withCapacity(3);
    auto *bytes = OSData::withBytes(addr, 6);
    auto *number = OSNumber::withNumber(brand, 8);
    auto *name = brand && brand <= sizeof(names)/sizeof(names[0]) ? OSString::withCString(names[brand-1]) : nullptr;
    if (identity && bytes && number && identity->setObject("AddressLE", bytes) &&
        identity->setObject("Brand", number) && (!name || identity->setObject("Name", name))) {
        if (keyboard->setProperty(property, identity) && radioNode)
            radioNode->setProperty(pogoLastIdentity, identity);
        char macStr[20];
        snprintf(macStr, sizeof(macStr), "%02x:%02x:%02x:%02x:%02x:%02x",
                 addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
        opd2404_pogo_set_serial(keyboard, macStr);
    }
    OSSafeReleaseNULL(name);
    OSSafeReleaseNULL(number);
    OSSafeReleaseNULL(bytes);
    OSSafeReleaseNULL(identity);
}

static void pogoBits(void *baseAddr, unsigned offset, uint32_t mask, uint32_t value)
{
    writeRegister(baseAddr, offset, (readRegister(baseAddr, offset) & ~mask) | (value & mask));
}

// Match the SM8650 GCC's actual DFS table before selecting an engine level.
// Without DFS use the stock S7 RCG entry for 14.7456 MHz from GPLL0_OUT_EVEN.
static unsigned pogoBaudClock(void *clock, void *se)
{
    constexpr unsigned rcg = 0x770;
    uint32_t dfs = readRegister(clock, rcg + 0x14);
    if (dfs == UINT32_MAX) return 0;
    if (dfs & 1) {
        for (unsigned level = 0; level < 8; ++level) {
            const uint32_t cfg = readRegister(clock, rcg + 0x1c + 4 * level);
            if (((cfg >> 8) & 7) != 6 || ((cfg >> 12) & 3) != 2) continue;
            const uint32_t m = readRegister(clock, rcg + 0x5c + 4 * level) & 0xffff;
            const uint32_t n = m + (~readRegister(clock, rcg + 0x9c + 4 * level) & 0xffff);
            const unsigned prediv = (cfg & 31) ? (cfg & 31) + 1 : 2;
            uint64_t target = uint64_t(14745600) * n * prediv;
            uint64_t numerator = uint64_t(600000000) * m;
            if (!target || !numerator || numerator % target) continue;
            unsigned div = unsigned(numerator / target);
            if (div > 0xfff) continue;
            writeRegister(se, SE_GENI_CLK_SEL, level);
            return div;
        }
        return 0;
    }
    if (readRegister(clock, rcg) & 1) return 0;
    pogoBits(clock, rcg + 8, 0xffff, 768);
    pogoBits(clock, rcg + 12, 0xffff, ~(15625u - 768u));
    pogoBits(clock, rcg + 16, 0xffff, ~15625u);
    pogoBits(clock, rcg + 4, 0x371f, 0x2601);
    pogoBits(clock, rcg, 1, 1);
    for (unsigned i = 0; i < 100; ++i) {
        if (!(readRegister(clock, rcg) & 1)) return 1;
        IODelay(1);
    }
    return 0;
}

static bool pogoInitUart(void *clock, void *se)
{
    const uint32_t fw = readRegister(se, GENI_FW_REVISION_RO);
    const uint32_t interface = readRegister(se, GENI_IF_DISABLE_RO);
    const uint32_t status = readRegister(se, SE_GENI_STATUS);
    POGO_SET(firmware, fw); POGO_SET(interface, interface); POGO_SET(status, status);
    if (((fw >> 8) & 255) != 2 || (interface & GENI_FIFO_IF_DISABLE) || (status & 0x1001)) return false;
    const unsigned depth = (readRegister(se, 0xe28) >> 16) & 0xff;
    if (depth < 8) return false;
    const unsigned divider = pogoBaudClock(clock, se);
    POGO_SET(clock, divider);
    if (!divider) return false;
    writeRegister(se, GENI_SER_M_CLK_CFG, (divider << 4) | 1);
    writeRegister(se, 0x4c, (divider << 4) | 1);
    pogoBits(se, SE_GENI_CGC_CTRL, 0x7f, 0x7f);
    pogoBits(se, SE_DMA_GENERAL_CFG, 0xf, 0xf);
    writeRegister(se, GENI_OUTPUT_CTRL, 0x7f);
    writeRegister(se, GENI_FORCE_DEFAULT_REG, 1);
    writeRegister(se, SE_GSI_EVENT_EN, 0);
    writeRegister(se, SE_IRQ_EN, 0); // keep the line quiet until its owner is registered
    pogoBits(se, SE_GENI_DMA_MODE_EN, 1, 0);
    writeRegister(se, 0x240, 0x431c); // stock four-pad UART routing, TX2/RX3
    writeRegister(se, 0x22c, 0);
    writeRegister(se, 0x25c, 2); // ignore CTS
    writeRegister(se, 0x268, 8);
    writeRegister(se, 0x26c, 0);
    writeRegister(se, 0x280, 0);
    writeRegister(se, 0x28c, 8);
    writeRegister(se, 0x294, 160);
    writeRegister(se, 0x2a4, 0);
    writeRegister(se, 0x2a8, 0);
    // Four 8-bit words, LSB first, low byte in FIFO bits 7:0.
    const unsigned packing[] = {SE_GENI_TX_PACKING_CFG0, SE_GENI_RX_PACKING_CFG0};
    for (unsigned off : packing) {
        writeRegister(se, off, 0xe | (0x10eu << 10));
        writeRegister(se, off + 4, 0x20e | (0x30fu << 10));
    }
    writeRegister(se, SE_GENI_BYTE_GRAN, 0);
    writeRegister(se, SE_GENI_RX_WATERMARK_REG, 1);
    writeRegister(se, SE_GENI_RX_RFR_WATERMARK_REG, depth - 2);
    writeRegister(se, SE_GENI_M_IRQ_CLEAR, UINT32_MAX);
    writeRegister(se, SE_GENI_S_IRQ_CLEAR, UINT32_MAX);
    writeRegister(se, 0x630, (1u << 27) | 0xe0); // start continuous RX, drop framing/break errors
    IODelay(40);
    const uint32_t active = readRegister(se, SE_GENI_STATUS);
    POGO_SET(status, active);
    return active & (1u << 12);
}

// Send one framed Tinno host->cover packet (0x55*8, 0xf1, 0xa2, 0xa1, payload, CRC16, 0xfe, 0xaa*4).
extern "C" IOReturn opd2404_pogo_uart_write(void *se, void *txEnable, const uint8_t *payload, unsigned len)
{
    if (!payload || !len || len > 24) return kIOReturnBadArgument;
    if (readRegister(se, SE_GENI_STATUS) & 1) return kIOReturnBusy;
    uint8_t packet[8 + 3 + 24 + 2 + 5]{};
    memset(packet, 0x55, 8);
    packet[8] = 0xf1;
    packet[9] = 0xa2;
    packet[10] = 0xa1;
    memcpy(packet + 11, payload, len);
    const unsigned crcOffset = 11 + len;
    const uint16_t crc = pogoCrc(packet + 8, 3 + len);
    packet[crcOffset] = uint8_t(crc >> 8);
    packet[crcOffset + 1] = uint8_t(crc);
    packet[crcOffset + 2] = 0xfe;
    memset(packet + crcOffset + 3, 0xaa, 4);
    const unsigned total = crcOffset + 7;

    writeRegister(txEnable, 4, 2);
    IODelay(450);
    writeRegister(se, SE_GENI_M_IRQ_CLEAR, 1); // command done; RX interrupt belongs to worker
    writeRegister(se, 0x270, total);
    writeRegister(se, SE_GENI_M_CMD0, 1u << 27);
    for (unsigned i = 0; i < total; i += 4) {
        uint32_t word = 0;
        for (unsigned j = 0; j < 4 && i + j < total; ++j)
            word |= uint32_t(packet[i + j]) << (8 * j);
        writeRegister(se, SE_GENI_TX_FIFOn, word);
    }
    for (unsigned i = 0; i < 100 && !(readRegister(se, SE_GENI_M_IRQ_STATUS) & 1); ++i) IODelay(10);
    const bool finished = (readRegister(se, SE_GENI_M_IRQ_STATUS) & 1) != 0;
    IODelay(300);
    writeRegister(txEnable, 4, 0);
    return finished ? kIOReturnSuccess : kIOReturnTimeout;
}

static void pogoWakeCover(IOService *keyboard)
{
    static const uint8_t cmd[] = {0x3a, 3, 2, 1, 0};
    opd2404_pogo_send(keyboard, cmd, sizeof(cmd));
}

static void pogoQueryBattery(IOService *keyboard, uint8_t subCmd)
{
    const uint8_t cmd[] = {0x3a, 3, subCmd, 1, 1};
    if (opd2404_pogo_send(keyboard, cmd, sizeof(cmd)) == kIOReturnSuccess) POGO_COUNT(battQueries);
}

static uint64_t pogoTicks()
{
    uint64_t value;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(value));
    return value;
}

#include "PadPogoTrackpad.inc"

static IOLock *pogoPadLock;
static IOService *pogoActiveKeyboard;
static PadPogoTrackpad *pogoActivePad;
static uint64_t pogoLastInjectTicks;
static int32_t pogoPowerEnable = 1;

extern "C" int opd2404_pogo_get_power(int32_t *out)
{
    if (!out) return EINVAL;
    *out = __atomic_load_n(&pogoPowerEnable, __ATOMIC_ACQUIRE);
    return 0;
}

extern "C" int opd2404_pogo_set_power(int32_t enable)
{
    const int32_t val = enable ? 1 : 0;
    __atomic_store_n(&pogoPowerEnable, val, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&pogoIrqs);
    return 0;
}

static PadPogoTrackpad pogoWirelessPad;

extern "C" void opd2404_pogo_wireless_pad_update(IOService *kb, const uint8_t *buf, size_t len)
{
    if (!kb || !buf || !len) return;
    if (len == 1 && buf[0] == 0xff) {
        (void)pogoWirelessPad.releaseContacts(kb, 0);
        pogoWirelessPad = {};
    } else if (len >= 2 && len <= 30) {
        pogoWirelessPad.update(kb, buf, static_cast<unsigned>(len));
    }
}

extern "C" int opd2404_pogo_pad_inject(const uint8_t *buf, size_t len)
{
    IOLock *lock = __atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE);
    if (!lock) return ENXIO;
    IOLockLock(lock);
    IOService *kb = pogoActiveKeyboard;
    PadPogoTrackpad *pad = pogoActivePad;
    int rc = ENXIO;
    if (kb && pad) {
        __atomic_store_n(&pogoLastInjectTicks, pogoTicks(), __ATOMIC_RELEASE);
        if (len == 1 && buf[0] == 0xff) {
            rc = pad->releaseContacts(kb, 0) ? 0 : EIO;
        } else if (len >= 2 && len <= 30) {
            pad->update(kb, buf, static_cast<unsigned>(len));
            rc = 0;
        } else {
            rc = EINVAL;
        }
    }
    IOLockUnlock(lock);
    return rc;
}

static void pogoReceiverIrq(void *)
{
    armcpu_spi_mask(pogoIntid, true);
    __atomic_add_fetch(&pogoIrqs, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&pogoIrqs);
}

static bool pogoWaitForData(unsigned generation, unsigned ms)
{
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    if (assert_wait_deadline((event_t)&pogoIrqs, THREAD_UNINT, deadline) != THREAD_WAITING)
        return false;
    if (generation != __atomic_load_n(&pogoIrqs, __ATOMIC_ACQUIRE)) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return false;
    }
    POGO_COUNT(waits);
    return thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT;
}

static void pogoServe(IOService *provider, void *se, void *dir, void *wake, void *rail)
{
    IOService *keyboard = nullptr;
    // This boot-local hint survives removal of the wired HID service. Pairing
    // and peer authentication remain the Bluetooth stack's responsibility.
    OSSharedPtr<IORegistryEntry> radioNode(IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane), OSNoRetain);
    PadPogoRx rx{};
    PadPogoTrackpad pad{};
    if (!__atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE)) {
        if (IOLock *l = IOLockAlloc()) __atomic_store_n(&pogoPadLock, l, __ATOMIC_RELEASE);
    }
    IOLock *const padLock = __atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE);
    constexpr unsigned stockWatchdogMs = 100;
    constexpr unsigned shortWatchdogMs = 16;
    unsigned activeWatchdogMs = 0;
    PE_get_default("opd2404-pogo-active-watchdog-ms", &activeWatchdogMs, sizeof(activeWatchdogMs));
    if (activeWatchdogMs != shortWatchdogMs && activeWatchdogMs != stockWatchdogMs)
        activeWatchdogMs = 0;
    POGO_SET(activeWatchdogMs, activeWatchdogMs);
    bool powered = (readRegister(rail, 4) & 2) != 0;
    bool held = false;
    unsigned low = 0, attempts = 0, battQueryStep = 0;
    uint16_t activeConsumer = 0;
    uint8_t lastBattLevel = 0, lastBattCharge = 0, lastBattRaw = 0;
    int lastBattMa = -1;
    bool haveBattLevel = false;
    uint64_t lastFrame = pogoTicks(), lastTx = 0, lastBattTx = 0, lastClients = 0, timerHz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(timerHz));
    const auto detachCover = [&] {
        if (!keyboard) return;
        if (padLock) {
            IOLockLock(padLock);
            pogoActiveKeyboard = nullptr;
            pogoActivePad = nullptr;
            IOLockUnlock(padLock);
        }
        opd2404_pogo_close(keyboard);
        const uint8_t released[8]{};
        (void)opd2404_pogo_keys(keyboard, released);
        if (activeConsumer) (void)opd2404_pogo_consumer(keyboard, 0);
        activeConsumer = 0;
        (void)pad.releaseContacts(keyboard, 0);
        pad = {};
        keyboard->terminate();
        OSSafeReleaseNULL(keyboard);
        opd2404_cover_wired_state(false);
        held = false;
        haveBattLevel = false;
        lastBattMa = -1;
        lastBattTx = 0;
        battQueryStep = 0;
        POGO_SET(clients, 0);
        POGO_SET(battValid, 0);
    };
    unsigned serviced = __atomic_load_n(&pogoIrqs, __ATOMIC_ACQUIRE);
    bool irqWorking = false, timedOut = false, activeTimeout = false;
    const bool irqRegistered = armcpu_spi_attach(pogoIntid, false, pogoReceiverIrq, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    if (irqRegistered) {
        // Most 31-byte heartbeats fit below this threshold. LAST wakes the
        // worker after a short packet. Long bursts wake at half FIFO depth.
        const unsigned depth = (readRegister(se, 0xe28) >> 16) & 0xff;
        writeRegister(se, SE_GENI_RX_WATERMARK_REG, depth / 2);
        writeRegister(se, SE_GENI_M_IRQ_EN, 1u << 31); // secondary status only
        writeRegister(se, SE_GENI_S_IRQ_EN, pogoRxEvents);
        writeRegister(se, SE_IRQ_EN, GENI_IRQ_S | GENI_IRQ_M);
    }
    while (true) {
        const bool sampleActiveTimeout = activeTimeout;
        activeTimeout = false;
        const uint64_t now = pogoTicks();
        const unsigned detect = readRegister(wake, 4) & 1;
        const bool allowPower = __atomic_load_n(&pogoPowerEnable, __ATOMIC_ACQUIRE) != 0;
        POGO_SET(wake, detect); POGO_SET(power, powered);
        if (!allowPower) {
            if (powered || keyboard) {
                detachCover();
                writeRegister(rail, 4, 0);
                powered = false;
                low = attempts = 0;
                rx = {};
            }
            IOSleep(50);
            continue;
        }
        if (!powered) {
            low = detect ? 0 : low + 1;
            if (low >= 3) {
                writeRegister(rail, 4, 2);
                powered = true;
                lastFrame = now;
            }
            IOSleep(10);
            continue;
        }
        const unsigned generation = __atomic_load_n(&pogoIrqs, __ATOMIC_ACQUIRE);
        const bool signaled = generation != serviced;
        if (signaled) {
            writeRegister(se, SE_GENI_S_IRQ_CLEAR, pogoRxEvents);
            writeRegister(se, SE_GENI_M_IRQ_CLEAR, 1u << 31);
        }
        const uint32_t fifo = readRegister(se, SE_GENI_RX_FIFO_STATUS);
        const unsigned words = fifo & 0x1ffffff;
        if (words > 256) { POGO_SET(stage, 9); break; }
        if (sampleActiveTimeout) {
            if (words) {
                POGO_COUNT(activeWatchdogData);
                // An IRQ may arrive just after the timed wait returns.
                if (serviced != __atomic_load_n(&pogoIrqs, __ATOMIC_ACQUIRE))
                    POGO_COUNT(activeWatchdogDataIrq);
            } else {
                POGO_COUNT(activeWatchdogEmpty);
            }
        }
        if (words && (signaled || timedOut)) {
            // If a watchdog ever finds unread data without its interrupt,
            // resume fast polling until the route delivers data again.
            irqWorking = signaled;
            POGO_SET(irqReady, irqWorking);
        }
        for (unsigned i = 0; i < words; ++i) {
            uint32_t word = readRegister(se, SE_GENI_RX_FIFOn);
            unsigned bytes = 4;
            unsigned tail = (fifo >> 28) & 7;
            if (i+1 == words && (fifo >> 31) && tail && tail < 4) bytes = tail;
            for (unsigned j = 0; j < bytes; ++j, word >>= 8) {
                POGO_COUNT(bytes);
                if (!rx.feed(uint8_t(word))) continue;
                lastFrame = now;
                POGO_COUNT(frames);
                if (rx.frame[3] == 0x2f && rx.frame[4] >= 4) {
                    POGO_COUNT(syncs);
                    if (!keyboard) {
                        if (radioNode) radioNode->removeProperty(pogoLastIdentity);
                        opd2404_cover_wired_state(true);
                        keyboard = opd2404_pogo_attach(provider, se, dir, rx.frame + 5, rx.frame[4]);
                        if (keyboard) {
                            POGO_COUNT(attaches);
                            if (padLock) {
                                IOLockLock(padLock);
                                pogoActiveKeyboard = keyboard;
                                pogoActivePad = &pad;
                                IOLockUnlock(padLock);
                            }
                        } else opd2404_cover_wired_state(false);
                    } else {
                        opd2404_pogo_sync_status(keyboard, rx.frame + 5, rx.frame[4]);
                        // Tinno 05/02 ends outstanding finger slots. Mechanical
                        // buttons have their own bits in command 3.
                        if (padLock) IOLockLock(padLock);
                        const uint64_t injectTicks = __atomic_load_n(&pogoLastInjectTicks, __ATOMIC_ACQUIRE);
                        const bool injectActive = injectTicks && (injectTicks >= now || now - injectTicks < timerHz / 2);
                        if (!injectActive && pad.hasContacts() && rx.frame[5] == 5 && rx.frame[6] == 2)
                            (void)pad.releaseContacts(keyboard, pad.buttons);
                        if (!injectActive && (pad.hasContacts() || pad.buttons) && rx.frame[5] == 1 && rx.frame[6] == 2)
                            (void)pad.releaseContacts(keyboard, 0);
                        if (padLock) IOLockUnlock(padLock);
                    }
                    if (keyboard) pogoWirelessIdentity(keyboard, radioNode.get(), rx.frame + 5, rx.frame[4]);
                    if (keyboard && attempts < 3 && now-lastTx >= timerHz/2) {
                        pogoWakeCover(keyboard);
                        lastTx = now;
                        ++attempts;
                    }
                } else if (rx.frame[3] == 0x3b && rx.frame[4] >= 2) {
                    const uint8_t sub = rx.frame[5];
                    if (rx.frame[4] == 4 && !memcmp(rx.frame + 5, "\x02\x02\x00\x01", 4)) {
                        POGO_COUNT(awakeAcks);
                        attempts = 3;
                    } else if (sub == 0x0e && rx.frame[4] >= 4) {
                        // ONE_WIRE_BUS_PACKET_USER_GENERAL_BATTERY_STATUS_CMD
                        lastBattLevel = rx.frame[7];
                        lastBattRaw = rx.frame[8];
                        lastBattCharge = (lastBattRaw >> 4) & 0x03;
                        haveBattLevel = true;
                        POGO_SET(battValid, 1);
                        POGO_SET(battLevel, lastBattLevel);
                        POGO_SET(battCharge, lastBattCharge);
                        POGO_SET(battRawState, lastBattRaw);
                        POGO_SET(battLastSub, sub);
                        POGO_COUNT(battPackets);
                        if (keyboard)
                            opd2404_pogo_battery(keyboard, lastBattLevel, lastBattCharge, lastBattRaw, lastBattMa);
                    } else if (sub == 0x08 && rx.frame[4] >= 3) {
                        // ONE_WIRE_BUS_PACKET_USER_GENERAL_BATTERY_LEVEL_CMD
                        POGO_SET(battLastSub, sub);
                        POGO_COUNT(battPackets);
                        if (rx.frame[4] >= 4 && rx.frame[7] <= 100) {
                            lastBattLevel = rx.frame[7];
                            haveBattLevel = true;
                            POGO_SET(battValid, 1);
                            POGO_SET(battLevel, lastBattLevel);
                            if (keyboard)
                                opd2404_pogo_battery(keyboard, lastBattLevel, lastBattCharge, lastBattRaw, lastBattMa);
                        }
                    } else if (sub == 0x09 && rx.frame[4] >= 6) {
                        // ONE_WIRE_BUS_PACKET_USER_GENERAL_CHARGER_LEVEL_CMD
                        lastBattMa = int(rx.frame[9]) | (int(rx.frame[10]) << 8);
                        POGO_SET(battCurrentMa, unsigned(lastBattMa));
                        POGO_SET(battLastSub, sub);
                        POGO_COUNT(battPackets);
                        if (keyboard && haveBattLevel)
                            opd2404_pogo_battery(keyboard, lastBattLevel, lastBattCharge, lastBattRaw, lastBattMa);
                    }
                } else if (keyboard && rx.frame[3] == 2 && rx.frame[4] >= 2) {
                    // ONE_WIRE_BUS_PACKET_MEDIA_KEY_CMD: 16-bit LE USB HID Consumer usage.
                    const uint16_t rawUsage = uint16_t(rx.frame[5]) | (uint16_t(rx.frame[6]) << 8);
                    uint16_t hidUsage = 0;
                    switch (rawUsage) {
                        case 0x006f: case 0x0070: case 0x00b5: case 0x00b6:
                        case 0x00cd: case 0x00e2: case 0x00e9: case 0x00ea:
                            hidUsage = rawUsage;
                            break;
                        default:
                            break;
                    }
                    if (hidUsage != activeConsumer) {
                        if (opd2404_pogo_consumer(keyboard, hidUsage)) {
                            activeConsumer = hidUsage;
                            if (hidUsage) POGO_COUNT(mediaKeys);
                        }
                    }
                } else if (keyboard && rx.frame[3] == 3) {
                    if (padLock) IOLockLock(padLock);
                    pad.update(keyboard, rx.frame + 5, rx.frame[4]);
                    if (padLock) IOLockUnlock(padLock);
                } else if (keyboard && rx.frame[3] == 1 && rx.frame[4] == 8) {
                    const uint8_t *keys = rx.frame + 5;
                    if (opd2404_pogo_keys(keyboard, keys)) {
                        POGO_COUNT(reports);
                        bool down = keys[0] != 0;
                        for (unsigned slot = 2; slot < 8; ++slot) down |= keys[slot] > 3;
                        if (down && !held) POGO_COUNT(presses);
                        if (!down && held) POGO_COUNT(releases);
                        held = down;
                    } else POGO_COUNT(rejected);
                }
            }
        }
        if (signaled) {
            serviced = generation;
            armcpu_spi_mask(pogoIntid, false);
        }
        if (keyboard) {
            // Poll cover battery level (0x08) and charge current (0x09) periodically
            // once awake handshake finishes and no active touch burst is in progress.
            const uint64_t pollInterval = lastBattTx ? 30 * timerHz : 3 * timerHz;
            if (attempts >= 3 && !held && now - lastTx >= timerHz && now - lastBattTx >= pollInterval) {
                if (padLock) IOLockLock(padLock);
                const bool touching = pad.hasContacts();
                if (padLock) IOLockUnlock(padLock);
                if (!touching) {
                    pogoQueryBattery(keyboard, (battQueryStep & 1) ? 0x09 : 0x08);
                    ++battQueryStep;
                    lastBattTx = now;
                }
            }
        }
        if (keyboard && now-lastClients >= timerHz) {
            POGO_SET(clients, opd2404_hid_clients(keyboard));
            lastClients = now;
        }
        if (now-lastFrame >= 3*timerHz) {
            detachCover();
            writeRegister(rail, 4, 0);
            powered = false;
            low = attempts = 0;
            rx = {};
            IOSleep(100);
        } else if (irqRegistered) {
            bool active = false;
            if (activeWatchdogMs && irqWorking && keyboard) {
                if (padLock) IOLockLock(padLock);
                active = pad.hasContacts();
                if (padLock) IOLockUnlock(padLock);
            }
            const unsigned ms = !irqWorking ? 2 : (active ? activeWatchdogMs : stockWatchdogMs);
            if (!irqWorking) POGO_COUNT(polls);
            timedOut = pogoWaitForData(serviced, ms);
            activeTimeout = active && timedOut;
            if (timedOut) POGO_COUNT(timeouts);
        } else {
            POGO_COUNT(polls);
            IOSleep(2);
        }
    }
    if (irqRegistered) {
        writeRegister(se, SE_IRQ_EN, 0);
        writeRegister(se, SE_GENI_S_IRQ_EN, 0);
        writeRegister(se, SE_GENI_M_IRQ_EN, 0);
        armcpu_spi_mask(pogoIntid, true);
    }
    detachCover();
}

static void pogoRun(IOService *provider)
{
    auto votes = mapRegion(0x152000, 0x1000, true);
    auto clock = mapRegion(0x118000, 0x1000, true);
    auto wrapper = mapRegion(0x123000, 0x1000);
    auto engine = mapRegion(0xa9c000, 0x4000, true);
    auto io = mapRegion(0xf13e000, 0x2000, true); // GPIO 62 and 63
    auto dir = mapRegion(0xf10e000, 0x1000, true);
    auto wake = mapRegion(0xf189000, 0x1000, true);
    auto rail = mapRegion(0xf164000, 0x1000, true);
    if (!votes || !clock || !wrapper || !engine || !io || !dir || !wake || !rail) return;
    void *v = base(votes), *se = base(engine);
    // Touch has finished its S4 handoff inspection before this worker starts.
    constexpr unsigned core = 0xfu << 18, s7 = 1u << 16;
    const uint32_t v0 = readRegister(v, 8);
    if (v0 == UINT32_MAX || readRegister(v, 16) == UINT32_MAX) return;
    pogoBits(v, 8, core, core);
    auto *serialVotes = static_cast<volatile uint32_t *>(v) + 16 / 4;
    const uint32_t v1 = padUpdateQupSerialVotes(serialVotes, s7, s7);
    if (v1 == UINT32_MAX) {
        pogoBits(v, 8, core & ~v0, 0);
        return;
    }
    bool ready = false;
    for (unsigned i = 0; i < 25 && !ready; ++i) {
        ready = !(readRegister(base(clock), 0x764) & (1u << 31));
        const unsigned branches[] = {0x154,0x144,0x13c,0x140};
        for (unsigned offset : branches) {
            uint32_t branch = readRegister(base(wrapper), offset);
            ready &= branch != UINT32_MAX && (!(branch >> 31) || (offset <= 0x140 && (branch & 2)));
        }
        if (!ready) IOSleep(1);
    }
    POGO_SET(stage, ready ? 3 : 2);
    if (ready && pogoInitUart(base(clock), se)) {
        void *pins = base(io), *txEnable = base(dir), *detect = base(wake), *power = base(rail);
        // GPIO14 is the transceiver direction, GPIO100 the cover supply.
        // The stock mux for both UART pins is function 1. The detect input is active low.
        writeRegister(txEnable, 4, 0);
        pogoBits(txEnable, 0, 0x3ff, 1u << 9);
        pogoBits(detect, 0, 0x3ff, 3); // input with pull-up
        pogoBits(pins, 0, 0x3ff, (3u << 6) | 4);
        pogoBits(pins, 0x1000, 0x3ff, 4);
        pogoBits(power, 0, 0x3ff, 1u << 9);
        POGO_SET(stage, 4);
        pogoServe(provider, se, txEnable, detect, power);
        writeRegister(power, 4, 0);
        writeRegister(se, 0x634, 2); // abort our secondary command on abnormal exit
        IODelay(100);
    }
    if (!(v1 & s7)) padUpdateQupSerialVotes(serialVotes, s7, 0);
    pogoBits(v, 8, core & ~v0, 0);
}

static void pogoWorker(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "caihong-pogo");
    auto *provider = static_cast<IOService *>(arg);
    pogoRun(provider);
    provider->release();
    thread_terminate(current_thread());
}

extern "C" void opd2404_pogo_start(IOService *provider)
{
    opd2404_cover_wireless_set_provider(provider);
    provider->retain();
    POGO_SET(stage, 1);
    thread_t worker = THREAD_NULL;
    if (kernel_thread_start(pogoWorker, provider, &worker) == KERN_SUCCESS) thread_deallocate(worker);
    else provider->release();
}
#undef POGO_SET
#undef POGO_COUNT
