// SPDX-License-Identifier: BSD-2-Clause-Patent
// The dedicated NT36532 SPI pins are left in GPIO mode by this firmware.
// Use mode 0 with a 1 us half-period until the board has a GENI GPI transport.
struct PadTouchWire {
    void *pins, *panel;
    uint32_t config[5], output[5], irqConfig;
    nvt_chip *loading;
    uint32_t irqSense;
    bool edgeCapture, fastEvents;
};
static uint32_t padTouchBusState, padTouchFw, padTouchFwInverse, padTouchPid, padTouchProtocol, padTouchTrim, padTouchReset;
static uint32_t padTouchPackets, padTouchContacts, padTouchBadPackets;
static uint32_t padTouchHeartbeat, padTouchWdt, padTouchEmptyBus, padTouchChecksum, padTouchIrqHigh, padTouchEdges, padTouchSense;
static uint32_t padTouchControllerState, padTouchModeAcks, padTouchRecovery, padTouchFaultState, padTouchFaultCode;
static uint32_t padTouchHistory, padTouchBadHeader;
static uint32_t padTouchProbeFw, padTouchRecoveryDeferred;
static uint32_t padTouchSuspendAcks, padTouchResumes, padTouchResumeErrors, padTouchGestureWakes;
static int padTouchCharger = -1;
static uint32_t padTouchDownloadStage, padTouchAttempt, padTouchWritten, padTouchId;
static int32_t padTouchDownloadResult;
extern "C" IOReturn armcpu_spi_share(uint32_t, void (*)(void *), void *);
static IOSimpleLock *padTouchIrqLock;
static void *padTouchIrqPanel;
static unsigned padTouchIrqs, padTouchWaits, padTouchTimeouts, padTouchPolls;
static unsigned padTouchStateChanges, padTouchIdleWaits;

// Share the worker's wait channel with GPIO162. State changes never advance
// the hardware IRQ generation or make an SPI report eligible by themselves.
static void padTouchNotifyStateChange()
{
    __atomic_add_fetch(&padTouchStateChanges, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&padTouchIrqs);
}

extern "C" void opd2404_touch_display_changed(void)
{
    padTouchNotifyStateChange();
}

extern "C" void opd2404_touch_power_connected(bool connected)
{
    const int online = connected ? 1 : 0;
    if (__atomic_exchange_n(&padTouchCharger, online, __ATOMIC_ACQ_REL) != online)
        padTouchNotifyStateChange();
}

// GPIO162 has its own falling-edge status. Only acknowledge this pin on the
// shared TLMM summary (stock SPI 208). Its target field starts at bit 8.
static void padTouchInterrupt(void *)
{
    auto state = IOSimpleLockLockDisableInterrupt(padTouchIrqLock);
    const bool ours = padTouchIrqPanel && (readRegister(padTouchIrqPanel, 4096 + 12) & 1)
        && (readRegister(padTouchIrqPanel, 4096 + 8) & 1);
    if (ours) {
        writeRegister(padTouchIrqPanel, 4096 + 12, 0);
        __atomic_add_fetch(&padTouchIrqs, 1u, __ATOMIC_RELEASE);
    }
    IOSimpleLockUnlockEnableInterrupt(padTouchIrqLock, state);
    if (ours) thread_wakeup((event_t)&padTouchIrqs);
}

static bool padTouchArmInterrupt(PadTouchWire &wire)
{
    if (!wire.edgeCapture) return false;
    padTouchIrqLock = IOSimpleLockAlloc();
    if (!padTouchIrqLock) return false;
    if (armcpu_spi_share(32 + 208, padTouchInterrupt, nullptr) != kIOReturnSuccess) {
        IOSimpleLockFree(padTouchIrqLock);
        padTouchIrqLock = nullptr;
        return false;
    }
    auto state = IOSimpleLockLockDisableInterrupt(padTouchIrqLock);
    const uint32_t raw = readRegister(wire.panel, 4096 + 8);
    const uint32_t route = (raw & ~(7u << 8)) | (3u << 8) | 1u;
    writeRegister(wire.panel, 4096 + 8, route);
    const bool enabled = (readRegister(wire.panel, 4096 + 8) & 0x71fu) == (route & 0x71fu);
    if (enabled) padTouchIrqPanel = wire.panel;
    else writeRegister(wire.panel, 4096 + 8, raw);
    IOSimpleLockUnlockEnableInterrupt(padTouchIrqLock, state);
    return enabled;
}

