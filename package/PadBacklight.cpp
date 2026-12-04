// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404, stock KTZ8866 master and secondary on QUP1 SE6 (0xa98000) and SE2 (0xa88000).
// Supports both display sleep/wake power transitions and real-time 11-bit brightness control (0..2047).
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSSharedPtr.h>
#include "GeniI2c.h"
#include "PadBacklightRange.h"

namespace {
struct Engine {
    uint32_t branch, firmware, interface, clock, scl, status, dma, tx, rx, gsi, pins[2], level, original, failure, irq;
};
struct Handoff {
    uint32_t before, held, after;
    int result;
    unsigned on, sleeps, wakes, pending, sets;
    uint32_t currentLevel;
    Engine engine[2];
};
Handoff handoff;
IOLock *reportLock;
unsigned sleeps, wakes, levelSets;
bool panelOff = false;

IOLock *ensureLock() {
    IOLock *lock = __atomic_load_n(&reportLock, __ATOMIC_ACQUIRE);
    if (lock) return lock;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&reportLock, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return expected;
    }
    return fresh;
}

OSSharedPtr<IOMemoryMap> mapRegisters(uint64_t address, size_t size, bool writable = false) {
    OSSharedPtr<IOMemoryDescriptor> desc(IOMemoryDescriptor::withPhysicalAddress(address, size,
        writable ? kIODirectionInOut : kIODirectionIn), OSNoRetain);
    return OSSharedPtr<IOMemoryMap>(desc ? desc->map(kIOMapInhibitCache |
        (writable ? 0 : kIOMapReadOnly)) : nullptr, OSNoRetain);
}
uint32_t reg(const OSSharedPtr<IOMemoryMap> &map, unsigned offset) {
    return *reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + offset);
}
void vote(const OSSharedPtr<IOMemoryMap> &map, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + 8) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

// Poll the shared GENI transfer state machine. Keep the external IRQ line
// masked until firmware configuration has been restored.
struct Bus {
    GeniI2c i2c;
    volatile uint32_t *base;
    uint32_t saved[11];
    bool configured;
    uint32_t failure, irq;
};
constexpr unsigned savedRegisters[] = {GENI_DMA_MODE, GENI_TX_PACK0, GENI_TX_PACK1, GENI_RX_PACK0,
    GENI_RX_PACK1, GENI_BYTE_GRAN, GENI_TX_WATERMARK, GENI_TX_LEN, GENI_RX_LEN, GENI_M_IRQ_EN, GENI_SE_IRQ_EN};
