// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PadPlatformLock.h"
struct PadWifiRail { const char *name; uint32_t millivolts; };
struct PadWifiPhyWord { uint32_t offset, value, delay; };
#include "PadWifiProfile.inc"

struct PadWifiPower {
    unsigned step, rails, phy, ltssm, root;
    uint32_t core, domain, clocks, endpoint, bar, version, bhi, ee, bank, slot;
    uint32_t sidRoot, sidRadio, sidConfig;
};
static PadWifiPower padWifiPower;
static unsigned padWifiPowerReady;
#if defined(XNU_PAD_WIFI_STACK)
extern "C" void opd2404_wifi_start();
extern "C" void opd2404_bluetooth_start() __attribute__((weak_import));
extern "C" unsigned opd2404_wifi_report(char *, size_t);
#endif

static void padWifiBits(uintptr_t base, unsigned offset, uint32_t mask, uint32_t value)
{
    const uint32_t old = read32(base, offset);
    write32(base, offset, (old & ~mask) | value);
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool padWifiWait(uintptr_t base, unsigned offset, uint32_t mask, uint32_t value, unsigned attempts)
{
    while (attempts--) {
        const uint32_t reg = read32(base, offset);
        if (reg != UINT32_MAX && (reg & mask) == value) return true;
        IODelay(10);
    }
    return false;
}

static bool padWifiVotes(PadWifiPower &state)
{
    PadPlatformGuard guard(PadPlatformResource::Rpmh);
    if (!guard) return false;
    constexpr unsigned length = 0x20000, slot = 1, bit = 1u << slot;
    auto db = padMapA750Mmio(0x81c60000, length);
    auto rsc = padMapA750Mmio(0x17a20000, 0x10000, true);
    if (!db || !rsc) return false;
    auto *copy = static_cast<uint8_t *>(IOMallocData(length));
    if (!copy) return false;
    for (unsigned i = 0; i < length; i += 4) {
        const uint32_t word = read32(db->getVirtualAddress(), i);
        memcpy(copy + i, &word, 4);
    }
    uint32_t bases[sizeof(padWifiRails) / sizeof(padWifiRails[0])]{};
    bool valid = true;
    for (unsigned i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
        QcomRpmhResource resource{};
        if (qcom_cmd_db_find(copy, length, padWifiRails[i].name, &resource) ||
            ((resource.address >> 16) & 7) != 4) valid = false;  // CMD_DB_HW_VRM
        bases[i] = resource.address;
    }
    IOFreeData(copy, length);
    auto root = rsc->getVirtualAddress();
    const auto id = read32(root, 0);
    if (!valid || id != 0x00030200 || read32(root, 0xc) != 0x800c8104) return false;
    const auto l = qcom_rsc_layout(id);
    const auto tcs = root + 0xd00, own = tcs + slot * l.tcs_stride;
    const uint32_t irq = read32(tcs, 0);
    if (irq == UINT32_MAX || read32(tcs, l.irq_status) & bit ||
        read32(own, l.status) != 1 || read32(own, l.cmd_enable) || read32(own, l.control)) return false;
    padWifiBits(tcs, 0, bit, bit);
    state.step = 2;
    for (unsigned i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
        const uint32_t addresses[] = {bases[i], bases[i] + 4};
        const uint32_t values[] = {padWifiRails[i].millivolts, 1};
        QcomRpmhWrite writes[16]{};
        const unsigned count = qcom_rpmh_active_request(&l, slot, addresses, values, 2, writes, 16);
        if (!count) return false;
        for (unsigned j = 0; j < count; ++j) write32(tcs, writes[j].offset, writes[j].value);
        __asm__ volatile("dsb sy" ::: "memory");
        if (!padWifiWait(tcs, l.irq_status, bit, bit, 2000) || read32(own, l.status) != 1) return false;
        const uint32_t response = (1u << 16) | (1u << 8);
        bool completed = padWifiWait(own, 0x40, response, response, 1) &&
                         padWifiWait(own, 0x40 + l.cmd_stride, response, response, 1);
        write32(own, l.control, 1u << 16);
        const unsigned end = qcom_rpmh_finish(&l, slot, writes, 16);
        for (unsigned j = 0; j < end; ++j) write32(tcs, writes[j].offset, writes[j].value);
        write32(own, l.wait_for_cmpl, 0);
        __asm__ volatile("dsb sy" ::: "memory");
        if (!completed) { padWifiBits(tcs, 0, bit, irq & bit); return false; }
        ++state.rails;
    }
    padWifiBits(tcs, 0, bit, irq & bit);
    return true;
}

static bool padWifiOutbound(uintptr_t atu, unsigned region, uint32_t base, uint32_t bytes,
                            uint32_t target, uint32_t type)
{
    const uintptr_t r = atu + region * 0x200;
    write32(r, 4, 0);
    if (!padWifiWait(r, 4, 1u << 31, 0, 100)) return false;
    write32(r, 8, base); write32(r, 0xc, 0);
    write32(r, 0x10, base + bytes - 1); write32(r, 0x20, 0);
    write32(r, 0x14, target); write32(r, 0x18, 0);
    write32(r, 0, type); write32(r, 4, 1u << 31);
    __asm__ volatile("dsb sy" ::: "memory");
    return padWifiWait(r, 4, 1u << 31, 1u << 31, 100);
}

#include "PadWifiDma.inc"

static void padWifiEnumerate(uintptr_t root, uintptr_t parf, PadWifiPower &s)
{
    // FDT PCIe0 iATU, type-0 configuration and the stock WCN7850 BAR0.
    constexpr uint32_t config = 0x60100000, bar = 0x60400000, bytes = 0x200000;
    auto atu = padMapA750Mmio(0x60001000, 0x1000, true);
    auto cfg = padMapA750Mmio(config, 0x1000, true);
    if (!atu || !cfg) return;
    const uintptr_t a = atu->getVirtualAddress(), c = cfg->getVirtualAddress();
    write32(root, 0x18, (read32(root, 0x18) & 0xff000000) | 0x00010100);
    if (!padWifiOutbound(a, 0, config, 0x100000, 0x01000000, 4)) return;
    s.step = 10;
    s.endpoint = read32(c, 0);
    if (s.endpoint != 0x110717cb) return;
    const uint32_t command = read32(c, 4) & 0xffff;
    const uint32_t origBar = read32(c, 0x10);
    if (command & 4 || origBar & 1 || ((origBar >> 1) & 3) == 1) return;
    write32(c, 4, command & ~3u);
    write32(c, 0x10, UINT32_MAX);
    const uint32_t mask = read32(c, 0x10);
    write32(c, 0x10, origBar);
    if ((mask & ~15u) != ~(bytes - 1) || (mask & 1) ||
        !padWifiOutbound(a, 1, bar, bytes, bar, 0)) {
        write32(c, 4, command);
        return;
    }
    s.step = 11;
    write32(root, 0x20, ((bar + bytes - 1) & 0xfff00000) | (bar >> 16));
    write32(root, 4, (read32(root, 4) & 0xffff) | 6);
    write32(c, 0x10, bar | (mask & 15));
    if ((mask & 6) == 4) write32(c, 0x14, 0);
    s.bar = read32(c, 0x10);
    if ((s.bar & ~15u) != bar) return;
    write32(c, 4, (command & ~4u) | 2); // Permit MMIO. DMA needs its own domain.
    if ((read32(c, 4) & 6) != 2) return;
    auto registers = padMapA750Mmio(bar, 0x20000);
    if (!registers) return;
    s.step = 12;
    const auto m = registers->getVirtualAddress();
    s.version = read32(m, 8);
    s.bhi = read32(m, 0x28);
    if (!s.bhi || (s.bhi & 3) || s.bhi > 0x20000 - 0x40) return;
    // Boot ROM exposes BHI before the running firmware initializes MHIVER.
    s.ee = read32(m, s.bhi + 0x28);
    if (s.ee >= 8) return;
    s.step = 13;
    unsigned mode = 0;
    if (PE_get_default("opd2404-wifi-pcie", &mode, sizeof(mode)) && mode >= 3)
        padWifiDmaDomain(s, c, parf);
}

static void padWifiTrain(PadWifiPower &s)
{
    s.step = 3;
    auto gpio = padMapA750Mmio(0x0f110000, 0x1000, true);
    auto pins = padMapA750Mmio(0x0f15e000, 0x3000, true);
    auto gcc = padMapA750Mmio(0x00100000, 0x70000, true);
    auto ref = padMapA750Mmio(0x01ff1000, 0x1000, true);
    if (!gpio || !pins || !gcc || !ref) return;
    const auto w = gpio->getVirtualAddress(), p = pins->getVirtualAddress(), g = gcc->getVirtualAddress();
    // Keep PERST# asserted while enabling the radio, and leave BT_EN alone.
    padWifiBits(p, 4, 2, 0);
    padWifiBits(p, 0, 0x3ff, 0x201);
    padWifiBits(p, 0x1000, 0x3ff, 7);  // GPIO95 is PCIe0 CLKREQ_N function 1.
    padWifiBits(p, 0x2000, 0x3ff, 3);
    padWifiBits(w, 4, 2, 0);
    padWifiBits(w, 0, 0x3ff, (1u << 9) | (7u << 6) | 3);
    IOSleep(20);
    padWifiBits(w, 4, 2, 2);
    IOSleep(60);
    s.step = 4;
    padWifiBits(g, 0x5214c, 9, 0);
    padWifiBits(g, 0x6b004, 1, 0);
    padWifiBits(g, 0x6c000, 1, 0);
    const bool coreOn = padWifiWait(g, 0x6b004, 1u << 31, 1u << 31, 2000);
    const bool phyOn = padWifiWait(g, 0x6c000, 1u << 31, 1u << 31, 2000);
    s.core = read32(g, 0x6b004); s.domain = read32(g, 0x6c000);
    if (!coreOn || !phyOn) return;
    s.step = 5;
    // SM8650 GCC aux is XO, the PHY rate-change source is GPLL0-even / 3.
    padWifiBits(g, 0x6b078, 0x71f, 0); padWifiBits(g, 0x6b074, 1, 1);
    padWifiBits(g, 0x6b05c, 0x71f, 0x605); padWifiBits(g, 0x6b058, 1, 1);
    if (!padWifiWait(g, 0x6b074, 1, 0, 500) || !padWifiWait(g, 0x6b058, 1, 0, 500)) return;
    padWifiBits(g, 0x6b070, 3, 2);
    padWifiBits(g, 0x52008, 0x7f, 0x7f);
    constexpr uint32_t vote0 = (1u << 12) | (1u << 19) | (1u << 22);
    padWifiBits(g, 0x52000, vote0, vote0);
    padWifiBits(ref->getVirtualAddress(), 0x100, 1, 1);
    constexpr unsigned branches[] = {0x6b020, 0x6b02c, 0x6b038, 0x6b03c};
    for (unsigned i = 0; i < 4; ++i) {
        if (padWifiWait(g, branches[i], 1u << 31, 0, 1000)) s.clocks |= 1u << i;
    }
    if (s.clocks != 15) return;
    s.step = 6;
    constexpr unsigned resetOffsets[] = {0x6b000, 0x6c01c};
    for (unsigned offset : resetOffsets) {
        padWifiBits(g, offset, 1, 1); IOSleep(1); padWifiBits(g, offset, 1, 0); IOSleep(1);
    }
    auto parf = padMapA750Mmio(0x1c00000, 0x3000, true);
    auto phy = padMapA750Mmio(0x1c06000, 0x2000, true);
    auto dbi = padMapA750Mmio(0x60000000, 0x1000, true);
    if (!parf || !phy || !dbi) return;
    const auto f = parf->getVirtualAddress(), q = phy->getVirtualAddress(), d = dbi->getVirtualAddress();
    write32(f, 0x1000, 4); padWifiBits(f, 0x40, 1, 0);
    write32(f, 0x350, 0); write32(f, 0, 0x365e);
    padWifiBits(f, 0x174, 1u << 4, 1u << 4);
    write32(f, 0x358, 0x4000000);  // qcom,slv-addr-space-size on this RC
    for (const auto &word : padWifiPhySequence) {
        write32(q, word.offset, word.value);
        __asm__ volatile("dsb sy" ::: "memory");
        if (word.delay) IOSleep(word.delay);
    }
    const bool ready = padWifiWait(q, 0x214, 1u << 6, 0, 2000);
    s.phy = read32(q, 0x214);
    if (!ready) return;
    s.step = 7;
    padWifiBits(g, 0x6b070, 3, 0);
    if (!padWifiWait(g, 0x6b048, 1u << 31, 0, 1000)) return;
    s.root = read32(d, 0);
    if ((s.root & 0xffff) != 0x17cb) return;
    padWifiBits(p, 4, 2, 2);
    IOSleep(10);
    padWifiBits(f, 0x1b0, 1u << 8, 1u << 8);
    s.step = 8;
    for (unsigned i = 0; i < 1000; ++i) {
        s.ltssm = read32(d, 0x728) & 63;
        if (s.ltssm == 0x11 && (read32(d, 0x72c) & 16)) { s.step = 9; break; }
        IOSleep(1);
    }
    if (s.step == 9) padWifiEnumerate(d, f, s);
}

static void padWifiPowerThread(void *, wait_result_t)
{
    PadWifiPower state{};
    unsigned gpu = 0, activate = 0;
    if (PE_parse_boot_argn("opd2404-a750-clock-observe", &gpu, sizeof(gpu)) && gpu &&
        PE_parse_boot_argn("opd2404-a750-cx-activate", &activate, sizeof(activate)) && activate) {
        // Let CX/MX establish the GPU boot vote first on the shared RPMh DRV.
        // The two consumers own separate TCS slots.
        for (unsigned i = 0; i < 500 && !__atomic_load_n(&padA750CxReady, __ATOMIC_ACQUIRE); ++i) IOSleep(2);
    }
    state.step = 1;
    const bool railsReady = padWifiVotes(state);
    if (railsReady) padWifiTrain(state);
    padWifiPower = state;
    __atomic_store_n(&padWifiPowerReady, 1u, __ATOMIC_RELEASE);
#if defined(XNU_PAD_WIFI_STACK)
    unsigned mode = 0;
    if (railsReady && PE_get_default("opd2404-wifi-pcie", &mode, sizeof(mode)) && mode == 4) {
        // Both radios need the WCN supplies. Only WLAN uses the PCIe link.
        if (opd2404_bluetooth_start) opd2404_bluetooth_start();
        if (state.step == 18) opd2404_wifi_start();
    }
#endif
    thread_terminate(current_thread());
}