// Keep RAW_STATUS enabled so a fresh edge stays latched while the worker
// services a fault. Only mask the forwarding bit of GPIO162.
static void padTouchForward(PadTouchWire &wire, bool enabled)
{
    auto state = IOSimpleLockLockDisableInterrupt(padTouchIrqLock);
    uint32_t cfg = readRegister(wire.panel, 4096 + 8);
    writeRegister(wire.panel, 4096 + 8, enabled ? cfg | 1u : cfg & ~1u);
    IOSimpleLockUnlockEnableInterrupt(padTouchIrqLock, state);
}

static void padTouchWait(bool routed, unsigned generation, unsigned stateGeneration, bool idleWait)
{
    if (!routed) { __atomic_add_fetch(&padTouchPolls, 1u, __ATOMIC_RELAXED); IOSleep(5); return; }
    uint64_t deadline;
    clock_interval_to_deadline(idleWait ? 500 : 100, kMillisecondScale, &deadline);
    if (assert_wait_deadline((event_t)&padTouchIrqs, THREAD_UNINT, deadline) != THREAD_WAITING) return;
    if (__atomic_load_n(&padTouchIrqs, __ATOMIC_ACQUIRE) != generation ||
        __atomic_load_n(&padTouchStateChanges, __ATOMIC_ACQUIRE) != stateGeneration) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    __atomic_add_fetch(&padTouchWaits, 1u, __ATOMIC_RELAXED);
    if (idleWait) __atomic_add_fetch(&padTouchIdleWaits, 1u, __ATOMIC_RELAXED);
    if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT)
        __atomic_add_fetch(&padTouchTimeouts, 1u, __ATOMIC_RELAXED);
}

static void padTouchPin(PadTouchWire &w, unsigned pin, bool high)
{
    writeRegister(pin == 4 ? w.panel : w.pins, (pin == 4 ? 0 : pin * 4096) + 4, high ? 2 : 0);
}

static void padTouchResetController(PadTouchWire &wire)
{
    // The stock ts_reset_active pinctrl state drives the dedicated reset low;
    // nvt_power_control releases it before chip identification.
    padTouchPin(wire, 4, false);
    IOSleep(10);
    padTouchPin(wire, 4, true);
    IOSleep(30);
}

static void padTouchHalfPeriod(bool bulk)
{
    if (!bulk) { IODelay(1); return; }
    // SM8650 uses a 19.2 MHz architectural timer. Four ticks give at least
    // 208 ns per half cycle, within the panel's stock 12 MHz limit.
    uint64_t begin, now;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(begin));
    do {
        __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(now));
    } while (now - begin < 4);
}

static int padTouchXfer(void *cookie, const uint8_t *tx, uint8_t *rx, size_t bytes)
{
    if (!tx || !bytes || bytes > NVT_TRANSFER_LEN + 1) return NVT_ERR_PARAM;
    auto &wire = *static_cast<PadTouchWire *>(cookie);
    if (wire.loading) {
        __atomic_store_n(&padTouchDownloadStage, wire.loading->dl_stage, __ATOMIC_RELAXED);
        __atomic_store_n(&padTouchAttempt, wire.loading->dl_attempt, __ATOMIC_RELAXED);
        if (wire.loading->dl_stage == 4 && !rx && bytes > 3)
            __atomic_add_fetch(&padTouchWritten, uint32_t(bytes - 1), __ATOMIC_RELAXED);
    }
    uint64_t timerHz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(timerHz));
    const bool bulk = timerHz == 19200000 && ((wire.loading && !rx && bytes > 255) || wire.fastEvents);
    padTouchPin(wire, 3, false);
    IODelay(1);
    for (size_t n = 0; n < bytes; ++n) {
        uint8_t value = 0;
        for (unsigned bit = 0; bit < 8; ++bit) {
            padTouchPin(wire, 1, (tx[n] & (0x80u >> bit)) != 0);
            padTouchHalfPeriod(bulk);
            padTouchPin(wire, 2, true);
            padTouchHalfPeriod(bulk);
            if (rx) value = static_cast<uint8_t>((value << 1) | (readRegister(wire.pins, 4) & 1));
            padTouchPin(wire, 2, false);
        }
        if (rx) rx[n] = value;
    }
    IODelay(1);
    padTouchPin(wire, 3, true);
    IODelay(1);
    return 0;
}