static_assert(sizeof(Bus::saved) == sizeof(savedRegisters), "GENI handoff register count");
uint32_t readBus(void *ctx, uint32_t offset) {
    return static_cast<Bus *>(ctx)->base[offset / 4];
}
void writeBus(Bus &bus, unsigned offset, uint32_t value) {
    bus.base[offset / 4] = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
void pollWrite(void *ctx, uint32_t offset, uint32_t value) {
    auto &bus = *static_cast<Bus *>(ctx);
    writeBus(bus, offset, offset == GENI_SE_IRQ_EN ? value & ~GENI_SE_M_IRQ_EN : value);
}
bool prepareBus(Bus &bus) {
    for (unsigned i = 0; i < sizeof(savedRegisters) / sizeof(*savedRegisters); ++i)
        bus.saved[i] = readBus(&bus, savedRegisters[i]);
    writeBus(bus, GENI_SE_IRQ_EN, readBus(&bus, GENI_SE_IRQ_EN) & ~GENI_SE_M_IRQ_EN);
    bus.configured = true;
    GeniIo io{readBus, pollWrite, &bus};
    return geni_i2c_prepare(&bus.i2c, &io, 0x11, nullptr) == 0;
}
void releaseBus(Bus &bus) {
    if (!bus.configured) return;
    for (unsigned i = 0; i < sizeof(savedRegisters) / sizeof(*savedRegisters); ++i)
        writeBus(bus, savedRegisters[i], bus.saved[i]);
}
bool transfer(Bus &bus, uint8_t reg, uint8_t &value, bool write) {
    if (readBus(&bus, 0x40) & 0x1001u) return false;
    int rc = write ? geni_i2c_start_write(&bus.i2c, reg, value) : geni_i2c_start_read(&bus.i2c, reg);
    if (rc) return false;
    int result = GeniPending;
    for (unsigned phase = 0; phase < 3 && result == GeniPending; ++phase) {
        for (unsigned i = 0; i < 100 && result == GeniPending; ++i) {
            result = geni_i2c_poll(&bus.i2c);
            if (result == GeniPending) IODelay(20);
        }
        if (result == GeniPending) result = geni_i2c_timeout(&bus.i2c);
    }
    if (result != GeniDone) {
        if (!bus.failure) {
            bus.failure = (write ? 0x10000u : 0u) | (uint32_t(reg) << 8) | bus.i2c.error;
            bus.irq = bus.i2c.error_status;
        }
        return false;
    }
    if (!write) value = bus.i2c.data;
    return true;
}
constexpr uint8_t brightnessRegs[] = {0x04, 0x05, 0x08};
struct Levels { uint8_t value[3][2]; };
Levels awake;
bool awakeKnown = false;
bool restoreNeeded = false;

uint32_t unpackLevel(const Levels &levels, unsigned i) {
    return (uint32_t(levels.value[1][i]) << 3) | (uint32_t(levels.value[0][i]) & 7u);
}
void fillLevel(Levels &out, uint32_t level, uint8_t enReg) {
    if (level > 2047u) level = 2047u;
    for (unsigned i = 0; i < 2; ++i) {
        out.value[0][i] = static_cast<uint8_t>(level & 7u);
        out.value[1][i] = static_cast<uint8_t>((level >> 3) & 0xffu);
        out.value[2][i] = level ? enReg : 0u;
    }
}
bool readLevels(Bus (&buses)[2], Levels &out) {
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned i = 0; i < 2; ++i)
            if (!transfer(buses[i], brightnessRegs[r], out.value[r][i], false)) return false;
    return true;
}
uint32_t packed(const Levels &levels, unsigned i) {
    return (uint32_t(levels.value[2][i]) << 16) | (uint32_t(levels.value[1][i]) << 8) | levels.value[0][i];
}
bool program(Bus (&buses)[2], const Levels &desired, bool waking, Handoff &state) {
    bool ok = true;
    for (unsigned r = 0; r < 3; ++r) {
        if (waking && r == 2) IOSleep(20);
        for (unsigned i = 0; i < 2; ++i) {
            uint8_t value = desired.value[r][i];
            bool done = transfer(buses[i], brightnessRegs[r], value, true);
            if (!done && !waking) return false;
            ok &= done;
        }
    }
    Levels after{};
    if (!readLevels(buses, after)) return false;
    for (unsigned i = 0; i < 2; ++i) state.engine[i].level = packed(after, i);
    state.currentLevel = unpackLevel(after, 0);
    return ok && memcmp(&after, &desired, sizeof(after)) == 0;
}

enum OpKind { kOpPowerOff, kOpPowerOn, kOpReadLevel, kOpSetLevel };

