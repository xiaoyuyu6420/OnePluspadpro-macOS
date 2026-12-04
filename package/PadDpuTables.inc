// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stage-1 tables for the inherited display domain. Keep the firmware splash
// reservation identity-mapped alongside the compositor's four 32 MiB slots.
constexpr uint32_t splash = 0xd5100000, splashEnd = 0xd7c00000;
constexpr uint32_t large = 1u << 21, splashAligned = splash & ~(large - 1);
constexpr unsigned splashBlocks = (splashEnd - splashAligned + large - 1) / large;
constexpr unsigned splashL2 = 2 + kDpuSlots * kDpuSlotTables;
constexpr size_t bytes = (splashL2 + 1 + splashBlocks) * 4096;
const uint32_t groups = read32(smmu, 0x20) & 255, id1 = read32(smmu, 0x24);
const uint32_t id2 = read32(smmu, 0x28), outputSize = (id2 >> 4) & 15;
if (!groups || groups > 128 || (id1 & (1u << 31)) || bank != 4 || outputSize > 5 ||
    !(id2 & (1u << 12)) || read32(smmu, 0x810) != 0x80021c00 ||
    read32(smmu, 0xc10) != bank || !(read32(smmu, 0x1800 + bank * 4) & 1) ||
    oldSctlr != 0xe0 || (read32(cb, 0x58) & kDpuFaults) || (read32(cb, 0x7f4) & 1)) {
    native_ufs_dpu_state = 0xdead0010; return;
}
for (unsigned i = 0; i < groups; ++i) {
    if (i == 4) continue;
    const uint32_t smr = read32(smmu, 0x800 + i * 4), route = read32(smmu, 0xc00 + i * 4);
    if (!(smr & (1u << 31))) continue;
    const uint32_t compare = ~(smr >> 16) & 0x7fff;
    if (((route & 0x300ff) == bank) || !((smr ^ 0x1c00) & compare) || !((smr ^ 0x1c02) & compare)) {
        native_ufs_dpu_state = 0xdead0011; return;
    }
}
IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone),
    bytes, 16384);
if (!tables) { native_ufs_dpu_state = 0xdead0002; return; }
uint64_t *l1 = static_cast<uint64_t *>(tables->getBytesNoCopy());
const uint64_t physicalLimit = 1ull << (outputSize == 0 ? 32 : 36);
auto page = [&](unsigned index) -> uint64_t {
    IOByteCount length = 0;
    const uint64_t pa = tables->getPhysicalSegment(index * 4096, &length, kIOMemoryMapperNone);
    return length >= 4096 && !(pa & 4095) && pa < physicalLimit ? pa : 0;
};
bool valid = l1 != nullptr;
for (unsigned i = 0; valid && i < bytes / 4096; ++i) valid = page(i) != 0;
gDpuLock = valid ? IOLockAlloc() : nullptr;
if (!gDpuLock) { tables->release(); native_ufs_dpu_state = 0xdead0012; return; }
bzero(l1, bytes);
const uint64_t pa = page(0);
l1[kDpuWindow >> 30] = page(1) | 3;
for (unsigned i = 0; i < kDpuSlots * kDpuSlotTables; ++i)
    l1[512 + ((kDpuWindow >> 21) & 511) + i] = page(2 + i) | 3;
l1[splash >> 30] = page(splashL2) | 3;
uint64_t *identity = l1 + 512 * splashL2;
for (unsigned i = 0; i < splashBlocks; ++i) {
    const unsigned index = splashL2 + 1 + i;
    identity[((splashAligned >> 21) & 511) + i] = page(index) | 3;
    for (unsigned j = 0; j < 512; ++j) {
        const uint64_t phys = splashAligned + uint64_t(i) * large + j * 4096;
        if (phys >= splash && phys < splashEnd)
            l1[index * 512 + j] = phys | (3ull << 53) | (1u << 10) | (3u << 6) | 3;
    }
}