static bool padTouchTakePins(PadTouchWire &w)
{
    for (unsigned i = 0; i < 5; ++i) {
        void *region = i == 4 ? w.panel : w.pins;
        const unsigned offset = i == 4 ? 0 : i * 4096;
        w.config[i] = readRegister(region, offset);
        w.output[i] = readRegister(region, offset + 4);
        // All five pins must already belong to GPIO. SCLK, MOSI and MISO
        // must be undriven when taking ownership of this board-only bus.
        if (w.config[i] == UINT32_MAX || w.output[i] == UINT32_MAX ||
            (w.config[i] & (15u << 2)) || (i < 3 && (w.config[i] & (1u << 9)))) return false;
    }
    w.irqConfig = readRegister(w.panel, 4096);
    // The stock IRQ pin uses GPIO input, no bias, 8 mA. Firmware left
    // the pad in pull-down, which can hold an undriven active-low IRQ low.
    if (w.irqConfig == UINT32_MAX || (w.irqConfig & ((15u << 2) | (1u << 9)))) return false;
    writeRegister(w.panel, 4096, (w.irqConfig & ~(3u | (7u << 6))) | (3u << 6));
    // The four stock SPI pads use 6 mA. Keep MISO undriven in GPIO mode.
    writeRegister(w.pins, 0, (w.config[0] & ~(3u | (7u << 6))) | (2u << 6));
    constexpr unsigned acquireOrder[]{3, 2, 1, 4};
    for (unsigned i : acquireOrder) {
        padTouchPin(w, i, i == 3);
        const uint32_t electrical = (w.config[i] & ~(3u | (7u << 6))) | ((i == 4 ? 3u : 2u) << 6);
        writeRegister(i == 4 ? w.panel : w.pins, i == 4 ? 0 : i * 4096, electrical | (1u << 9));
    }
    padTouchResetController(w);
    return true;
}

static void padTouchReleasePins(PadTouchWire &w)
{
    padTouchPin(w, 3, true);
    if (w.edgeCapture) {
        writeRegister(w.panel, 4096 + 8, w.irqSense);
        writeRegister(w.panel, 4096 + 12, 0);
    }
    writeRegister(w.panel, 4096, w.irqConfig);
    writeRegister(w.pins, 0, w.config[0]);
    constexpr unsigned releaseOrder[]{4, 1, 2, 3};
    for (unsigned i : releaseOrder) {
        // Disable an originally undriven pin before restoring its output latch.
        if (!(w.config[i] & (1u << 9)))
            writeRegister(i == 4 ? w.panel : w.pins, i == 4 ? 0 : i * 4096, w.config[i]);
        padTouchPin(w, i, (w.output[i] & 2) != 0);
        if (w.config[i] & (1u << 9))
            writeRegister(i == 4 ? w.panel : w.pins, i == 4 ? 0 : i * 4096, w.config[i]);
    }
}


extern "C" void opd2404_hid_start(bool);
extern "C" void opd2404_digitizer_frame(const uint8_t *);
extern "C" void opd2404_pen_frame(const uint8_t *);
extern "C" void opd2404_digitizer_reset(void);
extern "C" bool opd2404_digitizer_active(void);
extern "C" bool opd2404_digitizer_wake_gesture(void);
extern "C" unsigned opd2404_digitizer_report(char *, size_t);
extern "C" bool opd2404_gop_asleep();

static bool padTouchValidFirmware(const uint8_t *info, uint8_t version = 0x1e)
{
    // PID and protocol come from the stock driver's boot log for this board.
    return uint8_t(info[0] + info[1]) == 255 && info[0] == version &&
        info[12] == 0xf1 && info[34] == 0x91 && info[35] == 0x5f;
}

