#!/usr/bin/env python3
"""Compose the board's macOS GOP backend and its startup providers."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


TREE = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ["UNIXNU_DEVICE"]).resolve()


def main():
    if os.environ.get("XNU_SOURCE_STORAGE") != "1":
        print("OPD2404 display archive is prepared only in the storage build")
        return
    sys.path.insert(0, str(TREE / "scripts"))
    sys.path.insert(0, str(TREE / "kits/XnuPrelink"))
    from kc_image import Image
    abi = json.loads((TREE / "scripts/legacy-display-26C5035r.json").read_text())
    if abi["request"]["drop_reasons"] != abi["request"]["options"] + 8:
        raise SystemExit("Review the OPD2404 swap-request intent offset")
    cache = (DEVICE / "out/build/ipsw/26C5035r/kernelcache.decompressed").read_bytes()
    if hashlib.sha256(cache).hexdigest() != abi["kernelcache_sha256"]:
        raise SystemExit("Original display ABI belongs to a different kernelcache")
    root = Image(cache)
    pointers = root.fixups()
    base = int(abi["vtable"], 16)
    oracle_record = json.loads((DEVICE / "evidence/display-oracle-source.json").read_text())
    oracle_bytes = (DEVICE / oracle_record["decompressed_path"]).read_bytes()
    if hashlib.sha256(oracle_bytes).hexdigest() != oracle_record["decompressed_sha256"]:
        raise SystemExit("Concrete original display reference differs from its recorded input")
    oracle = Image(oracle_bytes)
    oracle_pointers = oracle.fixups()
    entry = Image(oracle_bytes, oracle.entries["com.apple.driver.AppleParavirtGPUIOGPUFamily"][1])
    original_family = Image(cache, root.entries["com.apple.iokit.IOMobileGraphicsFamily"][1])
    # The original user client tests byte 0x8c before dispatching setAPIPowerState.
    # The donor display enables it in start_hardware after accepting scanout.
    if (entry.read(0xfffffe00086c9da8, 8) != bytes.fromhex("2800805268320239")
            or original_family.read(0xfffffe000ac19c50, 8) != bytes.fromhex("08304239e8020036")):
        raise SystemExit("Review the original macOS framebuffer API-power capability")
    if (original_family.read(0xfffffe000ac30cec, 4) != bytes.fromhex("a8d661b9")
            or original_family.read(0xfffffe000ac30d54, 4) != bytes.fromhex("a8da61b9")
            or original_family.read(0xfffffe000ac27ce0, 4) != bytes.fromhex("c8d661b9")):
        raise SystemExit("Review the original macOS framebuffer controller and panel power fields")
    oracle_table = next(address for address, names in entry.symbols().items()
                        if "__ZTV20AppleParavirtDisplay" in names) + 16
    oracle_family = Image(oracle_bytes, oracle.entries["com.apple.iokit.IOMobileGraphicsFamily"][1])
    family_table = next(address for address, names in oracle_family.symbols().items()
                        if "__ZTV25IOMobileFramebufferLegacy" in names) + 16
    timing_query = oracle_pointers[oracle_table + 470 * 8][0]
    cleanup = oracle_pointers[family_table + 471 * 8][0]
    if ("__ZNK20AppleParavirtDisplay19are_timings_enabledEv" not in entry.symbols().get(timing_query, ())
            or "__ZN25IOMobileFramebufferLegacy25clear_up_swap_queue_gatedEv" not in oracle_family.symbols().get(cleanup, ())
            or oracle_pointers[oracle_table + 471 * 8][0] != cleanup
            or int(abi["bindings"]["__ZN25IOMobileFramebufferLegacy25clear_up_swap_queue_gatedEv"], 16)
            != pointers[base + 471 * 8][0]):
        raise SystemExit("Review the original macOS timing predicate and gated swap cleanup")
    overridden_pure = []
    for index, (target, diversity) in enumerate(abi["slots"]):
        expected = (int(target, 16), 1, 0, int(diversity, 16), 1)
        # The reviewed fixture stores the address point (slot 0), not _ZTV's
        # preceding offset-to-top and RTTI words.
        actual = pointers.get(base + index * 8)
        if not actual or oracle_pointers.get(family_table + index * 8)[1:] != actual[1:]:
            raise SystemExit("Concrete reference carries a different original display family")
        if actual != expected:
            concrete = oracle_pointers.get(oracle_table + index * 8)
            if (index not in (318, 320, 361, 362) or actual[0] != int(abi["pure_target"], 16)
                    or expected[0] != actual[0] or actual[1:3] != (1, 0) or actual[4] != 1
                    or not concrete or concrete[1:] != expected[1:]):
                raise SystemExit(f"Original display vtable slot {index} differs from the qualified fixture")
            overridden_pure.append(index)
    reference = DEVICE / "sources/UniXNU-sheng/scripts/build-gop-legacy-display-27.py"
    reference_source = reference.read_text()
    source = reference_source[:reference_source.index("# The keystore state service (AppleKeyStoreState)")]
    source = source.replace("ROOT / 'kits/sheng/LegacyDisplayProbe.cpp'", "ROOT / 'kits/opd2404/PadLegacyDisplay.cpp'")
    original_name = "    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'"
    if source.count(original_name) != 1:
        raise SystemExit("Review the original display discriminator recipe")
    source = source.replace(original_name,
        "    cv = 'K' if PROTOTYPES.get(base, '').endswith(' const') else ''\n"
        "    mangled = f'_ZN{cv}25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'")
    driver_dir = DEVICE / "sources/UniXNU/drivers/GopFramebuffer"
    board_power = DEVICE / "package/PadLegacyFramebufferPower.inc"
    board_mode = DEVICE / "package/PadLegacyDigitalMode.inc"
    display_source = (driver_dir / "NativeLegacyDisplay.cpp").read_text()
    queue_start = display_source.index("    // swap_wait_gated gives up on a swap")
    queue_end = display_source.index("\n    }\n#endif", queue_start) + len("\n    }")
    if display_source[queue_start:queue_end].count("bool cancelSwapsAfterTimeout() override") != 1:
        raise SystemExit("Review the upstream swap queue cleanup")
    board_queue = DEVICE / "package/PadLegacySwapQueue.inc"
    display_source = (display_source[:queue_start] + board_queue.read_text().rstrip()
                      + display_source[queue_end:])
    # The firmware GOP presents BGRX with the sRGB primaries published by
    # GopFramebuffer. Report that same default to macOS when it selects a mode.
    for previous, selected in (
        ('attributes->setObject("DefaultColorSpaceIsSRGB",kOSBooleanFalse)',
         'attributes->setObject("DefaultColorSpaceIsSRGB",kOSBooleanTrue)'),
        # EDID 1.4 feature bits: preferred timing and standard sRGB. The
        # existing primaries, gamma, timing and checksum code apply to both.
        ("edid[24]=0x02;", "edid[24]=0x06;"),
        # The GOP scanout consumes linear pixels. WindowServer reads these
        # integer flags from IOMFBMaxSrcPixels when choosing swap surfaces.
        ('!putNumber(source,"IOMFBMaxCompressedSizeInBytes",0)',
         '!putNumber(source,"IOMFBMaxCompressedSizeInBytes",0) ||\n'
         '               !putNumber(source,"IOMFBCompressionSupport",0) ||\n'
         '               !putNumber(source,"IOMFBAsyncRGBCompressionSupport",0)'),
    ):
        if display_source.count(previous) != 1:
            raise SystemExit(f"Review the upstream GOP display declaration: {previous}")
        display_source = display_source.replace(previous, selected)
    for marker, fragment in (
        ("    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {", board_power),
        ("    IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID) override {", board_mode),
    ):
        if display_source.count(marker) != 1:
            raise SystemExit(f"Review the updated GOP entry point for {fragment.name}")
        display_source = display_source.replace(marker, fragment.read_text() + "\n" + marker)
    if os.environ.get("UNIXNU_PAD_DIRECT_UFS") == "1":
        has_adreno_pages = os.environ.get("UNIXNU_PAD_A750_GMU_FIRMWARE") == "1"
        page_attributes = "opd2404_pages_uncached(directPages, count)" if has_adreno_pages else "false"
        flip = (DEVICE / "package/PadDpuScanout.inc").read_text()
        surface_copy = """        if (directCandidate) {
            const int slot = directSlot(surface, memory);
            if (slot >= 0 && slot != shownSlot) {
                const uint64_t began = nowUs();
                padCleanDirectScanout(request, slot, directSlots[slot].physical, source->getVirtualAddress(), static_cast<unsigned>(sourceStride * height));
                opd2404_source_views[3] = static_cast<uint32_t>(nowUs() - began);
                padNextView = source;
                countFormat(5);
                padSubmit(request, slot, uint32_t(sourceStride));
                return;
            }
            OSSafeReleaseNULL(source);
            if (!padScanoutDomainReady()) return;
            source = padMapSource(memory, false);
            if (!source || !source->getVirtualAddress() || source->getLength() < allocation) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;
            }
        }
        if (source->getLength() > UINT32_MAX) {
            OSSafeReleaseNULL(source);
            native_legacy_transfer_observed(kIOReturnBadArgument, request, 0);
            return;
        }
        padFlushSource(source, dpuReady && !padUseSlots && opd2404_panel_mode[1] == 60);
        if (dpuReady) {
            uint64_t begin, end;
            __asm__ volatile("isb\\n\\tmrs %0, cntpct_el0" : "=r"(begin) :: "memory");
            const bool copied = padDraw(reinterpret_cast<const uint8_t *>(source->getVirtualAddress()),
                                        sourceStride, source->getLength(), half, sourceWidth, sourceHeight);
            __asm__ volatile("dsb sy\\n\\tisb\\n\\tmrs %0, cntpct_el0" : "=r"(end) :: "memory");
            OSSafeReleaseNULL(source);
            if (!copied) { native_legacy_transfer_observed(kIOReturnBadArgument,request,0); return; }
            native_legacy_copy_timing_observed(end-begin, padTailShown ? length : 3ull*padWidth*padHeight);
            countFormat(half ? 9 : 8);
            padSubmit(request);
            return;
        }
        if (scaled) {
            if (!native_legacy_prepare_scanout()) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            uint64_t begin, end;
            __asm__ volatile("isb\\n\\tmrs %0, cntpct_el0" : "=r"(begin) :: "memory");
            const bool copied = padDrawScaledGop(reinterpret_cast<const uint8_t *>(source->getVirtualAddress()),
                                                sourceStride, source->getLength(), sourceWidth, sourceHeight, video.v_rowBytes);
            __asm__ volatile("dsb sy\\n\\tisb\\n\\tmrs %0, cntpct_el0" : "=r"(end) :: "memory");
            OSSafeReleaseNULL(source);
            if (!copied) { native_legacy_transfer_observed(kIOReturnBadArgument,request,0); return; }
            native_legacy_copy_timing_observed(end-begin, length);
            shadowValid = false;
            transferred = true;
            countFormat(8);
            native_legacy_transfer_observed(kIOReturnSuccess,request,length);
            finishTransfer(request);
            return;
        }"""
        blank_copy = """            if (padInitialize()) {
                if (!padDraw(nullptr, 0, 0, false)) {
                    native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
                }
                native_legacy_frame_observed(1,0,0,0,0,0);
                stat(8); note(8,-1,request);
                padSubmit(request);
                return;
            }"""
        for anchor, replacement in (
            ("        if(!native_legacy_ring) {", "        if (!native_legacy_ring && padSwapHistoryRequested()) {"),
            ("        uint32_t submitted=0,retired=0;uint32_t outstanding=0;",
             """        if (!native_legacy_ring_cap) {
            __atomic_fetch_add(&opd2404_swap_history_skipped, 1, __ATOMIC_RELAXED);
            return;
        }
        uint32_t submitted=0,retired=0;uint32_t outstanding=0;"""),
            ("        if(!native_legacy_ring_cap)return;\n        const uint32_t n=native_legacy_ring_count;",
             "        const uint32_t n=native_legacy_ring_count;"),
            ("class NativeLegacyDisplay : public IOMobileFramebufferLegacy {",
             (DEVICE / "package/PadDpuVblank.inc").read_text() + "\nclass NativeLegacyDisplay : public IOMobileFramebufferLegacy {"),
            ("        if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;",
             "        if (padBlanked) return;\n"
             "        padArmVblank();\n        if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;"),
            ("        vsyncArmed=false;\n        if(!vsyncTimer)return;",
             "        vsyncArmed=false;\n        if(!vsyncTimer || padBlanked)return;"),
            ("        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);\n"
             "        native_legacy_vsync_observed(1,vsyncHz);",
             """        if (!padLastHwNotify || now - padLastHwNotify >= 2 * vsyncInterval) {
            padLastNotify = now;
            native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);
            native_legacy_vsync_observed(1,vsyncHz);
            ++opd2404_vblank_stats[5];
        }"""),
            ("slot.memory->complete();OSSafeReleaseNULL(slot.memory);OSSafeReleaseNULL(slot.surface);",
             "if (!padReleaseDirectSlot(unsigned(pick))) return -1;"),
            ("        const uint32_t iova=ok?native_ufs_dpu_map(unsigned(pick),directPages,count):0;\n"
             "        if(!iova){memory->complete();native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}",
             """        uint32_t iova = 0;
        const auto result = ok ? opd2404_dpu_map_slot(unsigned(pick), directPages, count, &iova) : PadDpuMapUntouched;
        if (result != PadDpuMapOk || !iova) {
            if (result == PadDpuMapUnknown || result == PadDpuMapOk) {
                surface->retain();
                memory->retain();
                slot = {surface, memory, iova, directClock, directPages[0]};
                padQuarantineSlot(unsigned(pick));
            } else memory->complete();
            native_legacy_direct[2] = native_legacy_direct[2] + 1;
            return -1;
        }"""),
            ("slot={surface,memory,iova,directClock,directPages[0]};",
             "slot={surface,memory,iova,directClock,directPages[0]};\n        "
             f"padSlotUncached[pick] = {page_attributes};"),
            ("if(!pa || (pa&0xfff) || !length){ok=false;break;}",
             "if(!pa || (pa&0xfff) || !length || (length < memory->getLength()-offset && (length&0xfff))){ok=false;break;}"),
            ("    void startDirect() {", flip + "\n    void startDirect() {"),
            ("        if(!request || !isValidated(request)){stat(4);return;}",
             """        if(!request || !isValidated(request)){stat(4);return;}
        // A timer retry owns the same validated queue head and captured fence.
        // Wait before fetching surface geometry or acquiring scanout again.
        const bool retryFence = fenceFor == request && fenceSince;
        if (retryFence && !padGpuSourceReady(request)) return;"""),
            ("        if(!gpuBypass) {\n            if(!native_legacy_prepare_scanout())",
              "        if (!retryFence) {\n"
              "            padInitialize();\n"
              "            if (!padGpuSourceReady(request)) return;\n"
              "        }\n"
             "        if(!gpuBypass) {\n            if(!native_legacy_prepare_scanout())"),
             ("        if(!fenceSince) {fenceSince=mach_absolute_time();",
              "        if (!padEnsureFenceTimer()) {\n"
              "            padForgetSwapFence(request);\n"
              "            native_legacy_transfer_observed(kIOReturnNotReady, request, 0);\n"
              "            return false;\n"
              "        }\n"
              "        if(!fenceSince) {fenceSince=mach_absolute_time();"),
            ("        fenceTimer->setTimeoutUS(200);",
             "        if (known && padUseSlots && opd2404_panel_mode[1] == 120 && ns >= 2000000 && ns < 17000000)\n"
             "            opd2404_display_fence_wait();\n"
             "        padWaitForGpu(request, fenceCaptured, fenceTarget);"),
            ("    void fenceTick() {transferred=false;kickSwapQueue();}",
             """    void fenceTick() {
        if (padPending || !fenceFor || !fenceSince) { padEndGpuWait(); return; }
        if (!isValidated(fenceFor) || pendingSwapRequest() != fenceFor) padForgetSwapFence(fenceFor);
        transferred=false;
        kickSwapQueue();
    }"""),
            ("        const bool known=&native_adreno_fences_detail?native_adreno_fences_detail(&submitted,&retired,detail):\n"
             "            (&native_adreno_fences && native_adreno_fences(&submitted,&retired));",
             "        const int hardware = padQuerySwapFences(request,&submitted,&retired);\n"
             "        if (hardware < 0) { padForgetSwapFence(request); return true; }\n"
             "        const bool known = hardware == 1;"),
            ("        if(known && int32_t(retired-fenceTarget)>=0) {",
             "        if(known && int32_t(retired-fenceTarget)>=0) {\n            padMarkReadyFence(request);\n            if (fenceSince) padEndGpuWait();"),
            ("void removeValidated(const OriginalLegacySwapRequest *request) {",
             "void removeValidated(const OriginalLegacySwapRequest *request) {padForgetSwapFence(request);"),
            ("        validated[0]=request;validatedAt[0]=nowUs();",
             "        padForgetSwapFence(validated[0]);\n        validated[0]=request;validatedAt[0]=nowUs();"),
            ("        if(fenceFor!=request) {\n            fenceFor=request;",
             "        if(fenceFor!=request) {\n            padForgetSwapFence(fenceFor);\n            fenceFor=request;"),
            ("        if(transferred){stat(2);return;}",
             "        if (transferred || padPending || padStopping || padBlanked || padBootReplacement != PadBootReplacement::None ||\n"
             "            !padScanoutDomainReady()) { stat(2); return; }"),
            ("    bool retireSwap(const OriginalLegacySwapRequest *request,bool force) {",
             "    bool retireSwap(const OriginalLegacySwapRequest *request,bool force,bool *deferred=nullptr) {"),
            ("        if(!activateOnlyPendingSwap(request))return false;",
             """        if (padActiveRequest == request) {
            if (padFamilyCurrent() != request) return false;
            if (deferred && pendingSwapRequest())
                __atomic_fetch_add(&opd2404_committed_swaps[1], 1, __ATOMIC_RELAXED);
            padActiveRequest = nullptr;
        } else if (!activateOnlyPendingSwap(request)) {
            if (deferred) *deferred = true;
            return false;
        }
        if (deferred) native_legacy_transfer_observed(kIOReturnSuccess, request, 12000 * padHeight);"""),
            ("    void clear_up_swap_queue_gated() override {",
             "    void clear_up_swap_queue_gated() override {\n        padEndGpuWait();\n        if (padPending) padCanceled = true;"),
            ("        IOMobileFramebufferLegacy::clear_up_swap_queue_gated();",
             "        IOMobileFramebufferLegacy::clear_up_swap_queue_gated();\n"
             "        if (padPending && padSwapPhase == PadSwapPhase::Latched && padTimer) padTimer->setTimeoutUS(1);"),
            ("                reason=3;bool rectangles=true;\n"
             "                const unsigned rectOffsets[]={kRequestRect0,kRequestRect1};\n"
             "                for(unsigned offset: rectOffsets) {\n"
             "                    uint32_t rect[4]={};memcpy(rect,bytes+offset,sizeof(rect));\n"
             "                    rectangles=rectangles && rect[0]==0 && rect[1]==0 && rect[2]==width && rect[3]==height;\n"
             "                }",
             "                reason = 3;\n"
             "                uint32_t sourceWidth = 0, sourceHeight = 0;\n"
             "                const bool rectangles = padSwapSourceDimensions(request, width, height, sourceWidth, sourceHeight);\n"
             "                const bool scaled = sourceWidth != width || sourceHeight != height;"),
            ("                bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;",
             "                const bool options = word(kRequestOptions) == 0 && word(kRequestOptions + 4) == 0 &&\n"
             "                    word(kRequestDropReasons) == 0;"),
            ("                if(width && height && rectangles && options && word(kRequestDims)==width && word(kRequestDims+4)==height) {",
             "                const bool geometry = width && height && rectangles && options &&\n"
             "                    word(kRequestDims) == width && word(kRequestDims+4) == height;\n"
             "                if (!geometry) opd2404_note_swap_geometry_rejection(request, width, height);\n"
             "                if (geometry) {"),
            ("                    if(native_legacy_surface_width(surface)>=width && native_legacy_surface_height(surface)>=height &&\n"
             "                       nativeScanoutFormat(format,planes) &&\n"
             "                       memory && memory->metaCast(\"IOMemoryDescriptor\") &&\n"
             "                       native_legacy_surface_bounds(width,height,native_legacy_surface_stride(surface),",
             "                    const uint64_t stride = native_legacy_surface_stride(surface);\n"
             "                    const bool formatAllowed = scaled ? format == 0x42475241 && !planes && !(stride & 3) :\n"
             "                        nativeScanoutFormat(format, planes);\n"
             "                    if(native_legacy_surface_width(surface)>=sourceWidth && native_legacy_surface_height(surface)>=sourceHeight &&\n"
             "                       formatAllowed && memory && memory->metaCast(\"IOMemoryDescriptor\") &&\n"
             "                       native_legacy_surface_bounds(sourceWidth,sourceHeight,stride,"),
            ("        uint64_t sourceStride=native_legacy_surface_stride(surface);",
             "        uint32_t sourceWidth = 0, sourceHeight = 0;\n"
             "        if (!padSwapSourceDimensions(request, width, height, sourceWidth, sourceHeight)) {\n"
             "            native_legacy_transfer_observed(kIOReturnBadArgument, request, 0);\n"
             "            return;\n"
             "        }\n"
             "        const bool scaled = sourceWidth != width || sourceHeight != height;\n"
             "        const uint32_t format = native_legacy_surface_format(surface), planes = native_legacy_surface_planes(surface);\n"
             "        uint64_t sourceStride=native_legacy_surface_stride(surface);\n"
             "        const bool formatAllowed = scaled ? format == 0x42475241 && !planes && !(sourceStride & 3) :\n"
             "            nativeScanoutFormat(format, planes);"),
            ("!native_legacy_surface_bounds(width,height,sourceStride,allocation,memory->getLength()) ||\n"
             "           native_legacy_surface_width(surface)<width || native_legacy_surface_height(surface)<height ||\n"
             "           !nativeScanoutFormat(native_legacy_surface_format(surface),native_legacy_surface_planes(surface)) ||",
             "!native_legacy_surface_bounds(sourceWidth,sourceHeight,sourceStride,allocation,memory->getLength()) ||\n"
             "           native_legacy_surface_width(surface)<sourceWidth || native_legacy_surface_height(surface)<sourceHeight ||\n"
             "           !formatAllowed ||"),
            ("        if(directOn && !half && !gpuBypass && !latchRequest) {",
             "        if(!scaled && directOn && !half && !gpuBypass && !latchRequest) {"),
            ("        if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {",
             "        if(!scaled && !gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {"),
            ("IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);",
             "const bool dpuReady = padInitialize();\n"
             "        const bool directCandidate = !scaled && dpuReady && padDirectAllowed() && format == 0x42475241 &&\n"
             "            !planes && !padBlanked && sourceStride <= 0xffff && !(sourceStride & 3) &&\n"
             "            sourceStride * height <= UINT32_MAX;\n"
             "        const uint64_t mappingStart = nowUs();\n"
             "        IOMemoryMap *source=padMapSource(memory, directCandidate);"),
            ("        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);",
             "        opd2404_source_views[2] = static_cast<uint32_t>(nowUs() - mappingStart);"),
            ("        const uint64_t *in=reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src)+srcStride*y);",
             "        const auto *in=static_cast<const uint8_t *>(src)+srcStride*y;"),
            ("            const uint64_t p=in[x];",
             "            uint64_t p;\n            __builtin_memcpy(&p,in+8ull*x,sizeof(p));"),
            ("                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);",
             "                if (!padSelectRefresh()) {\n"
             "                    primary=false;\n"
             "                    OSSafeReleaseNULL(bootMapping);\n"
             "                    return false;\n"
             "                }\n"
             "                padReserveTail();\n"
             "                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);"),
            ("            directToBoot();\n            if(!native_legacy_fill_pixels",
             blank_copy + "\n            directToBoot();\n            if(!native_legacy_fill_pixels"),
            ("        if(half) {\n            if(!native_legacy_prepare_scanout())",
             surface_copy + "\n        if(half) {\n            if(!native_legacy_prepare_scanout())"),
            ("void free() override {stopVsync();", "void free() override {padStop();stopVsync();"),
            ("void stop(IOService *provider) override {\n", "void stop(IOService *provider) override {\n        padStop();\n"),
            ("        if(!startDisplay(provider))return false;", "        padStopping = false;\n        if(!startDisplay(provider))return false;"),
            ("        startVsync();startDirect();return true;", "        startVsync();return true;"),
        ):
            if display_source.count(anchor) != 1:
                raise SystemExit(f"Review the upstream scanout entry point {anchor}")
            display_source = display_source.replace(anchor, replacement)
        display_source = ('#define OPD2404_DIRECT_GOP 1\n#include <stdint.h>\n#include <kern/thread_call.h>\n'
                          f'#include "{DEVICE / "package/PadDpuMap.h"}"\n'
                          '#include <libkern/c++/OSSerialize.h>\n'
                          f'#define PAD_DPU_COMMIT_ACTIVE {int(os.environ.get("UNIXNU_PAD_DPU_COMMIT_ACTIVE") == "1")}\n'
                          f'#define PAD_BACKLIGHT_PM {int(os.environ.get("UNIXNU_PAD_BACKLIGHT_PM") == "1")}\n'
                          'extern "C" bool opd2404_backlight_power(bool);\n'
                          f'#define PAD_DPU_FENCE_GATE {int(os.environ.get("UNIXNU_PAD_DPU_FENCE_GATE") == "1")}\n'
                          'extern "C" uint32_t opd2404_flip_stats[5], opd2404_pack_workers[2], opd2404_bgra_workers[2], opd2404_panel_mode[4];\n'
                          'extern "C" uint32_t opd2404_latch_poll[2];\n'
                          'extern "C" bool opd2404_dpu_overlap_disabled_for_boot();\n'
                          'extern "C" void opd2404_note_swap_geometry_rejection(const void *, uint32_t, uint32_t);\n'
                          'extern "C" int opd2404_frame_fences(uint32_t *, uint32_t *);\n'
                          'extern "C" uint32_t opd2404_source_views[4];\n'
                          'extern "C" uint64_t opd2404_gop_flush_stats[5];\n'
                          'extern "C" bool opd2404_try_flush_poc(uintptr_t, unsigned) __attribute__((weak_import));\n'
                          'extern "C" void opd2404_clean_scanout(uintptr_t, unsigned);\n'
                          'extern "C" int opd2404_dpu_shared_clean, opd2404_dpu_skip_gpu_clean;\n'
                          'extern "C" bool opd2404_consume_gpu_cleaned_import(uint64_t, size_t) __attribute__((weak_import));\n'
                          'extern "C" bool opd2404_pages_uncached(const uint64_t *, unsigned);\n'
                          'extern "C" uint64_t opd2404_clean_frames[2], opd2404_clean_ns[2], opd2404_clean_worker_chunks, opd2404_clean_total_chunks, opd2404_clean_skipped_gpu, opd2404_clean_skipped_uncached, opd2404_direct_page_attr;\n'
                          'extern "C" uint32_t opd2404_scanout_clean_frames[3];\n'
                          'extern "C" uint32_t opd2404_direct_latches, opd2404_display_cadence[11];\n'
                          'extern "C" uint64_t opd2404_present_us[2];\n'
                          'extern "C" uint32_t opd2404_dpu_interrupts[5];\n'
                          'extern "C" void opd2404_display_fence_wait();\n'
                          'extern "C" void opd2404_scanout_latched(const uintptr_t *, unsigned, uintptr_t);\n'
                          'class IOService;\n'
                          'extern "C" void opd2404_scanout_unavailable(IOService *);\n' + display_source)
        # An explicit mode publishes only after both physical links agree.
        refresh = 'unsigned hz=0;PE_parse_boot_argn("vsync",&hz,sizeof(hz));return hz;'
        timing_hz = 'unsigned hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;'
        if display_source.count(refresh) != 1 or display_source.count(timing_hz) != 2:
            raise SystemExit("Review the upstream display refresh entry points")
        display_source = display_source.replace(refresh,
            'if (padRequestsPanel120()) {\n'
            '        const unsigned stage = __atomic_load_n(&opd2404_panel_mode[0], __ATOMIC_ACQUIRE);\n'
            '        return (stage == 4 || stage == 5) ? __atomic_load_n(&opd2404_panel_mode[1], __ATOMIC_RELAXED) : 0;\n'
            '    }\n    ' + refresh)
        refresh_declaration = 'extern "C" __attribute__((weak)) unsigned native_legacy_refresh_hz(void) {'
        if display_source.count(refresh_declaration) != 1:
            raise SystemExit("Review the upstream hardware refresh callback")
        display_source = display_source.replace(refresh_declaration,
            'static bool padRequestsPanel120() {\n'
            '    unsigned requested=0;\n'
            '    return PE_get_default("opd2404-panel-120hz", &requested, sizeof(requested)) && requested==1;\n'
            '}\n' + refresh_declaration)
        for next_line, failure in (
            ('uint8_t timingData', 'return false;'),
            ('const uint32_t hBlank', 'return;'),
        ):
            suffix = '\n        ' + next_line
            anchor = timing_hz + suffix
            if display_source.count(anchor) != 1:
                raise SystemExit("Review the upstream EDID and TimingElements publication")
            display_source = display_source.replace(anchor,
                'unsigned hz=native_legacy_refresh_hz();\n'
                f'        if (padRequestsPanel120() && (!hz || hz>240)) {failure}\n'
                '        if(!hz || hz>240)hz=60;' + suffix)
        fixed = 'if(fixed || locked==1){words[2]=interval;words[3]=machTime;}'
        if display_source.count(fixed) != 1:
            raise SystemExit("Review the upstream maximum refresh interval")
        # Neither DSI link varies its vertical period after the switch.
        display_source = display_source.replace(fixed,
            'if(fixed || locked==1 || __atomic_load_n(&opd2404_panel_mode[1], __ATOMIC_ACQUIRE)==120)'
            '{words[2]=interval;words[3]=machTime;}')
        base_clock = "uint64_t clock=(uint64_t)(width+hBlank)*(height+vBlank)*hz/10000;if(clock>0xffff)clock=0xffff;"
        checksum = "unsigned sum=0;for(unsigned i=1;i<24;++i)sum+=x[i];x[24]=(uint8_t)(0x100-(sum&0xff));"
        if display_source.count(base_clock) != 1 or display_source.count(checksum) != 1:
            raise SystemExit("Review the upstream EDID timing and DisplayID section")
        display_source = display_source.replace(base_clock, """
        const uint64_t totalPixels=uint64_t(width+hBlank)*(height+vBlank);
        const bool extendedTiming=totalPixels*hz/10000>0xffff;
        const uint64_t clock=totalPixels*(extendedTiming ? 60 : hz)/10000;""")
        display_source = display_source.replace(checksum, """
        if (extendedTiming) {
            // DisplayID 2.0 Type VII has a 24-bit clock in kHz. Append it
            // alongside the existing container ID. The base DTD carries 60 Hz.
            uint8_t *timing=x+24;
            timing[0]=0x22; timing[1]=0; timing[2]=20;
            const uint32_t khz=(totalPixels*hz+500)/1000-1;
            timing[3]=khz; timing[4]=khz>>8; timing[5]=khz>>16; timing[6]=0x80;
            const unsigned fields[]={width-1,hBlank-1,hFront-1,hSync-1,
                                     height-1,vBlank-1,(vFront-1)|0x8000,vSync-1};
            for (unsigned i=0; i<8; ++i) {
                timing[7+i*2]=fields[i]; timing[8+i*2]=fields[i]>>8;
            }
            x[2]+=23;
        }
        unsigned sum=0, end=5+x[2];
        for(unsigned i=1;i<end;++i)sum+=x[i];
        x[end]=(uint8_t)(0x100-(sum&0xff));""")
        mapping = "provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache)"
        if display_source.count(mapping) != 1:
            raise SystemExit("Review the updated GOP scanout mapping")
        display_source = display_source.replace(mapping, mapping.replace("Inhibit", "WriteCombine"))
    timing = 'setProperty("TimingElements",timings) && '
    if display_source.count(timing) != 1:
        raise SystemExit("Review the updated publication of the single GOP timing")
    # Firmware is already scanning this mode. The macOS client may query the
    # current mode without calling the mode setter during handoff.
    display_source = display_source.replace(timing, timing +
        'setProperty("PreferredTimingElements",timings) && '
        'setDigitalOutMode(kDisplayColorID,kDisplayTimingID)==kIOReturnSuccess && ')
    display_out = TREE / "build/native-legacy-display"
    display_out.mkdir(parents=True, exist_ok=True)
    display_view = display_out / "NativeLegacyDisplay.cpp"
    display_view.write_text('extern "C" unsigned opd2404_display_queue_events[3];\n'
                            'extern "C" void opd2404_note_gop_power_on(void *);\n'
                            'extern "C" void opd2404_note_gop_power_request(unsigned long);\n'
                            'extern "C" void opd2404_gop_set_asleep(bool);\n' + display_source)

    compile_recipe = TREE / "scripts/build-arm-driver.py"
    compile_source = compile_recipe.read_text()
    source_line = "source = ROOT / 'drivers' / directory / filename"
    if compile_source.count(source_line) != 1:
        raise SystemExit("Review the updated display compiler source selection")
    board_compile = TREE / "scripts/build-pad-legacy-display-component.py"
    board_compile.write_text(compile_source.replace(source_line, f"source = Path({str(display_view)!r})"))
    compile_call = "ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'"
    if source.count(compile_call) != 1:
        raise SystemExit("Review the updated display archive recipe")
    source = source.replace(compile_call, f"ROOT / 'scripts/{board_compile.name}', 'NativeLegacyDisplay'")
    original = "llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'"
    if source.count(original) != 1:
        raise SystemExit("Review the changed upstream display object recipe")
    objcopy = shutil.which("llvm-objcopy")
    if not objcopy:
        raise SystemExit("The Linux display build needs LLVM objcopy with Mach-O support")
    source = source.replace(original, f"llvm = Path({str(Path(objcopy).parent)!r})")
    # The component's optional trace interface contains no GPU implementation.
    trace_headers = DEVICE / "sources/UniXNU/drivers/Adreno740"
    previous = os.environ.get("CPLUS_INCLUDE_PATH")
    include_paths = [str(driver_dir), str(trace_headers)]
    if previous:
        include_paths.append(previous)
    os.environ["CPLUS_INCLUDE_PATH"] = os.pathsep.join(include_paths)
    namespace = dict(__file__=str(TREE / "scripts/build_pad_display.py"), __name__="pad_display_recipe")
    provider_objects = []
    try:
        exec(compile(source, str(reference), "exec"), namespace)
        if os.environ.get("UNIXNU_PAD_DIRECT_UFS") == "1":
            power_button = namespace["OUT"] / "PadPowerButton.o"
            namespace["compile_cpp"](DEVICE / "package/PadPowerButton.cpp", power_button,
                                     ("-I", str(reference.parent.parent / "package")))
            provider_objects.append(power_button)
            shared_power = reference.parent.parent / "package"
            clock_path = Path(os.environ.get("UNIXNU_PAD_CLOCK_CALIBRATION", DEVICE / "evidence/opd2404-clock-calibration.json"))
            clock = json.loads(clock_path.read_text())
            binding = json.loads((DEVICE / "device.json").read_text())
            if clock["serial"] != binding["adb_serial"] or clock["model"] != binding["label"]:
                raise ValueError("PMIC clock calibration belongs to a different tablet")
            counter, offset = clock["reference_counter"], clock["epoch_offset"]
            if not (0 < counter < 0xffffffff and 0 < offset < 0xffffffff and
                    counter + offset == clock["reference_unix_time"] <= 0xffffffff):
                raise ValueError("Invalid PMIC clock calibration")
            clock_headers = shared_power
            if not (clock_headers / "BoardClock.h").is_file():
                # The display recipe and the shared PMIC counter landed in different revisions.
                clock_headers = DEVICE / "sources/UniXNU-sheng-components/package"
                for header, digest in (
                    ("BoardClock.h", "a1eef3c1d5ed1139a07154a9f517875b029273d71ede70827e7acb1b2e755d18"),
                    ("BootResetCore.h", "fac5201eeafbb52b39b5046cdc6c22a55254b1b33b28d4e4ae237797fa1b08e4"),
                ):
                    if hashlib.sha256((clock_headers / header).read_bytes()).hexdigest() != digest:
                        raise ValueError(f"{header} differs from the sheng c8f92b20 PMIC source")
            clock_obj = namespace["OUT"] / "PadBoardClock.o"
            namespace["compile_cpp"](DEVICE / "package/PadBoardClock.cpp", clock_obj, (
                "-I", str(clock_headers), f"-DPAD_RTC_REFERENCE={counter}u", f"-DPAD_RTC_OFFSET={offset}u"))
            provider_objects.append(clock_obj)
            cpufreq_obj = namespace["OUT"] / "PadCpuFreq.o"
            gpu_flags = ("-DXNU_PAD_A750_GRAPHICS=1",) if os.environ.get("UNIXNU_PAD_A750_GRAPHICS") == "1" else ()
            namespace["compile_cpp"](DEVICE / "package/PadCpuFreq.cpp", cpufreq_obj, gpu_flags)
            provider_objects.append(cpufreq_obj)
            thermal_obj = namespace["OUT"] / "PadThermal.o"
            namespace["compile_cpp"](DEVICE / "package/PadThermal.cpp", thermal_obj)
            thermal_lvl = namespace["OUT"] / "PadThermalLevel.o"
            thermal_lvl_late = namespace["OUT"] / "PadThermalLevel.late.o"
            namespace["compile_cpp"](DEVICE / "package/PadThermalLevel.cpp", thermal_lvl)
            subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                            "--globalize-symbol=__GLOBAL__sub_I_PadThermalLevel.cpp",
                            thermal_lvl, thermal_lvl_late], check=True)
            provider_objects.extend([thermal_obj, thermal_lvl_late])
            geni_i2c = namespace["OUT"] / "GeniI2c.o"
            namespace["compile_c"](shared_power / "GeniI2c.c", geni_i2c)
            provider_objects.append(geni_i2c)
            audio_ar = namespace["OUT"] / "PadAudioReach.o"
            namespace["compile_c"](DEVICE / "package/PadAudioReach.c", audio_ar)
            audio_aw = namespace["OUT"] / "PadAw882xx.o"
            namespace["compile_c"](DEVICE / "package/PadAw882xx.c", audio_aw)
            audio_svc = namespace["OUT"] / "PadAudioService.o"
            audio_svc_late = namespace["OUT"] / "PadAudioService.late.o"
            namespace["compile_cpp"](DEVICE / "package/PadAudioService.cpp", audio_svc, ("-I", str(shared_power)))
            subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                            "--globalize-symbol=__GLOBAL__sub_I_PadAudioService.cpp", audio_svc, audio_svc_late], check=True)
            audio_drv = namespace["OUT"] / "PadAudio.o"
            namespace["compile_cpp"](DEVICE / "package/PadAudio.cpp", audio_drv, ("-I", str(shared_power)))
            camera_drv = namespace["OUT"] / "PadCamera.o"
            namespace["compile_cpp"](DEVICE / "package/PadCamera.cpp", camera_drv, ("-I", str(shared_power)))
            provider_objects.extend([audio_ar, audio_aw, audio_svc_late, audio_drv, camera_drv])
            if os.environ.get("UNIXNU_PAD_BACKLIGHT_PM") == "1":
                backlight = namespace["OUT"] / "PadBacklight.o"
                namespace["compile_cpp"](DEVICE / "package/PadBacklight.cpp", backlight, ("-I", str(shared_power)))
                provider_objects.append(backlight)
                # CoreBrightness-facing backlight service: its classes register on the
                # worker thread, so the static initializer leaves __mod_init_func.
                backlight_svc = namespace["OUT"] / "PadBacklightService.o"
                backlight_svc_late = namespace["OUT"] / "PadBacklightService.late.o"
                namespace["compile_cpp"](DEVICE / "package/PadBacklightService.cpp", backlight_svc)
                subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                                "--globalize-symbol=__GLOBAL__sub_I_PadBacklightService.cpp",
                                backlight_svc, backlight_svc_late], check=True)
                provider_objects.append(backlight_svc_late)
            # Platform sleep's wake source (boot argument platform-sleep=1): the
            # PMK8550 power key behind the SPMI arbiter and PDC pin 1.
            platform_sleep = namespace["OUT"] / "PadPlatformSleep.o"
            namespace["compile_cpp"](DEVICE / "package/PadPlatformSleep.cpp", platform_sleep,
                                     ("-I", str(shared_power), "-I", str(TREE / "drivers/ArmCpu")))
            provider_objects.append(platform_sleep)
            if os.environ.get("UNIXNU_PAD_BLUETOOTH") == "1":
                sys.path.insert(0, str(DEVICE / "scripts"))
                from build_pad_bluetooth import board_objects
                provider_objects.extend(board_objects(TREE, namespace))
            if os.environ.get("UNIXNU_PAD_IRIS33") == "1":
                sys.path.insert(0, str(DEVICE / "scripts"))
                from build_pad_iris_video import board_objects as iris_video_objects
                provider_objects.extend(iris_video_objects(TREE, namespace))
            charger = namespace["OUT"] / "PadChargerLink.o"
            namespace["compile_cpp"](DEVICE / "package/PadChargerLink.cpp", charger, ("-I", str(shared_power)))
            provider_objects.append(charger)
            pmic = namespace["OUT"] / "PadPmicGlink.o"
            namespace["compile_cpp"](DEVICE / "package/PadPmicGlink.cpp", pmic, ("-I", str(shared_power)))
            battery = namespace["OUT"] / "PadBattery.o"
            namespace["compile_cpp"](DEVICE / "package/PadBattery.cpp", battery)
            late_battery = namespace["OUT"] / "PadBattery.late.o"
            subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                            "--globalize-symbol=__GLOBAL__sub_I_PadBattery.cpp", battery, late_battery], check=True)
            provider_objects.extend([pmic, late_battery])
            smc = namespace["OUT"] / "PadSmc.o"
            late_smc = namespace["OUT"] / "PadSmcLate.o"
            namespace["compile_cpp"](DEVICE / "package/PadSmc.cpp", smc)
            subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                            "--globalize-symbol=__GLOBAL__sub_I_PadSmc.cpp", smc, late_smc], check=True)
            provider_objects.append(late_smc)
            for stem in ("QcomSmem", "QcomSmp2p", "QcomGlink", "ShengGpr"):
                obj = namespace["OUT"] / (stem + ".o")
                namespace["compile_c"](shared_power / (stem + ".c"), obj)
                provider_objects.append(obj)
            # Restore AppleKeyStoreState with OPD2404 output-descriptor, config-31, and per-user handle patches.
            keystore_probe = namespace["OUT"] / "KeyStoreProbe.o"
            namespace["compile_cpp"](shared_power / "KeyStoreProbe.cpp", keystore_probe)
            ks_dir = TREE / "build/apple-key-store-state"
            ks_dir.mkdir(parents=True, exist_ok=True)
            ks_src = (DEVICE / "sources/UniXNU/drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp").read_text()
            ks_out_old = (
                "    if (args->structureOutputDescriptor) {\n"
                "        if (n > args->structureOutputDescriptor->getLength()) return kIOReturnNoSpace;\n"
                "        args->structureOutputDescriptor->writeBytes(0, data, n);\n"
                "        args->structureOutputDescriptorSize = (uint32_t)n;\n"
                "        return kIOReturnSuccess;\n"
                "    }"
            )
            ks_cfg_anchor = "        case kSelDeviceState:"
            ks_dev_anchor = "            if (args->scalarInputCount > 1 || args->scalarOutputCount != 0) { rc = kIOReturnBadArgument; break; }"
            if ks_src.count(ks_out_old) != 1 or ks_src.count(ks_cfg_anchor) != 1 or ks_src.count(ks_dev_anchor) != 1:
                raise SystemExit("Review the upstream AppleKeyStoreState patch anchors")
            ks_src = ks_src.replace(ks_out_old, (DEVICE / "package/PadKeyStoreOutput.inc").read_text().rstrip())
            ks_src = ks_src.replace(ks_cfg_anchor, (DEVICE / "package/PadKeyStoreConfiguration.inc").read_text() + "\n" + ks_cfg_anchor)
            ks_src = ks_src.replace(ks_dev_anchor, ks_dev_anchor + "\n" + (DEVICE / "package/PadKeyStoreDeviceState.inc").read_text().rstrip())
            ks_view = ks_dir / "NativeKeyStoreEvents.cpp"
            ks_view.write_text(ks_src)
            ks_compile = TREE / "scripts/build-pad-keystore-component.py"
            ks_compile.write_text(compile_source.replace(source_line, f"source = Path({str(ks_view)!r})"))
            subprocess.run([sys.executable, ks_compile, "NativeKeyStoreEvents"], check=True)
            ks_late = ks_dir / "NativeKeyStoreEvents.late.o"
            subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                            "--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp",
                            ks_dir / "NativeKeyStoreEvents.o", ks_late], check=True)
            provider_objects.extend([keystore_probe, ks_late])
            # Reuse the matching macOS SoftwareAES ABI with board-specific NativeAES.cpp (FairPlay UID0 + AES-ECB).
            object_readers = reference_source.index("def object_symbols(")
            object_end = reference_source.index("# The keyboard cover's HID device", object_readers)
            exec(compile(reference_source[object_readers:object_end], str(reference), "exec"), namespace)
            sys.path.insert(0, str(DEVICE / "scripts"))
            from pad_touch_hid_build import build_touch_hid
            provider_objects.extend(build_touch_hid(DEVICE, TREE, reference, namespace, root, pointers))
            from pad_uvc_build import build_virtual_uvc
            provider_objects.extend(build_virtual_uvc(DEVICE, TREE, namespace, root, pointers))
            from pad_usb_build import build_pad_usb
            provider_objects.extend(build_pad_usb(DEVICE, TREE, namespace, root, pointers))
            aes_start = reference_source.index("# macOS: the software AES-CBC provider")
            aes_end = reference_source.index("print(f'Board drivers:", aes_start)
            aes_source = reference_source[aes_start:aes_end]
            aes_source = aes_source.replace(
                "Path(__file__).resolve().with_name(f'software-aes-{BUILD}.json')", "aes_fixture")
            aes_source = aes_source.replace(
                "ROOT / 'drivers/SoftwareAES/NativeAES.cpp'", "aes_native")
            aes_source = aes_source.replace(
                "('-DNATIVE_AES_DARWIN26=1',)", "('-DNATIVE_AES_DARWIN26=1', '-I', str(ROOT / 'drivers/SoftwareAES'))")
            aes_source = aes_source.replace("KITS / 'SoftwareAesProbe.cpp'", "aes_probe")
            namespace.update(board_dir=TREE / "build/opd2404-drivers", input_objects=provider_objects,
                             aes_fixture=reference.with_name("software-aes-26C5035r.json"),
                             aes_native=DEVICE / "package/aes/NativeAES.cpp",
                             aes_probe=reference.parent.parent / "package/SoftwareAesProbe.cpp")
            exec(compile(aes_source, str(reference), "exec"), namespace)
            ethernet_start = reference_source.index("# macOS: the board's Ethernet controller")
            ethernet_source = reference_source[ethernet_start:aes_start]
            ethernet_source = ethernet_source.replace(
                "Path(__file__).resolve().with_name(f'net-ether-{BUILD}.json')", "ethernet_fixture")
            ethernet_source = ethernet_source.replace("ROOT / '.cache/IONetworkingFamily-188'", "ethernet_headers")
            clone_start = ethernet_source.index("    if not (ionet / 'IONetworkController.h').is_file():")
            clone_end = ethernet_source.index("    ionet_include =", clone_start)
            ethernet_source = ethernet_source[:clone_start] + ethernet_source[clone_end:]
            ethernet_source = ethernet_source.replace("KITS / 'ShengEthernet.cpp'", "ethernet_probe")
            # PadTimeSyncEthernet attaches the system IOEthernetInterface. Only
            # the controller has a board-owned vtable to qualify on this target.
            interface_check = "    interface_vt = family_vtable('ShengWifiInterface', 'IOEthernetInterface', interface_slots)"
            wifi_stack = os.environ.get("UNIXNU_PAD_WIFI_STACK") == "1"
            ethernet_probe = TREE / "kits/opd2404/PadTimeSyncEthernet.cpp"
            if wifi_stack:
                ethernet_probe = TREE / "build/opd2404-drivers/ShengEthernet.cpp"
                sys.path.insert(0, str(DEVICE / "scripts"))
                from compose_pad_wifi import network_source
                net = network_source(DEVICE, "ShengEthernet.cpp")
                # In 26C5035r a country-code GET carries three bytes in the
                # envelope and has a three-byte output. A scalar GET carries
                # zero input bytes and uses a four-byte value slot.
                old_get = "else if (room > 4) length = room < kDataMax ? room : static_cast<uint32_t>(kDataMax);"
                if net.count(old_get) != 1:
                    raise SystemExit("Review the Wi-Fi user client's GET length handling")
                net = net.replace(old_get, "else if (sent && sent == room && room < 4) length = sent;\n"
                                  "                " + old_get)
                for original, replacement in (
                    ('"ethernet", &enabled', '"opd2404-desktop-window", &enabled'),
                    ("sheng_ethernet_probe(void)", "opd2404_timesync_interface_probe(void)"),
                    ("sheng_ethernet_state", "opd2404_timesync_interface_state"),
                ):
                    if original not in net:
                        raise SystemExit(f"Review the Wi-Fi network controller entry {original}")
                    net = net.replace(original, replacement)
                ethernet_probe.write_text(net)
            else:
                if interface_check in ethernet_source:
                    ethernet_source = ethernet_source.replace(interface_check, "")
                    ethernet_source = ethernet_source[:ethernet_source.index("    print(f'Ethernet:")]
                ethernet_source = ethernet_source.replace("13ShengEthernet", "19PadTimeSyncEthernet")
                ethernet_source = ethernet_source.replace("ShengEthernet", "PadTimeSyncEthernet")
            ethernet_headers = DEVICE / ".cache/IONetworkingFamily-188"
            if not (ethernet_headers / "IONetworkController.h").is_file():
                subprocess.run(["git", "clone", "--quiet", "--depth", "1", "--branch", "IONetworkingFamily-188",
                                "https://github.com/apple-oss-distributions/IONetworkingFamily.git",
                                ethernet_headers], check=True)
            header_revision = subprocess.check_output(["git", "-C", ethernet_headers, "rev-parse", "HEAD"],
                                                       text=True).strip()
            if header_revision != "bb910e2b458939f6b1f53c0fa6907f258b431ea4":
                raise SystemExit("Original IONetworkingFamily headers differ from the pinned revision")
            namespace.update(ethernet_fixture=reference.with_name("net-ether-26C5035r.json"),
                             ethernet_headers=ethernet_headers,
                             ethernet_probe=ethernet_probe)
            exec(compile(ethernet_source, str(reference), "exec"), namespace)
    finally:
        if previous is None:
            os.environ.pop("CPLUS_INCLUDE_PATH", None)
        else:
            os.environ["CPLUS_INCLUDE_PATH"] = previous
    out = namespace["OUT"]
    subprocess.run([sys.executable, TREE / "scripts/build-arm-driver.py", "NativeGOPPresenter"], check=True)
    gop = TREE / "build/native-gop-presenter"
    subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                    "--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp", gop / "NativeGOPPresenter.o",
                    gop / "NativeGOPPresenter.late.o"], check=True)
    enabled = os.environ.get("XNU_NATIVE_LEGACY_DISPLAY") == "1"
    archive = (out / "libNativeLegacyDisplay.late.a" if enabled else
               TREE / "build/gop-framebuffer/libGopFramebuffer.late.a")
    archive.parent.mkdir(parents=True, exist_ok=True)
    archive.unlink(missing_ok=True)
    objects = [out / name for name in ("NativeLegacyDisplay.late.o", "original-bindings.o", "original-addresses.o",
                                      "LegacyDisplayProbe.o", "LegacyDisplaySupport27.o")]
    objects.append(gop / "NativeGOPPresenter.late.o")
    objects.extend(provider_objects)
    # An absent GPU reports not-ready, never a completed fence. Weak ordinary
    # definitions remain valid authenticated function targets in a static KC;
    # absolute zero symbols cannot be encoded in its authenticated offset chains.
    optional = out / "OptionalGpu.cpp"
    optional.write_text('''#include <stdint.h>
extern "C" {
__attribute__((weak,visibility("hidden"))) bool native_adreno_fences(uint32_t *submitted,uint32_t *retired) {
    if(submitted)*submitted=0;if(retired)*retired=0;return false;
}
__attribute__((weak,visibility("hidden"))) bool native_adreno_fences_detail(uint32_t *submitted,uint32_t *retired,uint32_t *flags) {
    if(submitted)*submitted=0;if(retired)*retired=0;if(flags)*flags=0;return false;
}
__attribute__((weak,visibility("hidden"))) int native_gpu_trace_enabled(void) {return 0;}
__attribute__((weak,visibility("hidden"))) void native_gpu_trace_record(uint32_t,uint32_t,const uint64_t *,uint32_t) {}
}
''')
    namespace["compile_cpp"](optional, out / "optional-gpu.o")
    objects.append(out / "optional-gpu.o")
    subprocess.run(["xcrun", "ar", "rcs", archive, *objects], check=True)
    board_source = TREE / "kits/opd2404/PadLegacyDisplay.cpp"
    tracked_sources = [board_source, TREE / "scripts/build_pad_display.py", TREE / "scripts/legacy-display-26C5035r.json"]
    if provider_objects:
        tracked_sources.extend([ethernet_probe, TREE / "kits/opd2404/PadPlatformSleep.cpp"])
        if os.environ.get("UNIXNU_PAD_BACKLIGHT_PM") == "1":
            tracked_sources.extend([TREE / "kits/opd2404/PadBacklight.cpp",
                                    TREE / "kits/opd2404/PadBacklightService.cpp"])
    gop_evidence = DEVICE / "evidence/direct-ufs-gop-device.json"
    observed = json.loads(gop_evidence.read_text()) if gop_evidence.is_file() else {}
    # The published GOP capture predates serial fields and belongs to the reference tablet.
    observed_serial = observed.get("serial", "????????")
    local_serial = json.loads((DEVICE / "device.json").read_text())["adb_serial"]
    report = dict(kernelcache_sha256=abi["kernelcache_sha256"],
                  reference_revision="00ba90984e831e4c6ce30ec3d8a56e6434e9f1af",
                  original_virtual_entries_checked=len(abi["slots"]),
                  concrete_reference_sha256=oracle_record["decompressed_sha256"],
                  abstract_caller_schemas_from_original_concrete_class=overridden_pure,
                  archive_sha256=hashlib.sha256(archive.read_bytes()).hexdigest(),
                  board_source_sha256=hashlib.sha256(board_source.read_bytes()).hexdigest(),
                  logical_power_source_sha256=hashlib.sha256(board_power.read_bytes()).hexdigest(),
                  digital_mode_source_sha256=hashlib.sha256(board_mode.read_bytes()).hexdigest(),
                  source_sha256={str(path.relative_to(TREE)): hashlib.sha256(path.read_bytes()).hexdigest()
                                 for path in tracked_sources},
                  archive=str(archive.relative_to(TREE)),
                  physical_dpi=305, gop_geometry_source="PE_current_console at actual handoff",
                  cpu_present_supported=True, vendor_dpu_path_enabled=bool(provider_objects),
                  board_queue_source_sha256=hashlib.sha256(board_queue.read_bytes()).hexdigest(),
                  board_vblank_source_sha256=(hashlib.sha256((DEVICE / "package/PadDpuVblank.inc").read_bytes()).hexdigest()
                                              if provider_objects else None),
                  board_flip_source_sha256=(hashlib.sha256((DEVICE / "package/PadDpuScanout.inc").read_bytes()).hexdigest()
                                            if provider_objects else None),
                  direct_iosurface_scanout_selectable=bool(provider_objects),
                  timesync_interface_built=bool(provider_objects),
                  kernel_display_selected=enabled, gop_reference_serial=observed_serial,
                  gop_hardware_verified=bool(observed.get("gop_hardware_verified") and local_serial == observed_serial),
                  runtime_qualified=False,
                  test_suites_run=False)
    (out / "pad-build.json").write_text(json.dumps(report, indent=2) + "\n")
    if enabled:
        archive.with_name("build-report.json").write_text(json.dumps(report, indent=2) + "\n")
    report_dir = Path(os.environ.get("UNIXNU_PAD_BUILD_REPORT_DIR", DEVICE / "evidence"))
    (report_dir / "display-build.json").write_text(json.dumps(report, indent=2) + "\n")
    print("Built the OPD2404 GOP archive; XNU presentation has yet to be observed")


if __name__ == "__main__":
    main()
