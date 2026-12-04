#!/usr/bin/env python3
"""Build the shared GMU DMA context objects selected by the OPD2404 profile."""
import json
import os
from pathlib import Path
import subprocess
import sys

from kernel_target import TRIPLE, check_object


tree = Path(__file__).resolve().parents[1]
kernel = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
recipes = {
    ".c": kernel / "bsd/DEVELOPMENT/bsd_init.o.json",
    ".cpp": kernel / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json",
}
recipes = {suffix: json.loads(path.read_text().strip().rstrip(",")) for suffix, path in recipes.items()}
device = Path(os.environ["UNIXNU_DEVICE"])
sys.path.insert(0, str(device / "scripts"))
from pad_a750_bo_sources import native_bo_sources
from pad_a750_vm_sources import native_vm_sources

upstream = device / "sources/UniXNU"
smmu = upstream / "kits/ArmSmmu4K"
out = tree / "build/opd2404-a750-dma"
out.mkdir(parents=True, exist_ok=True)
sources = [smmu / f"{name}.c" for name in (
    "ArmSmmu4K", "ArmSmmu4KContext", "ArmSmmu4KMmio", "ArmSmmu4KProgram", "ArmSmmu4KStreams",
)]
includes = [smmu, tree / ".cache/xnu-work/osfmk"]
assets = {}


def compile_source_view(source, replacements, prefix=""):
    contents = source.read_text()
    for old, replacement in replacements.items():
        new, expected = replacement if isinstance(replacement, tuple) else (replacement, 1)
        if contents.count(old) != expected:
            raise SystemExit(f"Review the updated board inputs in {source.name} at {old}")
        contents = contents.replace(old, new)
    path = out / source.name
    path.write_text(prefix + contents)
    return path


