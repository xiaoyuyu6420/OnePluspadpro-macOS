// SPDX-License-Identifier: BSD-2-Clause-Patent
// The stock non-secure SDE client is SID 0x1c00 with mask 2. Observe its
// inherited domain before implementing the GopFramebuffer direct-slot mapper.
struct PadDpuHandoff {
    uint32_t count[2], slot[2], match[2], route[2], control, translation;
};
static PadDpuHandoff padDpuHandoff;
static unsigned padDpuHandoffStage;

static void padObserveDpuHandoff()
{
    PadDpuHandoff seen{};
    auto global = padMapA750Mmio(0x15000000, 0x1000);
    if (!global) return;
    const auto base = global->getVirtualAddress();
    const uint32_t scr = read32(base, 0), id0 = read32(base, 0x20), id1 = read32(base, 0x24);
    const unsigned groups = id0 & 255;
    // The inherited Linux-compatible SMMU uses legacy SMR_VALID.
    if ((scr & 9) || id0 == UINT32_MAX || id1 == UINT32_MAX || !(id0 & (1u << 27)) ||
        !groups || groups > 128) return;
    for (unsigned slot = 0; slot < groups; ++slot) {
        const uint32_t match = read32(base, 0x800 + 4 * slot);
        if (match == UINT32_MAX) return;
        if (!(match & (1u << 31))) continue;
        const unsigned mask = (match >> 16) & 0x7fff;
        for (unsigned i = 0; i < 2; ++i) {
            const unsigned sid = 0x1c00 | (i << 1);
            if ((match ^ sid) & ~mask & 0xffff) continue;
            if (++seen.count[i] != 1) continue;
            seen.slot[i] = slot;
            seen.match[i] = match;
            seen.route[i] = read32(base, 0xc00 + 4 * slot);
            if (seen.route[i] == UINT32_MAX) return;
        }
    }
    unsigned stage = 1;
    if (seen.count[0] == 1 && seen.count[1] == 1 && seen.slot[0] == seen.slot[1] &&
        seen.match[0] == 0x80021c00 && !(seen.route[0] & (3u << 16))) {
        const unsigned bank = seen.route[0] & 255;
        const unsigned stride = id1 & (1u << 31) ? 65536 : 4096;
        const unsigned globalPages = 1u << (((id1 >> 28) & 7) + 1);
        // The FDT's first SMMU resource spans 1 MiB, with banks in its upper half.
        if (globalPages * stride == 0x80000 && bank < (id1 & 255) && bank < globalPages) {
            auto context = padMapA750Mmio(0x15080000 + bank * stride, 0x1000);
            if (context) {
                seen.control = read32(context->getVirtualAddress(), 0);
                seen.translation = read32(context->getVirtualAddress(), 0x30);
                if (seen.control != UINT32_MAX && seen.translation != UINT32_MAX) stage = 2;
            }
        }
    }
    // Single observation on the panel thread, consumed by the trace writer.
    padDpuHandoff = seen;
    __atomic_store_n(&padDpuHandoffStage, stage, __ATOMIC_RELEASE);
}

static unsigned padDpuHandoffReport(char *text, size_t capacity)
{
    const auto &s = padDpuHandoff;
    const unsigned stage = __atomic_load_n(&padDpuHandoffStage, __ATOMIC_ACQUIRE);
    if (!stage) return 0;
    const int size = snprintf(text, capacity,
        "OPD2404 DPU domain: stage=%u hits=%u,%u slots=%u,%u smr=%08x,%08x route=%08x,%08x control=%08x tcr=%08x table=%08x fsr=%08x far=%08x:%08x\n",
        stage, s.count[0], s.count[1], s.slot[0], s.slot[1], s.match[0], s.match[1],
        s.route[0], s.route[1], s.control, s.translation, native_ufs_dpu_state,
        native_ufs_dpu_check[3], native_ufs_dpu_check[5], native_ufs_dpu_check[4]);
    return size > 0 && static_cast<size_t>(size) < capacity ? static_cast<unsigned>(size) : 0;
}
