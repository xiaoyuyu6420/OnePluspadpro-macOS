// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include "PadIrisInputs.h"
#include "PadIrisHfi.h"
#include "PadIrisDma.h"
#include "PadPlatformLock.h"
#include "Sm8550AppsSmmu.h"
#include "ArmSmmu4KMmio.h"

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" int armcpu_spi_mask(uint32_t, bool);
namespace {
constexpr uint64_t kPage = 4096;
constexpr unsigned kTablePages = 16;
struct Domain {
    IOBufferMemoryDescriptor *region, *tables;
    ArmSmmu4KConfig config;
    ArmSmmu4KResult layout;
    ArmSmmu4KContextConfig context;
    sm8550_apps_smmu_domain selection;
    PadIrisHfi hfi;
    ArmSmmu4KMmio regs;
    ArmSmmu4KIo io;
    uint32_t faultIRQ;
    volatile uint32_t fault;
    bool retain;
    uint16_t sid;
    uint32_t start, bytes;
};
Domain command, pixels;
struct DevicePage { unsigned iova, physical; };
constexpr DevicePage devices[] = {{PadIrisTimer, 0x17421000}, {PadIrisFence, 0x00508000}, {PadIrisAon, 0x0aae0000}};

uint32_t rd(void *ptr, uint32_t offset)
{
    return *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(ptr) + offset);
}
void wr(void *ptr, uint32_t offset, uint32_t word)
{
    *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(ptr) + offset) = word;
    __asm__ volatile("dsb sy" ::: "memory");
}
IOBufferMemoryDescriptor *wired(size_t bytes, bool contiguous, unsigned bits)
{
    IOOptionBits flags = kIODirectionInOut;
    if (contiguous) flags |= kIOMemoryPhysicallyContiguous;
    auto *memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, flags, bytes,
        ((UINT64_C(1) << bits) - 1) & ~(kPage - 1));
    if (!memory) return nullptr;
    if (memory->prepare() != kIOReturnSuccess) { memory->release(); return nullptr; }
    bzero(memory->getBytesNoCopy(), bytes);
    return memory;
}
void release(IOBufferMemoryDescriptor *&memory)
{
    if (!memory) return;
    memory->complete();
    memory->release();
    memory = nullptr;
}
// MAIR0 in the native kit is 0x0000ff44. AttrIndx 2 is Device-nGnRnE.
// Only the three aligned device pages in the vendor table get that attribute.
bool deviceLeaf(Domain &dom, uint64_t *table, const DevicePage &page)
{
    uint64_t phys = dom.config.table_physical;
    const uint64_t root = phys;
    for (unsigned shift = 30; shift >= 12; shift -= 9) {
        auto &entry = table[(phys - root) / sizeof(*table) + ((page.iova >> shift) & 511)];
        if ((entry & 3) != 3) return false;
        phys = entry & UINT64_C(0x0000fffffffff000);
        if (shift == 12) {
            if (phys != page.physical || (entry & 0x1c)) return false;
            entry |= 2u << 2;
            return true;
        }
        if (phys < root || phys - root >= dom.layout.table_pages * kPage) return false;
    }
    return false;
}
void clean(const void *ptr, size_t size)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15);
    uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + size;
    for (uintptr_t v = reinterpret_cast<uintptr_t>(ptr) & ~(line - 1); v < end; v += line)
        __asm__ volatile("dc cvac, %0" :: "r"(v) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

int buildTables(Domain &dom, unsigned bits, PadIrisDmaStatus &s)
{
    dom.region = wired(dom.bytes, false, bits);
    dom.tables = wired(kTablePages * kPage, true, bits);
    if (!dom.region || !dom.tables) return ENOMEM;
    IOByteCount segment = 0;
    auto root = dom.tables->getPhysicalSegment(0, &segment, kIOMemoryMapperNone);
    if (!root || (root & (kPage - 1)) || segment < kTablePages * kPage) return EFAULT;
    const size_t kMaxRanges = dom.bytes / kPage + 3;
    dom.config = {32, bits, root, kMaxRanges};
    auto *ranges = IONewData(ArmSmmu4KRange, kMaxRanges);
    if (!ranges) return ENOMEM;
    int error = 0;
    unsigned count = 0;
    for (size_t offset = 0; offset < dom.bytes;) {
        uint64_t at = dom.region->getPhysicalSegment(offset, &segment, kIOMemoryMapperNone);
        size_t bytes = segment < dom.bytes - offset ? segment : dom.bytes - offset;
        if (!at || !bytes || ((at | bytes) & (kPage - 1))) {error = EFAULT; break;}
        ranges[count++] = {dom.start + offset, at, bytes, ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};
        offset += bytes;
    }
    if (dom.sid == PAD_IRIS_COMMAND_SID) for (const auto &page : devices)
        ranges[count++] = {page.iova, page.physical, kPage, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    auto *table = static_cast<uint64_t *>(dom.tables->getBytesNoCopy());
    if (!error) {
        s.detail = ArmSmmu4KBuild(&dom.config, ranges, count, table, kTablePages, &dom.layout);
        if (s.detail || dom.layout.start_level != 1 || dom.layout.mair != 0xff44) error = EINVAL;
    }
    IODeleteData(ranges, ArmSmmu4KRange, kMaxRanges);
    if (error) return error;
    auto *memory = static_cast<uint8_t *>(dom.region->getBytesNoCopy());
    if (dom.sid == PAD_IRIS_COMMAND_SID) {
        for (const auto &page : devices) if (!deviceLeaf(dom, table, page)) return EINVAL;
        if (pad_iris_hfi_prepare(&dom.hfi, memory, dom.start)) return EINVAL;
    }
    clean(memory, dom.bytes);
    clean(table, dom.layout.table_pages * kPage);
    s.tablePages = dom.layout.table_pages;
    s.dmaPages = dom.layout.leaf_pages;
    return 0;
}

void faultInterrupt(void *context)
{
    auto &dom = *static_cast<Domain *>(context);
    const unsigned offset = (dom.selection.pages + dom.selection.bank) * 4096;
    const uint32_t fsr = rd((void *)dom.regs.mapping, offset + 0x58);
    __atomic_store_n(&dom.fault, fsr, __ATOMIC_RELEASE);
    armcpu_spi_mask(dom.faultIRQ, true);
}

int install(Domain &dom, void *base, PadIrisDmaStatus &s)
{
    constexpr unsigned interrupts[] = PAD_IRIS_CB_INTIDS;
    const auto &selection = dom.selection;
    if (selection.bank >= sizeof(interrupts) / sizeof(*interrupts) || selection.bank == 4 || selection.slots[0] == 4)
        return EBUSY;
    dom.regs = {static_cast<volatile unsigned char *>(base), SM8550_APPS_SMMU_SIZE};
    if (ArmSmmu4KBindMmio(&dom.regs, &dom.io) || rd(base, 0x48)) return EBUSY;
    dom.faultIRQ = interrupts[selection.bank];
    if (armcpu_spi_attach(dom.faultIRQ, false, faultInterrupt, &dom, nullptr, nullptr)) return EBUSY;
    dom.context.lower = &dom.config;
    dom.context.lower_tables = &dom.layout;
    dom.context.asid = selection.asid;
    dom.context.continue_after_fault = 1;
    ArmSmmu4KProgramResult result{};
    s.step = 5;
    s.detail = ArmSmmu4KProgramDisabledContext(&dom.io, selection.bank, &dom.context, 1000, &result);
    dom.retain = result.must_retain_tables;
    if (s.detail) {
        armcpu_spi_mask(dom.faultIRQ, true);
        return EIO;
    }
    // UFS and the display completed their handoff before the Data addon. PCIe
    // chooses its high bank/slot separately. Revalidate the chosen slot and
    // all other stream matches immediately before making this one visible.
    s.step = 6;
    const unsigned slot = selection.slots[0];
    for (unsigned i = 0; i < (s.id0 & 255); ++i) {
        uint32_t entry = rd(base, 0x800 + 4*i);
        if (!(entry >> 31)) continue;
        uint32_t route = rd(base, 0xc00 + 4*i);
        if (i == slot || !((entry ^ dom.sid) & ~(entry >> 16) & 0x7fff) ||
            ((route & 0x300ff) == selection.bank)) return EBUSY;
    }
    const sm8550_apps_smmu_io ops = {base, rd, wr};
    s.detail = sm8550_apps_smmu_route(&ops, &dom.selection);
    if (s.detail) return EIO;
    s.step = 7;
    s.detail = ArmSmmu4KObserveOwnedContext(&dom.io, selection.bank, &dom.context, &result);
    return s.detail ? EIO : 0;
}
int prepare(Domain &dom, uint16_t sid, uint32_t start, uint32_t bytes, uintptr_t smmu, PadIrisDmaStatus &s)
{
    if (dom.region || dom.tables) return EBUSY;
    dom.sid = sid;
    dom.start = start;
    dom.bytes = bytes;
    s.step = 1;
    void *base = reinterpret_cast<void *>(smmu);
    s.id0 = rd(base, 0x20); s.id1 = rd(base, 0x24); s.id2 = rd(base, 0x28); s.control = rd(base, 0);
    constexpr unsigned widths[] = {32, 36, 40, 42, 44, 48};
    unsigned oas = (s.id2 >> 4) & 15;
    if (oas >= sizeof(widths) / sizeof(widths[0]) || !(s.id2 & (1u << 12))) return ENOTSUP;
    s.step = 2;
    const unsigned bits = widths[oas];
    int error = buildTables(dom, bits, s);
    if (!error) {
        PadPlatformGuard guard(PadPlatformResource::AppsSmmu);
        if (!guard) { release(dom.region); release(dom.tables); return ENOMEM; }
        const sm8550_apps_smmu_io io = {base, rd, wr};
        s.step = 3;
        s.detail = sm8550_apps_smmu_pick(&io, &sid, 1, &dom.selection);
        if (s.detail) error = -s.detail;
        else {
            s.commandBank = dom.selection.bank; s.commandSlot = dom.selection.slots[0];
            s.asid = dom.selection.asid;
            s.step = 4;
            error = install(dom, base, s);
        }
    }
    if (!dom.retain) {
        release(dom.region);
        release(dom.tables);
    }
    return error;
}
}
int padIrisPrepareCommandDomain(uintptr_t smmu, PadIrisDmaStatus &s)
{
    return prepare(command, PAD_IRIS_COMMAND_SID, PAD_IRIS_COMMAND_IOVA, PadIrisSharedBytes, smmu, s);
}
int padIrisPreparePixelDomain(uintptr_t smmu, uint32_t bytes, PadIrisDmaStatus &s)
{
    if (!bytes || bytes > PAD_IRIS_PIXEL_BYTES || (bytes & 4095)) return EINVAL;
    return prepare(pixels, PAD_IRIS_PIXEL_SID, PAD_IRIS_PIXEL_IOVA, bytes, smmu, s);
}
PadIrisHfi *padIrisCommandQueues()
{
    return command.retain && command.selection.routed && !__atomic_load_n(&command.fault, __ATOMIC_ACQUIRE)
        ? &command.hfi : nullptr;
}
