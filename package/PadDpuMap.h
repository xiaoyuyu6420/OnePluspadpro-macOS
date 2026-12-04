// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

enum PadDpuMapResult : uint32_t {
    PadDpuMapOk = 0,
    PadDpuMapUntouched = 1,
    PadDpuMapRolledBack = 2,
    PadDpuMapUnknown = 3,
};

// The slot must be off scanout. Supply a stable array of wired 4 KiB pages
// and an IOVA output to map an empty slot, or (nullptr, 0) to unmap.
// For a failed map, Untouched and RolledBack leave the candidate unmapped.
// For an unmap, only Ok permits releasing the previously wired pages.
// Unknown requires retaining the affected pages for the rest of this boot.
extern "C" PadDpuMapResult opd2404_dpu_map_slot(unsigned slot, const uint64_t *pages,
    unsigned count, uint32_t *iova);

// Software admission snapshot. The mapper rechecks under the domain lock.
extern "C" bool opd2404_dpu_domain_ready();

// After logical blanking and clock qualification on the display work loop,
// check the retained SMMU context bank before using its slots. Failure blocks
// future mappings for this boot and keeps the tables and leases in place.
extern "C" bool opd2404_dpu_domain_revalidate();

// Blocks all further slot writes without changing any device state.
extern "C" void opd2404_dpu_domain_quarantine();
