// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PadDpuMap.h"

// Changes are made under the display context lock, including PTE and TLB
// operations. Admission checks may observe the block without taking the lock.
static unsigned gPadDpuSlotPages[kDpuSlots];
static bool gPadDpuBlocked;

static bool padDpuContextOwned()
{
    return (read32(gDpuCb, 0) & 0xe1) == 0x61 &&
        read32(gDpuCb, 0x20) == static_cast<uint32_t>(gPadDpuTablePhysical) &&
        read32(gDpuCb, 0x24) == static_cast<uint32_t>(gPadDpuTablePhysical >> 32) &&
        read32(gDpuCb, 0x30) == (32u | (1u << 23));
}

static bool padDpuLiveDomainOwned()
{
    // Runtime access is confined to the context bank used for slot mapping.
    // NativeUfs only qualifies global stream-matching registers at handoff.
    if (!padDpuContextOwned()) return false;
    constexpr unsigned paBits[] = {32, 36, 40, 42, 44, 48};
    const uint32_t tcr2 = read32(gDpuCb, 0x10);
    const unsigned pasize = tcr2 & 7u;
    return pasize < sizeof(paBits) / sizeof(*paBits) &&
        gPadDpuPhysicalLimit == (UINT64_C(1) << paBits[pasize]) && (tcr2 & 0x38000u) == (7u << 15) &&
        (read32(gDpuCb, 0x38) & 0xff) == 0x44 &&
        !(read32(gDpuCb, 0x58) & kDpuFaults) && !(read32(gDpuCb, 0x7f4) & 1);
}

static bool padDpuWaitIdle()
{
    for (unsigned spin = 0; spin < 100000; ++spin) {
        if (!(read32(gDpuCb, 0x7f4) & 1)) {
            // Complete the MMIO observation before modifying or releasing pages.
            __asm__ volatile("dsb sy" ::: "memory");
            return padDpuContextOwned();
        }
    }
    return false;
}

static PadDpuMapResult padDpuPoison()
{
    // The DPU may still use an IOVA. Retain the bank tables and splash identity
    // and keep translation enabled: bypass would redirect fetches into DRAM.
    __atomic_store_n(&gPadDpuBlocked, true, __ATOMIC_RELEASE);
    return PadDpuMapUnknown;
}

static PadDpuMapResult padDpuMapLocked(uint64_t *tables, unsigned slot,
    const uint64_t *pages, unsigned count, uint32_t *iova)
{
    if (__atomic_load_n(&gPadDpuBlocked, __ATOMIC_RELAXED)) return PadDpuMapUnknown;

    unsigned &mappedPages = gPadDpuSlotPages[slot];
    if (count && mappedPages) return PadDpuMapUntouched;
    if (!count && !mappedPages) return PadDpuMapOk;
    if (!padDpuWaitIdle()) return padDpuPoison();

    constexpr uint64_t attrs = (3ull << 53) | (1u << 10) | (3u << 6) | 3u;
    constexpr unsigned entriesPerSlot = kDpuSlotTables * 512;
    uint64_t *l3 = tables + 1024 + slot * entriesPerSlot;
    const size_t bytes = (count ? count : mappedPages) * sizeof(*l3);
    if (count) {
        for (unsigned i = 0; i < count; ++i) l3[i] = pages[i] | attrs;
    } else {
        bzero(l3, bytes);
    }
    dpuClean(l3, bytes);

    const bool synced = dpuTlbFlush(gDpuCb);
    // If the command took too long, only observe it. A second invalidation or
    // PTE update may run only after the outstanding TLBSYNC is seen complete.
    if (!padDpuWaitIdle()) return padDpuPoison();
    if (!synced && count) {
        bzero(l3, bytes);
        dpuClean(l3, bytes);
        dpuTlbFlush(gDpuCb);
        if (!padDpuWaitIdle()) return padDpuPoison();
        return PadDpuMapRolledBack;
    }

    mappedPages = count;
    if (count) *iova = kDpuWindow + slot * kDpuSlotBytes;
    return PadDpuMapOk;
}

extern "C" PadDpuMapResult opd2404_dpu_map_slot(unsigned slot, const uint64_t *pages,
    unsigned count, uint32_t *iova)
{
    if (iova) *iova = 0;
    if (slot >= kDpuSlots || count > kDpuSlotBytes / 4096 ||
        (count ? (!pages || !iova) : pages != nullptr)) return PadDpuMapUntouched;
    auto *tables = __atomic_load_n(&gDpuTables, __ATOMIC_ACQUIRE);
    if (!tables) return PadDpuMapUntouched;
    for (unsigned i = 0; i < count; ++i) {
        if (!pages[i] || (pages[i] & 4095) || pages[i] >= gPadDpuPhysicalLimit)
            return PadDpuMapUntouched;
    }

    IOLockLock(gDpuLock);
    const auto result = padDpuMapLocked(tables, slot, pages, count, iova);
    IOLockUnlock(gDpuLock);
    return result;
}

extern "C" bool opd2404_dpu_domain_ready()
{
    return __atomic_load_n(&gDpuTables, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&gPadDpuBlocked, __ATOMIC_ACQUIRE);
}

extern "C" bool opd2404_dpu_domain_revalidate()
{
    if (!__atomic_load_n(&gDpuTables, __ATOMIC_ACQUIRE)) return false;

    IOLockLock(gDpuLock);
    const bool owned = !__atomic_load_n(&gPadDpuBlocked, __ATOMIC_RELAXED) &&
        padDpuLiveDomainOwned();
    if (!owned) padDpuPoison();
    IOLockUnlock(gDpuLock);
    return owned;
}

extern "C" void opd2404_dpu_domain_quarantine()
{
    if (!__atomic_load_n(&gDpuTables, __ATOMIC_ACQUIRE)) return;
    IOLockLock(gDpuLock);
    padDpuPoison();
    IOLockUnlock(gDpuLock);
}

// Keep the dormant generic display path linkable. Its zero result cannot
// convey uncertain mappings to callers, so it must never change board PTEs.
extern "C" uint32_t native_ufs_dpu_map(unsigned, const uint64_t *, unsigned)
{
    return 0;
}
