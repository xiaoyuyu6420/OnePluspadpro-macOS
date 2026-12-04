// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

// CPU backing and pmap indices use native pages. NativeAdreno's SMMU range
// and user ABI continue to enumerate 4 KiB GPU pages.
static constexpr unsigned kPadGpuCpuPageShift = 14;
static constexpr size_t kPadGpuCpuPageBytes = size_t{1} << kPadGpuCpuPageShift;
static constexpr size_t kPadGpuCpuPageMask = kPadGpuCpuPageBytes - 1;
class NativeAdrenoMemory;
bool padGpuSnoopsReadImport(const NativeAdrenoMemory *, unsigned permissions);
extern "C" uint64_t opd2404_snooped_imports[3];
extern "C" uint64_t opd2404_read_clean_bytes[2];
extern "C" void opd2404_note_gpu_cleaned_import(uint64_t physical, size_t bytes);
extern "C" bool opd2404_consume_gpu_cleaned_import(uint64_t physical, size_t bytes);

static constexpr size_t padGpuBackingBytes(size_t bytes)
{
    return bytes > SIZE_MAX - kPadGpuCpuPageMask ? 0 : (bytes + kPadGpuCpuPageMask) & ~kPadGpuCpuPageMask;
}