if os.environ.get("UNIXNU_PAD_A750_GMU_FIRMWARE") == "1":
    subprocess.run([sys.executable, device / "scripts/prepare_pad_a750_gmu.py", "--output", out], check=True)
    platform = device / "sources/UniXNU-sm8550-common/kits/Sm8550Platform"
    sheng = device / "sources/UniXNU-sheng/package"
    firmware_kit = upstream / "kits/AdrenoFirmware"
    pm4 = upstream / "kits/AdrenoPM4"
    adreno = Path(os.environ.get("UNIXNU_PAD_ADRENO_SOURCE", upstream / "drivers/Adreno740"))
    includes += [out, platform, firmware_kit, pm4, sheng, adreno, device / "package"]
    sources += [smmu / "ArmSmmu4KLive.c"]
    board_loader = compile_source_view(platform / "ShengGmu.c", {
        "if(now-start>=10000)return ShengGmuTimeout;":
            "if(now-start>=SHENG_GMU_STARTUP_TIMEOUT_US)return ShengGmuTimeout;",
    })
    board_hfi = compile_source_view(firmware_kit / "AdrenoHfi.c", {
        # Gen7 HFI 2.6 GET_VALUE ACKs put the requested value in word 2 and
        # the command status in word 3. Startup commands use the shared ABI.
        "        if(packet[2]) {*error=packet[2];return poison(h,AdrenoHfiFirmwareError);}":
            """        if ((h->pending_header & 255u) == 12u) {
            if (count < 4 || ((header >> 16) & 3u) != 1u ||
                ((packet[1] ^ h->pending_header) & ~(1u << 19)))
                return poison(h, AdrenoHfiCorrupt);
            *error = packet[3];
            payload[0] = packet[2];
            *payload_words = 1;
            complete(); v[10] = (read + padded) & (WORDS - 1); publish();
            h->pending_header = 0;
            return *error ? AdrenoHfiFirmwareError : AdrenoHfiSuccess;
        }
        if(packet[2]) {*error=packet[2];return poison(h,AdrenoHfiFirmwareError);}""",
        "m[1]!=168": "m[1]!=PAD_HFI_TABLE_DWORDS",
        "h->iova+(q+1)*4096": "h->iova+PAD_HFI_RING_DWORD_OFFSET*4+q*4096",
        "v[2]!=(0xa00|q)": "v[2]!=PAD_HFI_QUEUE_TYPE(q)",
        "*data=m+(q+1)*WORDS": "*data=m+PAD_HFI_RING_DWORD_OFFSET+q*WORDS",
        "shared[1]=168": "shared[1]=PAD_HFI_TABLE_DWORDS",
        "v[1]=(uint32_t)iova+(q+1)*4096": "v[1]=(uint32_t)iova+PAD_HFI_RING_DWORD_OFFSET*4+q*4096",
        "v[2]=0xa00|q": "v[2]=PAD_HFI_QUEUE_TYPE(q)",
        "        v[6]=1;v[7]=1;v[8]=1;\n": "",
        "if(read==write) {v[8]=1;publish();return AdrenoHfiEmpty;}": "if(read==write)return AdrenoHfiEmpty;",
        "(packet[1]>>20)==(h->pending_header>>20)":
            "((header>>16)&15)==1 && (packet[1]&~(1u<<19))==(h->pending_header&~(1u<<19))",
    }, '#include "PadA750HfiSource.h"\n')
    sources += [board_loader, platform / "ShengGmuCommandDb.c", sheng / "ShengGmuVotes.c",
                board_hfi, pm4 / "AdrenoPM4.c"]
    sources += [adreno / f"{name}.cpp" for name in ("NativeAdrenoSha256", "NativeAdrenoCpInit",
                                                     "NativeAdrenoRing", "NativeAdrenoPreempt", "NativeAdrenoPwrup")]
    sources += native_bo_sources(adreno, compile_source_view)
    if os.environ.get("UNIXNU_PAD_A750_CLIENT_VM") == "1":
        sources += native_vm_sources(adreno, compile_source_view)
    if os.environ.get("UNIXNU_PAD_A750_GRAPHICS") == "1":
        publish = compile_source_view(adreno / "NativeAdrenoPublish.cpp", {
            "#include <IOKit/IOLib.h>":
                '#include <IOKit/IOLib.h>\n'
                'extern "C" uint64_t opd2404_display_gpu_wait_ticket() __attribute__((weak_import));\n'
                'extern "C" void opd2404_display_gpu_completed(uint64_t, uint32_t, uint32_t) __attribute__((weak_import));',
            "    IOLockUnlock(g.lock);\n}\nvoid fenceCall(":
                """    uint32_t issued = 0, retired = 0;
    const uint64_t ticket = opd2404_display_gpu_wait_ticket ? opd2404_display_gpu_wait_ticket() : 0;
    const bool notify = ticket && opd2404_display_gpu_completed && g.submit->fenceProgress(&issued, &retired, nullptr);
    IOLockUnlock(g.lock);
    if (notify) opd2404_display_gpu_completed(ticket, issued, retired);
}
void fenceCall(""",
            "enum : UInt32 {NativeAdrenoExportMethod=0x7100,NativeAdrenoExportMaxPiece=3968};":
                "enum : UInt32 {NativeAdrenoExportMethod = 0x7100};",
            'extern "C" int boot_log_export_put(uint32_t generation,uint32_t total,uint32_t offset,'
            'const void *data,uint32_t size) __attribute__((weak_import));\n': "",
            """        struct Piece {uint32_t generation,total,offset,bytes;};
        char caller[20]={};proc_selfname(caller,sizeof caller);
        Piece piece{};
        if(input && input_size>=sizeof(piece))memcpy(&piece,input,sizeof(piece));
        const bool valid=!output_size && input && input_size>=sizeof(piece) && piece.bytes && piece.bytes<=NativeAdrenoExportMaxPiece &&
            input_size==sizeof(piece)+piece.bytes && isRenderServer(caller,sizeof caller);
        const int stored=valid && boot_log_export_put?boot_log_export_put(piece.generation,piece.total,piece.offset,
            static_cast<const uint8_t *>(input)+sizeof(piece),piece.bytes):-1;
        if(stored) {native_adreno_export_stats[1]=native_adreno_export_stats[1]+1;return kIOReturnBadArgument;}
        native_adreno_export_stats[0]=native_adreno_export_stats[0]+1;
        native_adreno_export_stats[2]=piece.generation;native_adreno_export_stats[3]=piece.total;
        return kIOReturnSuccess;""":
                """        // OPD2404 uses its own bounded Boot trace with no cache export area.
        native_adreno_export_stats[1] = native_adreno_export_stats[1] + 1;
        return kIOReturnBadArgument;""",
        })
        user_client = compile_source_view(adreno / "NativeAdrenoUserClient.cpp", {
            "const bool coherent=(entry->memory.imported() && native_adreno_io_coherent && !(permissions&2u)) || (!entry->memory.imported() && ownedCoherent());":
                "bool coherent = padGpuSnoopsReadImport(&entry->memory, permissions) || "
                "(ownedCoherent() && entry->memory.system() && !entry->memory.poolGrant() && !entry->memory.writeCombined());",
            "    const IOReturn status=vm_->map(&entry->memory,0,request->iova,permissions,\n"
            "        coherent?1u:request->writeback,coherent?3u:request->shareability,&handle);":
                """    IOReturn status=vm_->map(&entry->memory,0,request->iova,permissions,
        coherent?1u:request->writeback,coherent?3u:request->shareability,&handle);
    // An existing alias may require the caller's original cache class.
    if (status == kIOReturnBadArgument && !handle && !vm_->poisoned() && coherent &&
        entry->memory.imported() && !entry->memory.readOnly() &&
        (request->writeback != 1 || request->shareability != 3)) {
        coherent = false;
        status = vm_->map(&entry->memory, 0, request->iova, permissions,
                          request->writeback, request->shareability, &handle);
    }""",
            "entry->mapped=handle;entry->iova=request->iova;entry->mapped_state=true;":
                """entry->mapped=handle;entry->iova=request->iova;entry->mapped_state=true;
    if (coherent && entry->memory.imported()) {
        __atomic_fetch_add(&opd2404_snooped_imports[0], 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&opd2404_snooped_imports[1], entry->memory.bytes(), __ATOMIC_RELAXED);
        if (!entry->memory.readOnly())
            __atomic_fetch_add(&opd2404_snooped_imports[2], entry->memory.bytes(), __ATOMIC_RELAXED);
    }""",
        }, '#include "PadA750NativePage.h"\n')
        submit = compile_source_view(adreno / "NativeAdrenoSubmit.cpp", {
            "    const uint32_t number=(value=base)+1;":
                "    const uint32_t number=(value=base)+1;\n"
                "    const uint64_t padIssuedAt = opd2404_job_start_tick();",
            "    job->context=target->context();":
                "    opd2404_job_issued(value, padIssuedAt);\n    job->context=target->context();",
            "        noteJobTime(job,stamped,start,end);":
                "        opd2404_job_retired(job.fence, stamped, start, end, job.replays);\n"
                "        noteJobTime(job,stamped,start,end);",
        }, '#include <stdint.h>\nextern "C" uint64_t opd2404_job_start_tick();\n'
           'extern "C" void opd2404_job_issued(uint32_t, uint64_t);\n'
           'extern "C" void opd2404_job_retired(uint32_t, uint32_t, uint64_t, uint64_t, uint32_t);\n')
        sources += [publish, user_client, submit, adreno / "NativeAdrenoTimer.cpp"]
        subprocess.run([sys.executable, device / "scripts/build_pad_a750_accelerator.py", tree], check=True)
    sources += [firmware_kit / f"{name}.c" for name in ("AdrenoFirmware", "AdrenoHfiStartup", "AdrenoHfiVotes")]
    inputs = json.loads((out / "a750-gmu-inputs.json").read_text())
    assets = {"pad_a750_gmu_image": device / inputs["firmware"]["path"],
              "pad_a750_sqe_image": device / inputs["sqe_firmware"]["path"],
              "pad_a750_zap_image": device / inputs["signed_zap"]["asset"]["path"]}