int executeOp(Handoff &state, OpKind op, uint32_t requestedLevel, int32_t *outLevel) {
    auto votes = mapRegisters(0x152000, 0x1000, true);
    auto wrapper = mapRegisters(0x123000, 0x1000);
    auto branches = mapRegisters(0x118000, 0x1000);
    if (!votes || !wrapper || !branches) return -12;
    constexpr uint32_t common = 0xfu << 18, serial = (1u << 28) | (1u << 24);
    state.before = reg(votes, 8);
    if (state.before == UINT32_MAX || (state.before & common) != common) return -19;
    const unsigned commonOffsets[] = {0x154, 0x144, 0x13c, 0x140};
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t v = reg(wrapper, commonOffsets[i]);
        if (v == UINT32_MAX || ((v >> 31) && !(i >= 2 && (v & 2)))) return -19;
    }
    const uint32_t added = serial & ~state.before;
    if (added) vote(votes, reg(votes, 8) | added);
    state.held = reg(votes, 8);
    int result = -110;
    for (unsigned i = 0; i < 25; ++i) {
        state.engine[0].branch = reg(branches, 0x62c);
        state.engine[1].branch = reg(branches, 0x274);
        if ((state.held & serial) == serial && !(state.engine[0].branch >> 31) &&
            !(state.engine[1].branch >> 31)) {
            result = 0;
            break;
        }
        IODelay(40);
    }
    constexpr uint32_t address[] = {0xa98000, 0xa88000};
    OSSharedPtr<IOMemoryMap> engines[2], pins[2];
    Bus buses[2]{};
    constexpr uint32_t pinBase[] = {0xf138000, 0xf128000}; // GPIO 56/57, 40/41.
    if (!result) for (unsigned i = 0; i < 2; ++i) {
        auto &engine = engines[i];
        engine = mapRegisters(address[i], 0x4000, true);
        pins[i] = mapRegisters(pinBase[i], 0x2000);
        if (!engine || !pins[i]) { result = -12; break; }
        buses[i].base = reinterpret_cast<volatile uint32_t *>(engine->getVirtualAddress());
        auto &s = state.engine[i];
        s.firmware = reg(engine, GENI_FW_REVISION);
        s.interface = reg(engine, GENI_IF_DISABLE);
        s.clock = reg(engine, GENI_CLK_CFG);
        s.scl = reg(engine, GENI_SCL_COUNTERS);
        s.status = reg(engine, 0x40);
        s.dma = reg(engine, GENI_DMA_MODE);
        s.tx = reg(engine, GENI_TX_FIFO_STATUS);
        s.rx = reg(engine, GENI_RX_FIFO_STATUS);
        s.gsi = reg(engine, 0xe18);
        for (unsigned pin = 0; pin < 2; ++pin)
            s.pins[pin] = reg(pins[i], 0x1000 * pin);
    }
    for (unsigned i = 0; !result && i < 2; ++i) {
        const auto &e = state.engine[i];
        if ((e.firmware >> 8 & 0xffu) != GENI_PROTO_I2C || e.interface || !(e.clock & 1u) ||
            !e.scl || (e.status & 0x1001u) || e.dma || e.gsi ||
            GENI_TX_FIFO_WORDS(e.tx) || GENI_RX_FIFO_WORDS(e.rx)) result = -95;
        for (auto cfg : e.pins) if (((cfg >> 2) & 15) != 1) result = -16;
    }
    if (!result) {
        if (!prepareBus(buses[0]) || !prepareBus(buses[1])) {
            result = -19;
        } else {
            if (!awakeKnown) {
                Levels current{};
                if (!readLevels(buses, current)) {
                    result = -6;
                } else {
                    for (unsigned i = 0; i < 2; ++i) state.engine[i].level = packed(current, i);
                    state.currentLevel = unpackLevel(current, 0);
                    if (current.value[0][0] <= 7 && current.value[0][1] <= 7 &&
                        (current.value[0][0] | current.value[1][0]) &&
                        current.value[2][0] == 0x4f && current.value[2][1] == 0x4f) {
                        awake = current;
                        awakeKnown = true;
                    } else if (op == kOpPowerOff || op == kOpPowerOn) {
                        result = -22;
                    }
                }
            }
            if (!result) {
                for (unsigned i = 0; i < 2; ++i) state.engine[i].original = packed(awake, i);
                if (op == kOpReadLevel) {
                    Levels cur{};
                    if (!readLevels(buses, cur)) {
                        result = -6;
                    } else {
                        for (unsigned i = 0; i < 2; ++i) state.engine[i].level = packed(cur, i);
                        state.currentLevel = unpackLevel(cur, 0);
                        if (outLevel) *outLevel = static_cast<int32_t>(state.currentLevel);
                    }
                } else if (op == kOpSetLevel) {
                    const uint32_t clamped = requestedLevel > 2047u ? 2047u : requestedLevel;
                    const uint8_t enReg = awakeKnown ? awake.value[2][0] : 0x4fu;
                    Levels desired{};
                    fillLevel(desired, clamped, enReg);
                    if (clamped > 0) {
                        awake = desired;
                        awakeKnown = true;
                    }
                    if (!panelOff) {
                        const bool needWake = (clamped > 0) && restoreNeeded;
                        if (program(buses, desired, needWake, state)) {
                            if (clamped > 0) restoreNeeded = false;
                            else restoreNeeded = true;
                            ++levelSets;
                            if (outLevel) *outLevel = static_cast<int32_t>(state.currentLevel);
                        } else {
                            result = -121;
                        }
                    } else if (outLevel) {
                        *outLevel = static_cast<int32_t>(clamped);
                    }
                } else if (op == kOpPowerOff) {
                    restoreNeeded = true;
                    panelOff = true;
                    Levels dark{};
                    if (program(buses, dark, false, state)) {
                        ++sleeps;
                        result = 0;
                    } else {
                        bool restored = program(buses, awake, true, state);
                        if (restored) { restoreNeeded = false; panelOff = false; }
                        result = restored ? -5 : -121;
                    }
                } else if (op == kOpPowerOn) {
                    if (program(buses, awake, true, state)) {
                        panelOff = false;
                        restoreNeeded = false;
                        ++wakes;
                        result = 0;
                    } else {
                        panelOff = true;
                        restoreNeeded = true;
                        Levels dark{};
                        (void)program(buses, dark, false, state);
                        result = -121;
                    }
                }
            }
            for (unsigned i = 0; i < 2; ++i) {
                state.engine[i].failure = buses[i].failure;
                state.engine[i].irq = buses[i].irq;
                releaseBus(buses[i]);
            }
        }
    }
    if (added) vote(votes, reg(votes, 8) & ~added);
    state.after = reg(votes, 8);
    return result;
}
} // namespace

extern "C" bool opd2404_backlight_power(bool on) {
    IOLock *lock = ensureLock();
    if (!lock) return false;
    IOLockLock(lock);
    if (on && !restoreNeeded && !panelOff) {
        IOLockUnlock(lock);
        return true;
    }
    Handoff sample{};
    sample.result = executeOp(sample, on ? kOpPowerOn : kOpPowerOff, 0, nullptr);
    sample.on = on ? 1u : 0u;
    sample.sleeps = sleeps;
    sample.wakes = wakes;
    sample.sets = levelSets;
    sample.pending = restoreNeeded ? 1u : 0u;
    handoff = sample;
    const bool ok = sample.result == 0;
    IOLockUnlock(lock);
    return ok;
}

