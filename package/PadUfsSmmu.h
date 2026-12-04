// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

static bool padUfsIdentityContext(uint32_t cbar, uint32_t cba2r, uint32_t sctlr)
{
    // Stage 1 disabled, stage 2 bypass, 64-bit input addresses.
    return (cbar & 0x30000U) == 0x10000U && (cba2r & 1U) && !(sctlr & 1U);
}

template <class Read>
static bool padInheritUfsSmmu(uint16_t stream, uint64_t dma, uint64_t bytes, Read read, UfsSmmuPlan &plan)
{
    // The boot firmware has already installed this board's UFS stream.
    // Only interpret the legacy SMR format observed at this handoff.
    if (stream != 0x60 || (read(0) & 0x9U) || !bytes) return false;
    const uint32_t id0 = read(0x20);
    const uint32_t id1 = read(0x24);
    const uint32_t id2 = read(0x28);
    const unsigned banks = id1 & 255U;
    const unsigned pages = 1U << (((id1 >> 28) & 7U) + 1);
    if (!(id0 & (1U << 27)) || (id1 & (1U << 31)) || (pages + banks) * 4096U > 0xd0000U)
        return false;
    for (unsigned shift = 0; shift <= 8; shift += 4) {
        const unsigned bits = ufsSmmuAddressBits((id2 >> shift) & 15U);
        if (!bits || dma >= (1ULL << bits) || bytes > (1ULL << bits) - dma) return false;
    }

    UfsSmmuPlan inherited;
    const unsigned groups = (id0 & 255U) < 128U ? (id0 & 255U) : 128U;
    for (unsigned index = 0; index < groups; ++index) {
        const uint32_t match = read(0x800 + 4 * index);
        const uint32_t mask = (match >> 16) & 0x7fffU;
        if (!(match & 0x80000000U) || ((match ^ stream) & 0xffffU & ~mask)) continue;
        if (inherited.reuse || match != (0x80000000U | stream)) return false;

        const uint32_t route = read(0xc00 + 4 * index);
        const unsigned bank = route & 255U;
        if ((route & ~255U) || bank >= banks ||
            !padUfsIdentityContext(read(0x1000 + 4 * bank), read(0x1800 + 4 * bank),
                                   read((pages + bank) * 4096U))) return false;
        inherited.slot = index;
        inherited.bank = bank;
        inherited.pages = pages;
        inherited.smr = match;
        inherited.s2cr = route;
        inherited.reuse = true;
    }
    if (!inherited.reuse) return false;
    plan = inherited;
    return true;
}