static bool padTouchLoadFirmware(nvt_chip &chip, uint8_t *info, bool probe = false)
{
    OSSharedPtr<IORegistryEntry> chosen(IORegistryEntry::fromPath("/chosen", gIODTPlane), OSNoRetain);
    const char *key = probe ? "opd2404-nt36532-probe-fw" : "opd2404-nt36532-fw";
    auto *data = chosen ? OSDynamicCast(OSData, chosen->getProperty(key)) : nullptr;
    if (!data || data->getLength() != 249856) { padTouchDownloadResult = NVT_ERR_FW; return false; }
    const auto *img = static_cast<const uint8_t *>(data->getBytesNoCopy());
    static constexpr uint8_t expected[] = {
        0x44,0xab,0x47,0x53,0xf5,0x47,0x0e,0xec,0x8e,0xe9,0xd9,0x03,0x2c,0x20,0xdd,0x5c,
        0xc7,0xc9,0x3a,0x92,0xcd,0x63,0xbb,0xc0,0xde,0xae,0x6b,0x12,0x2a,0x77,0x51,0x35
    };
    static constexpr uint8_t probeDigest[] = {
        0xfc,0x6f,0x51,0x24,0xd7,0xf5,0x71,0xf1,0x09,0x07,0x31,0xb7,0x7f,0xff,0x0d,0xca,
        0xf0,0xab,0xac,0xbc,0x22,0x49,0xb0,0xdf,0xa4,0x89,0x15,0x78,0x91,0x9b,0x17,0x88
    };
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256_CTX hash;
    SHA256_Init(&hash);
    SHA256_Update(&hash, img, data->getLength());
    SHA256_Final(digest, &hash);
    if (memcmp(digest, probe ? probeDigest : expected, sizeof(expected))) { padTouchDownloadResult = NVT_ERR_FW; return false; }
    // The stock driver identifies the chip once at probe. A watchdog recovery
    // uses the normal bootloader reset in the firmware downloader.
    int rc = chip.map ? 0 : nvt_identify(&chip);
    padTouchId = (uint32_t(chip.id[3]) << 16) | (uint32_t(chip.id[4]) << 8) | chip.id[5];
    padTouchDownloadResult = rc;
    if (rc || !chip.map || padTouchId != 0x326503) return false;
    static nvt_map boardMap;
    boardMap = *chip.map;
    boardMap.event_buf = 0x125800;  // stock NT36532 uses this base for both topologies
    chip.map = &boardMap;
    auto *tx = static_cast<uint8_t *>(IOMalloc(NVT_TRANSFER_LEN + 8));
    auto *rx = static_cast<uint8_t *>(IOMalloc(NVT_READ_MAX + 2));
    auto *fw = static_cast<nvt_fw *>(IOMalloc(sizeof(nvt_fw)));
    auto *originalTx = chip.scratch, *originalRx = chip.rxbuf;
    if (tx && rx && fw) {
        chip.scratch = tx;
        chip.rxbuf = rx;
        rc = nvt_fw_parse(fw, img, data->getLength());
        if (!rc && fw->count == 16) {
            for (unsigned i = 0; i < fw->count; ++i) {
                const auto &part = fw->part[i];
                if (part.size && uint64_t(part.bin_addr) + part.size >= fw->size) rc = NVT_ERR_FW;
            }
            // The stock no-flash package carries both hardware CRC words in its header.
            for (unsigned i = 0; i < 2; ++i) {
                const uint8_t *w = img + 0x18 + 4 * i;
                fw->part[i].crc = uint32_t(w[0]) | uint32_t(w[1]) << 8 |
                    uint32_t(w[2]) << 16 | uint32_t(w[3]) << 24;
            }
            if (!rc) {
                __atomic_store_n(&padTouchBusState, 4u, __ATOMIC_RELEASE);
                auto *wire = static_cast<PadTouchWire *>(chip.bus->ctx);
                wire->loading = &chip;
                rc = nvt_download_firmware(&chip, fw);
                wire->loading = nullptr;
                __atomic_store_n(&padTouchDownloadStage, chip.dl_stage, __ATOMIC_RELAXED);
            }
            if (!rc) rc = nvt_read(&chip, boardMap.event_buf + 0x78, info, 38);
        } else if (!rc) rc = NVT_ERR_FW;
        chip.scratch = originalTx;
        chip.rxbuf = originalRx;
    } else rc = kIOReturnNoMemory;
    if (fw) IOFree(fw, sizeof(nvt_fw));
    if (rx) IOFree(rx, NVT_READ_MAX + 2);
    if (tx) IOFree(tx, NVT_TRANSFER_LEN + 8);
    padTouchDownloadResult = rc;
    return !rc && padTouchValidFirmware(info, probe ? 0x01 : 0x1e);
}

static bool padTouchCommand(nvt_chip &chip, const uint8_t *bytes, unsigned length)
{
    uint8_t reply = 0xff;
    if (nvt_write(&chip, 0x125850, bytes, length)) return false;
    for (unsigned i = 0; i < 5 && reply; ++i) {
        IOSleep(20);
        if (nvt_read(&chip, 0x125850, &reply, 1)) return false;
    }
    return !reply;
}