extern "C" int opd2404_backlight_get_level(int32_t *outLevel) {
    if (!outLevel) return -22;
    IOLock *lock = ensureLock();
    if (!lock) return -12;
    IOLockLock(lock);
    Handoff sample{};
    int32_t level = 0;
    sample.result = executeOp(sample, kOpReadLevel, 0, &level);
    sample.on = panelOff ? 0u : 1u;
    sample.sleeps = sleeps;
    sample.wakes = wakes;
    sample.sets = levelSets;
    sample.pending = restoreNeeded ? 1u : 0u;
    if (!sample.result) {
        handoff = sample;
        *outLevel = level;
    }
    IOLockUnlock(lock);
    return sample.result;
}

extern "C" int opd2404_backlight_set_level(uint32_t level) {
    if (level > 2047u) level = 2047u;
    IOLock *lock = ensureLock();
    if (!lock) return -12;
    IOLockLock(lock);
    Handoff sample{};
    int32_t readback = 0;
    sample.result = executeOp(sample, kOpSetLevel, level, &readback);
    sample.on = panelOff ? 0u : 1u;
    sample.sleeps = sleeps;
    sample.wakes = wakes;
    sample.sets = levelSets;
    sample.pending = restoreNeeded ? 1u : 0u;
    handoff = sample;
    IOLockUnlock(lock);
    return sample.result;
}

extern "C" uint32_t opd2404_backlight_step_target(uint32_t current, int32_t direction) {
    // 16 perceptual steps from the first lit level to the hardware maximum.
    using namespace PadBacklightRange;
    static const uint16_t kSteps[] = {
        kMinVisibleLevel, 160, 192, 224, 256, 352, 480, 624,
        784, 960, 1152, 1360, 1584, 1808, 1936, kMaxLevel
    };
    constexpr unsigned kCount = sizeof(kSteps) / sizeof(kSteps[0]);
    if (current < kMinVisibleLevel) return kMinVisibleLevel;
    unsigned idx = 0;
    uint32_t bestDiff = UINT32_MAX;
    for (unsigned i = 0; i < kCount; ++i) {
        const uint32_t diff = current >= kSteps[i] ? current - kSteps[i] : kSteps[i] - current;
        if (diff < bestDiff) { bestDiff = diff; idx = i; }
    }
    if (direction > 0 && idx + 1u < kCount) ++idx;
    else if (direction < 0 && idx > 0u) --idx;
    return kSteps[idx];
}

extern "C" bool opd2404_backlight_service_step(int32_t) __attribute__((weak_import));

extern "C" int opd2404_backlight_step(int32_t direction) {
    if (opd2404_backlight_service_step && opd2404_backlight_service_step(direction)) return 0;
    int32_t current = 0;
    const int result = opd2404_backlight_get_level(&current);
    return result ? result : opd2404_backlight_set_level(opd2404_backlight_step_target(current, direction));
}

extern "C" unsigned opd2404_backlight_service_report(char *, size_t) __attribute__((weak_import));

extern "C" unsigned opd2404_backlight_report(char *out, size_t room) {
    auto *lock = __atomic_load_n(&reportLock, __ATOMIC_ACQUIRE);
    if (!lock) return 0;
    IOLockLock(lock);
    auto s = handoff;
    IOLockUnlock(lock);
    if (!s.before && !s.result) return 0;
    unsigned used = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const auto &e = s.engine[i];
        int n = snprintf(out + used, room - used,
            "OPD2404 backlight: se=%u result=%d cur=%u votes=%x/%x/%x branch=%x fw=%x if=%x clk=%x scl=%x status=%x dma=%x tx=%x rx=%x gsi=%x pins=%x/%x original=%x level=%x on=%u sleeps=%u wakes=%u sets=%u pending=%u failure=%x irq=%x\n",
            i ? 2 : 6, s.result, s.currentLevel, s.before, s.held, s.after, e.branch, e.firmware,
            e.interface, e.clock, e.scl, e.status, e.dma, e.tx, e.rx, e.gsi, e.pins[0], e.pins[1], e.original, e.level, s.on, s.sleeps, s.wakes, s.sets, s.pending, e.failure, e.irq);
        if (n < 0 || static_cast<size_t>(n) >= room - used) break;
        used += static_cast<unsigned>(n);
    }
    if (opd2404_backlight_service_report && used < room)
        used += opd2404_backlight_service_report(out + used, room - used);
    return used;
}
