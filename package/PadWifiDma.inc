// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stock CNSS reserves IOVAs 0x98000000..0xafffffff for PCI requester 01:00.0.
// The first 128 MiB back the project's ath12k coherent arena. Its native CPU
// pages can be discontiguous. Only wired pages from this descriptor are mapped.
#include "PadPlatformLock.h"
static constexpr unsigned padWifiIova = 0x98000000, padWifiArenaSize = 128u << 20;

static bool padWifiDmaDomain(PadWifiPower &s, uintptr_t cfg, uintptr_t parf)
{
    PadPlatformGuard guard(PadPlatformResource::AppsSmmu);
    if (!guard) return false;
    constexpr unsigned leaves = padWifiArenaSize >> 21, tableBytes = (2 + leaves) * 4096;
    if ((read32(cfg, 4) & 4) || read32(cfg, 0) != 0x110717cb || !gHost.smmu) return false;
    const uintptr_t smmu = gHost.smmu;
    if ((read32(smmu, 0) & 9) || read32(smmu, 0) == UINT32_MAX) return false;
    auto read = [smmu](unsigned offset) { return read32(smmu, offset); };
    auto write = [smmu](unsigned offset, uint32_t value) {
        write32(smmu, offset, value);
        __asm__ volatile("dsb sy" ::: "memory");
    };
    s.step = 14;
    const UfsSmmuPlan plan = planUfsSmmu(0x1401, padWifiIova, padWifiArenaSize, read);
    s.bank = plan.bank; s.slot = plan.slot;
    if (plan.error || plan.bank == 4 || smmu + (plan.pages + plan.bank) * 4096 == gHost.cb) return false;

    const IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
                                 static_cast<IOOptionBits>(kIOMemoryMapperNone);
    OSSharedPtr<IOBufferMemoryDescriptor> tables(IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, options, tableBytes, 16384), OSNoRetain);
    OSSharedPtr<IOBufferMemoryDescriptor> arena(IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, options | kIOMapWriteCombineCache, padWifiArenaSize, 16384), OSNoRetain);
    s.step = 15;
    if (!tables || !arena || !tables->getBytesNoCopy() || !arena->getBytesNoCopy()) return false;
    auto pa = [](IOBufferMemoryDescriptor *memory, unsigned offset, IOByteCount &length) {
        return memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
    };
    auto *words = static_cast<uint64_t *>(tables->getBytesNoCopy());
    bzero(words, tableBytes);
    uint64_t root = 0;
    for (unsigned i = 0; i < 2 + leaves; ++i) {
        IOByteCount length = 0;
        uint64_t phys = pa(tables.get(), i * 4096, length);
        if (!phys || phys >= 1ull << 36 || (phys & 4095) || length < 4096) return false;
        if (!i) root = phys;
        else if (i == 1) words[padWifiIova >> 30] = phys | 3;
        else words[512 + ((padWifiIova >> 21) & 511) + i - 2] = phys | 3;
    }
    for (unsigned at = 0; at < padWifiArenaSize;) {
        IOByteCount length = 0;
        uint64_t phys = pa(arena.get(), at, length);
        if (!phys || phys >= 1ull << 36 || (phys & 4095) || !length || (length & 4095) ||
            length > padWifiArenaSize - at || length > (1ull << 36) - phys) return false;
        for (unsigned j = 0; j < length; j += 4096) {
            words[1024 + ((at + j) >> 12)] = (phys + j) | (3ull << 53) | (1u << 10) | (1u << 6) | 3;
        }
        at += length;
    }
    bzero(arena->getBytesNoCopy(), padWifiArenaSize);
    dpuClean(words, tableBytes);
    s.step = 16;
    if (configureUfsSmmu(plan, 0x1401, read, write)) return false;
    const uintptr_t cb = smmu + (plan.pages + plan.bank) * 4096;
    const uint32_t ps = (read(0x28) >> 4) & 15;
    if (ps > 5 || (read32(cb, 0x58) & kDpuFaults)) return false;
    write32(cb, 0x10, ps | (7u << 15));
    write32(cb, 0x20, uint32_t(root)); write32(cb, 0x24, uint32_t(root >> 32));
    write32(cb, 0x30, 32u | (1u << 23)); write32(cb, 0x38, 0x44);
    __asm__ volatile("dsb sy" ::: "memory");
    if (read32(cb, 0x20) != uint32_t(root) || read32(cb, 0x24) != uint32_t(root >> 32) ||
        read32(cb, 0x30) != (32u | (1u << 23)) || !dpuTlbFlush(cb)) return false;
    // A context may retain its table root once enabled. Keep both allocations
    // for this boot even if a later readback refuses to start the endpoint.
    tables->retain(); arena->retain();
    write32(cb, 0, 0x61);
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    if ((read32(cb, 0) & 0x61) != 0x61 || read32(cb, 0x58) & kDpuFaults) return false;
    s.step = 17;
    // Qualcomm PARF BDF-to-SID table. CRC-8/ATM over the two PCI requester
    // bytes selects the entry. Root 00:00.0 has offset zero; 01:00.0 is +1.
    uint8_t hash = 0;
    for (unsigned byte = 0; byte < 2; ++byte) {
        hash ^= byte == 0 ? 1u : 0u;
        for (unsigned bit = 0; bit < 8; ++bit) hash = (hash << 1) ^ ((hash & 0x80) ? 7 : 0);
    }
    const unsigned entry = 0x2000 + 4u * hash;
    constexpr uint32_t sid = (0x100u << 16) | (1u << 8);
    // PCIe0's FDT lists only this root and the radio. The vendor RC driver
    // initializes its whole private hash table on each cold enumeration.
    padWifiBits(parf, 0x2c00, 1, 0);
    for (unsigned i = 0; i < 256; ++i) write32(parf, 0x2000 + 4 * i, 0);
    __asm__ volatile("dsb sy" ::: "memory");
    write32(parf, entry, sid);
    __asm__ volatile("dsb sy" ::: "memory");
    s.sidRoot = read32(parf, 0x2000); s.sidRadio = read32(parf, entry);
    s.sidConfig = read32(parf, 0x2c00);
    if (s.sidRoot || s.sidRadio != sid || (s.sidConfig & 1)) return false;
    gExtraSmmu = smmu; gExtraCb = cb; gExtraBank = plan.bank;
    native_ufs_extra_va = static_cast<uint8_t *>(arena->getBytesNoCopy());
    native_ufs_extra_iova = padWifiIova; native_ufs_extra_bytes = padWifiArenaSize;
    native_ufs_extra_uncached = 1;
    native_ufs_extra_stream = 0x80000000u | plan.slot | (plan.bank << 16);
    s.step = 18;
    return true;
}