static void padTouchNormalModes(nvt_chip &chip, int &appliedPower)
{
    struct Command { uint8_t bytes[3], length; };
    // Defaults actually sent to this landscape Huaxing panel on stock boot.
    const int online = __atomic_load_n(&padTouchCharger, __ATOMIC_ACQUIRE);
    const Command commands[] = {{{0x7c, 0x28, 0}, 2}, {{uint8_t(online ? 0x53 : 0x51), 0, 0}, uint8_t(online >= 0)},
        {{0x7e, 0, 0}, 1}, {{0x7f, 0x0d, 0xff}, 3}, {{0x7f, 0x0c, 0xff}, 3},
        {{0x7f, 0x11, 0}, 2}, {{0x7f, 0x07, 0}, 2}};
    uint32_t acks = 0;
    appliedPower = -1;
    __atomic_store_n(&padTouchModeAcks, acks, __ATOMIC_RELAXED);
    for (const auto &cmd : commands) {
        if (!cmd.length) continue;
        if (!padTouchCommand(chip, cmd.bytes, cmd.length)) break;
        if (cmd.bytes[0] == 0x53 || cmd.bytes[0] == 0x51) appliedPower = online;
        __atomic_store_n(&padTouchModeAcks, ++acks, __ATOMIC_RELAXED);
    }
    uint8_t status = 0;
    for (unsigned i = 0; i < 16; ++i) {
        if (nvt_read(&chip, 0x125860, &status, 1)) break;
        __atomic_store_n(&padTouchControllerState, uint32_t(status), __ATOMIC_RELAXED);
        if (status >= 0xa3 && status <= 0xaf) break;
        IOSleep(20);
    }
}

