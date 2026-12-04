"""Compose the shared Adreno BO implementation for OPD2404 CPU page ownership."""


def native_bo_sources(adreno, compile_view):
    header = ('#include "PadA750NativePage.h"\n'
              '#define NativeAdrenoQueryCpu4K NativeAdrenoQueryCpu16K\n')
    cpu = compile_view(adreno / "NativeAdrenoCpu.cpp", {
        "IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)":
            '#include "PadA750CacheRanges.inc"\n'
            "IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)",
        "bool native=PAGE_SIZE==4096 && out->kernel_page_bytes==4096 && out->kernel_map_page_bytes==4096 &&":
            "const bool native = PAGE_SIZE == kPadGpuCpuPageBytes && out->kernel_page_bytes == kPadGpuCpuPageBytes &&\n"
            "        out->kernel_map_page_bytes == kPadGpuCpuPageBytes &&",
        "((out->tcr>>14)&3)==0 && ((out->tcr>>30)&3)==2 &&":
            "((out->tcr >> 14) & 3) == 2 && ((out->tcr >> 30) & 3) == 1 &&",
        "(out->ttbr1&UINT64_C(0x0000fffffffff000))":
            "(out->ttbr1 & UINT64_C(0x0000ffffffffc000))",
        "pmap_cache_attributes((ppnum_t)(page>>12))":
            "pmap_cache_attributes(static_cast<ppnum_t>(page >> kPadGpuCpuPageShift))",
        "offset<spans[i].bytes;offset+=4096)\n            pmap_set_cache_attributes((ppnum_t)((spans[i].physical+offset)>>12),":
            "offset < spans[i].bytes; offset += kPadGpuCpuPageBytes)\n"
            "            pmap_set_cache_attributes(static_cast<ppnum_t>((spans[i].physical + offset) >> kPadGpuCpuPageShift),",
        "pages+=span.bytes/4096;":
            "pages += padGpuBackingBytes(span.bytes) / kPadGpuCpuPageBytes;",
        "for(uint64_t offset=0;offset<span.bytes;offset+=4096) {\n            const ppnum_t pn=(ppnum_t)((span.physical+offset)>>12);":
            "for (uint64_t offset = 0; offset < span.bytes; offset += kPadGpuCpuPageBytes) {\n"
            "            const auto pn = static_cast<ppnum_t>((span.physical + offset) >> kPadGpuCpuPageShift);",
        # Only owned BOs use these operations. The last partial GPU span
        # still has a whole, exclusively allocated CPU page backing it.
        "((span.physical|span.bytes)&4095) || span.physical>UINT64_MAX-span.bytes ||\n            !kernelPage(span.physical)":
            ("(span.physical & kPadGpuCpuPageMask) || (span.bytes & 4095) || !padGpuBackingBytes(span.bytes) ||\n"
             "            span.physical > UINT64_MAX - padGpuBackingBytes(span.bytes) || !kernelPage(span.physical)", 2),
    }, header)

    memory_source = (adreno / "NativeAdrenoMemory.cpp").read_text()
    owned_start = memory_source.index("    span_capacity_=bytes/4096;", memory_source.index("NativeAdrenoMemory::takeSegments("))
    owned_end = memory_source.index("    return kIOReturnSuccess;", owned_start) + len("    return kIOReturnSuccess;")
    import_start = memory_source.index("    span_capacity_=bytes/4096;", memory_source.index("NativeAdrenoMemory::importTask("))
    import_end = memory_source.index("    native_adreno_import_stage=19;", import_start)
    cache_start = memory_source.index("IOReturn NativeAdrenoMemory::maintainImported(")
    cache_end = memory_source.index("\n}", cache_start) + len("\n}")
    memory = compile_view(adreno / "NativeAdrenoMemory.cpp", {
        memory_source[cache_start:cache_end]:
            "IOReturn NativeAdrenoMemory::maintainImported(size_t offset, size_t bytes, NativeAdrenoCacheOperation op)\n"
            "{\n    return padMaintainGpuRanges(spans_, span_count_, offset, bytes, op, false);\n}",
        "if(imported_) {NativeAdrenoNotePhase(phase,bytes);return maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);}":
            """if (imported_) {
        NativeAdrenoNotePhase(phase, bytes);
        return padMaintainGpuRanges(spans_, span_count_, offset, bytes,
            writes ? NativeAdrenoCleanInvalidate : NativeAdrenoClean, !writes && phase == NativeAdrenoPhaseSubmit);
    }""",
        "/* The descriptor's pages as spans": '#include "PadA750Segments.inc"\n'
            "IOReturn padMaintainGpuRanges(const NativeAdrenoPhysicalSpan *, size_t, size_t, size_t, NativeAdrenoCacheOperation, bool);\n"
            "/* The descriptor's pages as spans",
        memory_source[owned_start:owned_end]:
            "    return padCollectGpuRuns(descriptor, bytes, limit, false, contiguous, spans_, span_count_, span_capacity_);",
        memory_source[import_start:import_end]:
            "    status = padCollectGpuRuns(imported_, bytes, limit, true, false, spans_, span_count_, span_capacity_);\n"
            "    if (status != kIOReturnSuccess) goto failed;\n",
        "const uint64_t kOwnedLowPages=UINT64_C(1)<<20;":
            "const uint64_t kOwnedLowPages = UINT64_C(1) << (32 - kPadGpuCpuPageShift);",
        "gPhysSize/4096": ("gPhysSize / kPadGpuCpuPageBytes", 2),
        "*at=(page-gPhysBase)/4096;": "*at = (page - gPhysBase) / kPadGpuCpuPageBytes;",
        "+page/4096;": "+ page / kPadGpuCpuPageBytes;",
        "for(uint64_t page=spans[i].physical;page<spans[i].physical+spans[i].bytes;page+=4096)":
            ("for (uint64_t page = spans[i].physical & ~kPadGpuCpuPageMask;\n"
             "            page < spans[i].physical + spans[i].bytes; page += kPadGpuCpuPageBytes)", 2),
        "descriptor_=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,options,bytes,(limit-1)&~UINT64_C(4095));":
            "const size_t backing = padGpuBackingBytes(bytes);\n"
            "    if (!backing) return kIOReturnBadArgument;\n"
            "    descriptor_ = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, backing,\n"
            "        (limit - 1) & ~kPadGpuCpuPageMask);",
        "if(!mapping_ || ((uintptr_t)mapping_&4095) || bytes>UINTPTR_MAX-(uintptr_t)mapping_ ||\n        descriptor_->getLength()!=bytes)":
            "if (!mapping_ || (reinterpret_cast<uintptr_t>(mapping_) & kPadGpuCpuPageMask) ||\n"
            "        backing > UINTPTR_MAX - reinterpret_cast<uintptr_t>(mapping_) || descriptor_->getLength() != backing)",
        "    bzero(mapping_,bytes);\n    status=NativeAdrenoMaintainOwnedPages(mapping_,bytes,NativeAdrenoClean);":
            "    bzero(mapping_, backing);\n    status = NativeAdrenoMaintainOwnedPages(mapping_, backing, NativeAdrenoClean);",
        "    if(write_combined)options|=kIOMapWriteCombineCache;\n":
            "    if(write_combined)options|=kIOMapWriteCombineCache;\n"
            "    const size_t backing = padGpuBackingBytes(bytes);\n    if (!backing) return nullptr;\n",
        "kIOMemoryPhysicallyContiguous),bytes,UINT64_C(0xfffffffff000));":
            "kIOMemoryPhysicallyContiguous), backing, ((UINT64_C(1) << 36) - 1) & ~kPadGpuCpuPageMask);",
        "IOBufferMemoryDescriptor::inTaskWithOptions(nullptr,options,bytes,4096)":
            "IOBufferMemoryDescriptor::inTaskWithOptions(nullptr, options, backing, kPadGpuCpuPageBytes)",
        "descriptor->getLength()!=bytes": "descriptor->getLength() != padGpuBackingBytes(bytes)",
        "descriptor_->getLength()==bytes?takeSegments":
            "descriptor_->getLength() == padGpuBackingBytes(bytes) ? takeSegments",
        "(ppnum_t)(spans_[i].physical>>12)":
            "static_cast<ppnum_t>(spans_[i].physical >> kPadGpuCpuPageShift)",
    }, header)
    return [cpu, memory, adreno / "NativeAdrenoPool.cpp"]