objects = []
for source in sources:
    record = recipes[source.suffix]
    dest = out / f"{source.stem}.o"
    arguments = iter(record["arguments"])
    command = []
    for argument in arguments:
        if argument == record["file"]:
            command.append(str(source))
        elif argument == "-o":
            next(arguments)
            command.extend(("-o", str(dest)))
        elif argument in ("-MF", "-MJ", "-MT", "-MQ"):
            next(arguments)
        elif argument not in ("-MD", "-MP"):
            command.append(argument)
    for include in includes:
        command.extend(("-I", str(include)))
    compiled = subprocess.run(command, cwd=record["directory"], capture_output=True, text=True)
    log = dest.with_suffix(".log")
    log.write_text(compiled.stdout + compiled.stderr)
    if compiled.returncode:
        raise SystemExit(f"{source.name} failed to compile. See {log}\n{compiled.stderr[-3000:]}")
    check_object(dest.read_bytes(), source.name)
    objects.append(dest)
if assets:
    assembly, dest = out / "PadA750GmuFirmware.S", out / "PadA750GmuFirmware.o"
    lines = [".section __DATA,__data"]
    for name, path in assets.items():
        lines.extend([".p2align 14", f".globl _{name}", f"_{name}:",
                      f".incbin {json.dumps(str(path))}", f"L{name}_end:", ".p2align 3",
                      f".globl _{name}_size", f"_{name}_size:", f".quad L{name}_end - _{name}"])
    assembly.write_text("\n".join([*lines, ""]))
    subprocess.run(["xcrun", "clang", "-target", TRIPLE, "-c", assembly, "-o", dest], check=True)
    objects.append(dest)
archive = out / "libPadA750Dma.a"
archive.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", archive, *objects], check=True)