static void padRunTouchWire(const TouchTransport &s)
{
    if (s.result || !s.gpiRead || !s.streamScanned || s.gpiContext[0] || s.gpiContext[1] ||
        s.gpiContext[2] || s.streamMatches || (s.serialStatus & ((1u << 12) | GENI_STATUS_M_ACTIVE))) return;
    auto pins = mapRegion(0x0f130000, 4 * 4096, true);
    auto panel = mapRegion(0x0f1a1000, 2 * 4096, true);
    if (!pins || !panel) return;
    PadTouchWire wire{base(pins), base(panel), {}, {}, 0, nullptr, 0, false, false};
    __atomic_store_n(&padTouchBusState, 1u, __ATOMIC_RELEASE);
    if (!padTouchTakePins(wire)) return;
    nvt_bus bus{&wire, padTouchXfer, [](void *, unsigned ms) { IOSleep(ms); }};
    // nvt_read only touches len+2 bytes for these bounded event and identity reads.
    uint8_t scratch[128]{}, rx[128]{}, info[38]{}, trim[6]{}, packet[120]{};
    nvt_chip chip{}; chip.bus = &bus; chip.scratch = scratch; chip.rxbuf = rx;
    const int idStatus = nvt_read(&chip, 0x1fb104, trim, sizeof(trim));
    const int infoStatus = nvt_read(&chip, 0x125878, info, sizeof(info));
    __atomic_store_n(&padTouchTrim, idStatus ? 0 : (uint32_t(trim[3]) << 16 | uint32_t(trim[4]) << 8 | trim[5]), __ATOMIC_RELAXED);
    __atomic_store_n(&padTouchReset, readRegister(wire.panel, 4) & 1, __ATOMIC_RELAXED);
    bool ready = !infoStatus && padTouchValidFirmware(info);
    if (!ready) {
        OSSharedPtr<IORegistryEntry> chosen(IORegistryEntry::fromPath("/chosen", gIODTPlane), OSNoRetain);
        const bool hasProbe = chosen && chosen->getProperty("opd2404-nt36532-probe-fw");
        bool initialized = !hasProbe || padTouchLoadFirmware(chip, info, true);
        if (initialized && hasProbe) __atomic_store_n(&padTouchProbeFw, uint32_t(info[0]), __ATOMIC_RELAXED);
        ready = initialized && padTouchLoadFirmware(chip, info);
    }
    __atomic_store_n(&padTouchFw, info[0], __ATOMIC_RELAXED);
    __atomic_store_n(&padTouchFwInverse, info[1], __ATOMIC_RELAXED);
    __atomic_store_n(&padTouchPid, (uint32_t(info[35]) << 8) | info[34], __ATOMIC_RELAXED);
    __atomic_store_n(&padTouchProtocol, info[12], __ATOMIC_RELAXED);
    if (!ready) {
        __atomic_store_n(&padTouchBusState, 2u, __ATOMIC_RELEASE);
        padTouchReleasePins(wire);
        return;
    }
    wire.fastEvents = true;
    int appliedPower;
    padTouchNormalModes(chip, appliedPower);
    __atomic_store_n(&padTouchBusState, 3u, __ATOMIC_RELEASE);
    opd2404_hid_start(false);
    if (nvt_set_page(&chip, 0x125800)) { padTouchReleasePins(wire); return; }
    memset(scratch, 0, sizeof(scratch));
    // The stock interrupt is falling-edge, with an active low level. Latch
    // short pulses in the pin's own RAW_STATUS bit before enabling forwarding.
    wire.irqSense = readRegister(wire.panel, 4096 + 8);
    if (!(wire.irqSense & 0x11u) && !(readRegister(wire.panel, 4096 + 12) & 1u)) {
        const uint32_t falling = (wire.irqSense & ~0x0eu) | 0x1au;
        writeRegister(wire.panel, 4096 + 8, falling);
        wire.edgeCapture = (readRegister(wire.panel, 4096 + 8) & 0x1fu) == 0x1au;
        if (wire.edgeCapture) writeRegister(wire.panel, 4096 + 12, 0);
        else writeRegister(wire.panel, 4096 + 8, wire.irqSense);
    }
    const bool routed = padTouchArmInterrupt(wire);
    unsigned idlePolicy = 0;
    const bool allowIdleWait = routed && PE_get_default("opd2404-touch-idle", &idlePolicy, sizeof(idlePolicy)) &&
        idlePolicy == 1;
    __atomic_store_n(&padTouchSense, routed ? 3u : wire.edgeCapture ? 2u : 1u, __ATOMIC_RELAXED);
    unsigned consecutiveWdt = 0, serviced = 0;
    unsigned failedReloads = 0;
    uint64_t nextReload = 0;
    uint64_t nextPowerAttempt = 0;
    bool forwarding = routed, gestureMode = false, resumePending = false, irqObserved = false;
    bool displayAsleep = false;
    bool wasHigh = (readRegister(wire.panel, 4096 + 4) & 1) != 0;
    for (;;) {
        const unsigned stateGeneration = __atomic_load_n(&padTouchStateChanges, __ATOMIC_ACQUIRE);
        const bool asleep = opd2404_gop_asleep();
        if (displayAsleep != asleep) {
            displayAsleep = asleep;
            irqObserved = false;
            failedReloads = 0;
            consecutiveWdt = 0;
            opd2404_digitizer_reset();
            resumePending = !asleep;
            if (asleep) {
                // Keep the physical wake gesture available during display sleep.
                // The stock black-gesture path disconnects the pen, then sends 0x13.
                const uint8_t penOff[] = {0x7f, 0x11}, gesture = 0x13;
                const bool penAcknowledged = padTouchCommand(chip, penOff, sizeof(penOff));
                gestureMode = padTouchCommand(chip, &gesture, 1);
                if (penAcknowledged && gestureMode)
                    __atomic_add_fetch(&padTouchSuspendAcks, 1u, __ATOMIC_RELAXED);
                IOSleep(50);
                if (nvt_set_page(&chip, 0x125800)) break;
                memset(scratch, 0, sizeof(scratch));
            } else {
                clock_interval_to_deadline(500, kMillisecondScale, &nextReload);
            }
        }
        if (resumePending) {
            if (failedReloads < 3 && mach_absolute_time() >= nextReload) {
                wire.fastEvents = false;
                if (padTouchLoadFirmware(chip, info)) {
                    wire.fastEvents = true;
                    padTouchNormalModes(chip, appliedPower);
                    if (nvt_set_page(&chip, 0x125800)) break;
                    memset(scratch, 0, sizeof(scratch));
                    __atomic_add_fetch(&padTouchResumes, 1u, __ATOMIC_RELAXED);
                    __atomic_store_n(&padTouchBusState, 3u, __ATOMIC_RELEASE);
                    __atomic_store_n(&padTouchRecoveryDeferred, 0u, __ATOMIC_RELAXED);
                    resumePending = gestureMode = false;
                    failedReloads = 0;
                    nextReload = 0;
                } else {
                    ++failedReloads;
                    __atomic_add_fetch(&padTouchResumeErrors, 1u, __ATOMIC_RELAXED);
                    clock_interval_to_deadline(500u << failedReloads, kMillisecondScale, &nextReload);
                }
            }
            if (resumePending) { IOSleep(50); continue; }
        }
        const int online = __atomic_load_n(&padTouchCharger, __ATOMIC_ACQUIRE);
        if (!asleep && !consecutiveWdt && online >= 0 && online != appliedPower && mach_absolute_time() >= nextPowerAttempt) {
            const uint8_t cmd = online ? 0x53 : 0x51;
            if (padTouchCommand(chip, &cmd, 1)) appliedPower = online;
            clock_interval_to_deadline(1, kSecondScale, &nextPowerAttempt);
            if (nvt_set_page(&chip, 0x125800)) break;
            memset(scratch, 0, sizeof(scratch));
        }
        // GPIO162 is the stock active-low touch interrupt; read only real reports.
        const bool high = (readRegister(wire.panel, 4096 + 4) & 1) != 0;
        // Service the same latch under the IRQ lock on the watchdog path. An
        // edge arriving during SPI transfer remains pending for the next read.
        const auto lockState = routed ? IOSimpleLockLockDisableInterrupt(padTouchIrqLock) : false;
        const unsigned generation = __atomic_load_n(&padTouchIrqs, __ATOMIC_ACQUIRE);
        const bool raw = wire.edgeCapture && (readRegister(wire.panel, 4096 + 12) & 1);
        if (raw) writeRegister(wire.panel, 4096 + 12, 0);
        if (routed) IOSimpleLockUnlockEnableInterrupt(padTouchIrqLock, lockState);
        const bool latched = raw || generation != serviced || (!wire.edgeCapture && wasHigh && !high);
        // A raw edge without a delivered interrupt falls back to the short
        // watchdog interval until routing produces another real callback.
        if (generation != serviced) irqObserved = true;
        else if (raw) irqObserved = false;
        wasHigh = high;
        serviced = generation;
        const auto waitForTouch = [&] {
            const bool settled = asleep ? gestureMode : (online < 0 || online == appliedPower);
            const bool idleWait = allowIdleWait && irqObserved && forwarding && !consecutiveWdt && settled &&
                !opd2404_digitizer_active();
            padTouchWait(routed, serviced, stateGeneration, idleWait);
        };
        if (high) __atomic_fetch_add(&padTouchIrqHigh, 1u, __ATOMIC_RELAXED);
        if (latched) {
            __atomic_fetch_add(&padTouchEdges, 1u, __ATOMIC_RELAXED);
            // The stock IRQ handler reads offset zero without sending another
            // page-select transaction. Skip the address phase and its dummy byte.
            if (bus.xfer(bus.ctx, scratch, rx, sizeof(packet) + 2)) break;
            memcpy(packet, rx + 2, sizeof(packet));
            bool heartbeat = true, wdt = true;
            for (unsigned i = 0; i < 6; ++i) {
                heartbeat &= packet[i] == 0x77;
                wdt &= packet[i] == 0xfd || packet[i] == 0xfe;
            }
            bool idle = true;
            for (unsigned i = 0; i < 65 && idle; ++i) idle = packet[i] == 0xff;
            // The 14-byte pen subreport has its own checksum. Finger data may
            // be idle or corrupt while the pen is in range.
            if (!asleep && !heartbeat && !wdt) opd2404_pen_frame(packet + 65);
            consecutiveWdt = wdt ? consecutiveWdt + (consecutiveWdt < 4) : 0;
            // A stuck device must not keep downloading firmware to SRAM for
            // the life of a boot. Still accept valid packets (including wake).
            const bool defer = consecutiveWdt && (asleep || failedReloads >= 3);
            __atomic_store_n(&padTouchRecoveryDeferred, unsigned(defer), __ATOMIC_RELAXED);
            if (consecutiveWdt == 4 && !defer && mach_absolute_time() >= nextReload) {
                __atomic_add_fetch(&padTouchRecovery, 1u, __ATOMIC_RELAXED);
                __atomic_store_n(&padTouchFaultCode, uint32_t(packet[0]), __ATOMIC_RELAXED);
                opd2404_digitizer_reset();
                if (packet[0] == 0xfe && chip.swrst_sif) {
                    nvt_write_byte(&chip, chip.swrst_sif, 0xaa);
                    IOSleep(15);
                }
                uint8_t status = 0;
                if (!nvt_read(&chip, 0x125860, &status, 1))
                    __atomic_store_n(&padTouchFaultState, uint32_t(status), __ATOMIC_RELAXED);
                if (chip.map) {
                    uint8_t history[4]{};
                    // MMAP_HISTORY_EVENT0 from the stock per-topology map.
                    if (!nvt_read(&chip, chip.cascade ? 0x121afc : 0x122930, history, sizeof(history)))
                        __atomic_store_n(&padTouchHistory, OSReadBigInt32(history, 0), __ATOMIC_RELAXED);
                }
                wire.fastEvents = false;
                irqObserved = false;
                if (forwarding) { padTouchForward(wire, false); forwarding = false; }
                if (failedReloads == 1) padTouchResetController(wire);
                ++failedReloads;
                clock_interval_to_deadline(500u << failedReloads, kMillisecondScale, &nextReload);
                if (!padTouchLoadFirmware(chip, info)) {
                    // Diagnostics in the downloader change the selected page.
                    nvt_set_page(&chip, 0x125800);
                    memset(scratch, 0, sizeof(scratch));
                    consecutiveWdt = 0;
                    IOSleep(250);
                    continue;
                }
                wire.fastEvents = true;
                padTouchNormalModes(chip, appliedPower);
                if (nvt_set_page(&chip, 0x125800)) {
                    consecutiveWdt = 0;
                    IOSleep(250);
                    continue;
                }
                memset(scratch, 0, sizeof(scratch));
                if (routed) { padTouchForward(wire, true); forwarding = true; }
                consecutiveWdt = 0;
                __atomic_store_n(&padTouchBusState, 3u, __ATOMIC_RELEASE);
                continue;
            }
            if (heartbeat || wdt || idle) {
                __atomic_fetch_add(heartbeat ? &padTouchHeartbeat : wdt ? &padTouchWdt : &padTouchEmptyBus,
                    1u, __ATOMIC_RELAXED);
                if (wdt) {
                    if (forwarding) { padTouchForward(wire, false); forwarding = false; }
                    IOSleep(defer ? 100 : 50);
                } else waitForTouch();
                continue;
            }
            uint8_t sum = 0;
            for (unsigned i = 0; i < 65; ++i) sum += packet[i];
            if (sum) {
                __atomic_store_n(&padTouchBadHeader, OSReadBigInt32(packet, 0), __ATOMIC_RELAXED);
                __atomic_store_n(&padTouchChecksum, uint32_t(sum), __ATOMIC_RELAXED);
                __atomic_fetch_add(&padTouchBadPackets, 1u, __ATOMIC_RELAXED);
            }
            else {
                failedReloads = 0;
                nextReload = 0;
                if (routed && !forwarding) { padTouchForward(wire, true); forwarding = true; }
                if (asleep) {
                    unsigned id = packet[0] >> 3;
                    if (id == 30 && packet[1] == 1) id = packet[2];
                    if (gestureMode && id == 15 && opd2404_digitizer_wake_gesture())
                        __atomic_add_fetch(&padTouchGestureWakes, 1u, __ATOMIC_RELAXED);
                    continue;
                }
                opd2404_digitizer_frame(packet);
                __atomic_fetch_add(&padTouchPackets, 1u, __ATOMIC_RELAXED);
                for (unsigned i = 0; i < 10; ++i) {
                    const unsigned tag = packet[6 * i], id = tag >> 3, state = tag & 7;
                    if (id && id <= 10 && (state == 1 || state == 2))
                        __atomic_fetch_add(&padTouchContacts, 1u, __ATOMIC_RELAXED);
                }
            }
        }
        if (routed && !forwarding) { padTouchForward(wire, true); forwarding = true; }
        waitForTouch();
    }
    opd2404_digitizer_reset();
    __atomic_store_n(&padTouchBusState, 5u, __ATOMIC_RELEASE);
    if (routed) {
        auto state = IOSimpleLockLockDisableInterrupt(padTouchIrqLock);
        writeRegister(wire.panel, 4096 + 8, wire.irqSense);
        padTouchIrqPanel = nullptr;
        IOSimpleLockUnlockEnableInterrupt(padTouchIrqLock, state);
    }
    padTouchReleasePins(wire);
}
