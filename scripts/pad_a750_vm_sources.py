"""Select OPD2404 GPU context and native CPU backing for existing client VMs."""


def native_vm_sources(adreno, compile_view):
    page_header = '#include "PadA750NativePage.h"\n'
    smmu_memory = compile_view(adreno / "NativeAdrenoSmmuMemory.cpp", {
        "4096,(self->limit_-1)&~UINT64_C(4095));":
            "kPadGpuCpuPageBytes, (self->limit_ - 1) & ~kPadGpuCpuPageMask);",
        "if(!at || (at&4095) || at>=self->limit_ || length<4096 || !virt || ((uintptr_t)virt&4095) || findPage(self,at))":
            "if (!at || (at & kPadGpuCpuPageMask) || at >= self->limit_ || length < kPadGpuCpuPageBytes ||\n"
            "        !virt || (reinterpret_cast<uintptr_t>(virt) & kPadGpuCpuPageMask) || findPage(self, at))",
        "    memset(virt,0,4096);": "    memset(virt, 0, kPadGpuCpuPageBytes);",
        "lowerBound(physical>4095?physical-4095:0)":
            "lowerBound(physical > kPadGpuCpuPageMask ? physical - kPadGpuCpuPageMask : 0)",
    }, page_header)
    context = compile_view(adreno / "NativeAdrenoGpuContext.cpp", {
        "#include \"AdrenoPM4.h\"":
            '#include "AdrenoPM4.h"\n\n'
            "static constexpr unsigned kPadGpuKernelBufferCount = 5;",
        "static const size_t kBytes[GpuBufferCount]={GpuSqeBytes,GpuRingBytes,GpuPageBytes,GpuPageBytes,GpuPageBytes,\n"
        "    GpuPreemptRecordBytes,GpuPreemptRecordBytes,GpuPageBytes,GpuPageBytes,GpuRingBytes,GpuPageBytes};":
            "static const size_t kBytes[kPadGpuKernelBufferCount] =\n"
            "    {0x15000, GpuRingBytes, GpuPageBytes, GpuPageBytes, GpuPageBytes};",
        "input_bits_=NativeAdrenoSmmuInputBits(report->id2);":
            "input_bits_ = NativeAdrenoSmmuInputBits(report->id2);\n"
            "        if (input_bits_ > 39) input_bits_ = 39;",
        "unsigned i=0;!status && i<GpuBufferCount;++i":
            ("unsigned i = 0; !status && i < kPadGpuKernelBufferCount; ++i", 3),
        "if(!status)status=buffers_[i].declareSynchronized();":
            "if (!status) status = buffers_[i].declareSynchronized();\n"
            "        if (!status && i) status = buffers_[i].makeWriteCombined();",
        "        report->image=p->readback;":
            "        report->image = p->readback;\n"
            "        if (!status) {\n"
            "            constexpr uint32_t kStockActlr = 0x32b;\n"
            "            const size_t offset = p->context_offset + 4;\n"
            "            uint32_t actual = 0;\n"
            "            ArmSmmu4KProgramResult invalidated{};\n"
            "            if (io->write32(io->cookie, offset, kStockActlr) || io->barrier(io->cookie) ||\n"
            "                io->read32(io->cookie, offset, &actual) || actual != kStockActlr ||\n"
            "                ArmSmmu4KInvalidateAllOwnedContext(io, bank, smmu_.configHandle(), 1000, &invalidated))\n"
            "                status = kIOReturnIOError;\n"
            "        }",
        "for(unsigned i=0;i<GpuBufferCount;++i) {":
            "for (unsigned i = 0; i < kPadGpuKernelBufferCount; ++i) {",
    }, "")
    vm_src = adreno / "NativeAdrenoVm.cpp"
    vm_text = vm_src.read_text()
    submit = "if (padPublishMapping(m.memory, m.kind, distrust_write_combined_)) return fail(ArmSmmu4KIoError);"
    acquire = "if (padAcquireMapping(m.memory)) return fail(ArmSmmu4KIoError);"
    acquire_orig = "if(m.memory->acquireDeviceWrites(0,m.memory->bytes(),NativeAdrenoPhaseComplete))return fail(ArmSmmu4KIoError);"
    acquire_count = vm_text.count(acquire_orig)
    if acquire_count not in (2, 3):
        raise SystemExit(f"Review acquireDeviceWrites count in NativeAdrenoVm.cpp: {acquire_count}")
    vm_edits = {
        "static unsigned kindOf(const NativeAdrenoMemory *memory,unsigned permissions)":
            """static IOReturn padPublishMapping(NativeAdrenoMemory *memory, unsigned kind, bool distrust)
{
    const bool readImport = kind == NativeAdrenoKindImportRead;
    // SMMU permissions rule out GPU writes through a read-only mapping.
    const IOReturn status = memory->publishForDevice(0, memory->bytes(), !readImport, distrust, NativeAdrenoPhaseSubmit);
    if (!status && readImport)
        __atomic_fetch_add(&opd2404_read_clean_bytes[memory->readOnly() ? 0 : 1], memory->bytes(), __ATOMIC_RELAXED);
    return status;
}
static IOReturn padAcquireMapping(NativeAdrenoMemory *memory)
{
    const IOReturn status = memory->acquireDeviceWrites(0, memory->bytes(), NativeAdrenoPhaseComplete);
    if (!status && memory->imported() && memory->spanCount() && memory->spans()[0].physical)
        opd2404_note_gpu_cleaned_import(memory->spans()[0].physical, memory->bytes());
    return status;
}
static unsigned kindOf(const NativeAdrenoMemory *memory,unsigned permissions)""",
        "static bool coherentMapping(unsigned writeback) {return writeback && native_adreno_io_coherent;}":
            """static bool coherentMapping(const NativeAdrenoMemory *memory, unsigned writeback, unsigned shareability, unsigned permissions)
{
    return native_adreno_io_coherent && writeback && shareability == 3 &&
           ((memory->system() && !memory->poolGrant() && !memory->writeCombined()) ||
            padGpuSnoopsReadImport(memory, permissions));
}""",
        "coherentMapping(writeback)": "coherentMapping(memory, writeback, shareability, permissions)",
        "coherentMapping(record->writeback)": "coherentMapping(record->memory, record->writeback, record->shareability, record->permissions)",
        "coherentMapping(m->writeback)": "coherentMapping(m->memory, m->writeback, m->shareability, m->permissions)",
        "coherentMapping(m.writeback)": ("coherentMapping(m.memory, m.writeback, m.shareability, m.permissions)", 2),
        """        if(!(m.work&WorkSubmit))continue;
        if(m.memory->publishForDevice(0,m.memory->bytes(),true,distrust_write_combined_,NativeAdrenoPhaseSubmit))return fail(ArmSmmu4KIoError);""":
            "        if (!(m.work & WorkSubmit)) continue;\n        " + submit,
        acquire_orig: (acquire, acquire_count),
    }
    if "IOReturn NativeAdrenoVm::publishMappedScoped(" in vm_text:
        vm_edits["        ++visited;\n        if(m.memory->publishForDevice(0,m.memory->bytes(),true,distrust_write_combined_,NativeAdrenoPhaseSubmit))return fail(ArmSmmu4KIoError);"] = (
            "        ++visited;\n        " + submit
        )
    vm = compile_view(vm_src, vm_edits, page_header)
    return [smmu_memory, context, adreno / "NativeAdrenoSmmuContext.cpp", vm]
