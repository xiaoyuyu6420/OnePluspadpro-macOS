// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 PCIe0 and WCN7850 handoff. GCC and TLMM are accessible before
// the radio is powered. Only sample the root port when PCIe0 is live.
struct PadWifiPcie {
    unsigned stage, halted, pins;
    uint32_t corePower, phyPower, rootId, link;
};
static PadWifiPcie padWifiPcie;

static void padObserveWifiPcie()
{
    auto gcc = padMapA750Mmio(0x0016b000, 0x2000);
    if (!gcc) return;
    auto &state = padWifiPcie;
    const auto base = gcc->getVirtualAddress();
    state.corePower = read32(base, 4);
    state.phyPower = read32(base, 0x1000);
    constexpr unsigned branches[] = {0x20, 0x2c, 0x38, 0x3c, 0x48, 0x54};
    for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); ++i) {
        if (read32(base, branches[i]) & (1u << 31)) state.halted |= 1u << i;
    }
    // Two bits per pin: input level then output latch; order follows the FDT.
    constexpr unsigned gpios[] = {16, 17, 18, 19, 94, 95, 96};
    for (unsigned i = 0; i < sizeof(gpios) / sizeof(gpios[0]); ++i) {
        auto pin = padMapA750Mmio(0x0f100000 + gpios[i] * 4096, 4096);
        if (!pin) return;
        const uint32_t io = read32(pin->getVirtualAddress(), 4);
        if (io == UINT32_MAX) return;
        state.pins |= (io & 3) << (i * 2);
    }
    state.stage = 1;
    if (state.corePower == UINT32_MAX || state.phyPower == UINT32_MAX ||
        !(state.corePower & state.phyPower & (1u << 31)) || state.halted) return;
    auto dbi = padMapA750Mmio(0x60000000, 0x1000);
    if (!dbi) return;
    state.rootId = read32(dbi->getVirtualAddress(), 0);
    if (!state.rootId || state.rootId == UINT32_MAX) return;
    state.link = read32(dbi->getVirtualAddress(), 0x80);
    state.stage = 2;
}

static unsigned padReportWifiPcie(char *text, size_t capacity)
{
    const auto &s = padWifiPcie;
    if (!s.stage) return 0;
    int count = snprintf(text, capacity,
        "OPD2404 WiFi PCIe: stage=%u core=%08x phy=%08x halted=%02x pins=%04x dbi=%08x link=%08x\n",
        s.stage, s.corePower, s.phyPower, s.halted, s.pins, s.rootId, s.link);
    return count > 0 && static_cast<size_t>(count) < capacity ? static_cast<unsigned>(count) : 0;
}
