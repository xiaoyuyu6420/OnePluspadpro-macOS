#!/usr/bin/env python3
"""Package the authenticated storage checkpoint or the direct UFS boot partition."""
import argparse
import errno
import hashlib
import importlib.util
import json
import mmap
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "sources/UniXNU/scripts"))
from unixnu import bootimg, cli, devicetree, firmware, payload
from unixnu.config import Context, parse_config


CHECK_LIVE_MMU = """
  mrs x4, sctlr_el1
  tbz x4, #0, 2f
  mrs x4, tcr_el1
  ubfx x5, x4, #14, #2
  cmp x5, #2
  b.ne 2f
  ubfx x5, x4, #30, #2
  cmp x5, #1
  b.ne 2f
"""

CHECK_VM_PAGES = """
  adrp x4, vm_page_shift
  ldr w5, [x4, :lo12:vm_page_shift]
  cmp w5, #14
  b.ne 2f
  adrp x4, vm_page_bytes
  ldr x5, [x4, :lo12:vm_page_bytes]
  cmp x5, #4, lsl #12
  b.ne 2f
"""

SELECT_PLATFORM_CRYPTO_DELAY = """
  adrp x4, crypto_table
  ldr x5, [x4, :lo12:crypto_table]
  cbz x5, 3f
  mov x3, #10
3:
"""

SELECT_CALL_RESULT_DELAY = """
  cbz w0, 3f
  mov x3, #10
3:
"""

SELECT_RETURN_PRESENT_DELAY = """
  cbnz {result}, 3f
  mov x3, #10
3:
"""

SELECT_PMGR_PUBLICATION_DELAY = """
  adrp x4, pmgr_observation
  ldr x5, [x4, :lo12:pmgr_observation]
  cmp x5, #2
  b.eq 3f
  mov x3, #10
3:
"""

SELECT_DISPLAY_STAGE_DELAY = """
  adrp x4, display_stage
  ldr w5, [x4, :lo12:display_stage]
  cmp w5, #{expected}
  b.eq 3f
  mov x3, #10
3:
"""

SELECT_DISPLAY_VTABLE_DELAY = """
  .arch_extension pauth
  mov x3, #7
  cbz x0, 3f
  adrp x4, display_vtable
  add x4, x4, :lo12:display_vtable
  mov x5, x0
  movk x5, #0xcda1, lsl #48
  mov x6, x4
  pacda x6, x5
  ldr x7, [x0]
  mov x3, #11
  cmp x6, x7
  b.ne 3f
  add x5, x4, #0x38
  ldr x7, [x5]
  movk x5, #0xfffc, lsl #48
  adrp x6, display_class
  add x6, x6, :lo12:display_class
  pacia x6, x5
  mov x3, #15
  cmp x6, x7
  b.ne 3f
  add x5, x4, #0x268
  ldr x7, [x5]
  movk x5, #0x43aa, lsl #48
  adrp x6, display_init
  add x6, x6, :lo12:display_init
  pacia x6, x5
  mov x3, #19
  cmp x6, x7
  b.ne 3f
  mov x3, #3
3:
"""

SELECT_DISPLAY_SIMD_DELAY = """
  mrs x4, cpacr_el1
  tbz x4, #20, 3f
  mov x3, #10
3:
"""

SELECT_DISPLAY_CONSOLE_DELAY = """
{video_address}
  mov x3, #11
  ldr x4, [x6]
  cbz x4, 3f
  mov x3, #15
  ldp x4, x5, [x6, #16]
  cbz x4, 3f
  cbz x5, 3f
  cmp x4, #4, lsl #12
  b.hi 3f
  cmp x5, #4, lsl #12
  b.hi 3f
  mov x3, #19
  ldr x7, [x6, #32]
  cmp x7, #32
  b.ne 3f
  ldrb w7, [x6, #128]
  cbnz w7, 3f
  mov x3, #23
  ldr x7, [x6, #8]
  cmp x7, x4, lsl #2
  b.lo 3f
  umulh x7, x7, x5
  cbnz x7, 3f
  mov x3, #3
3:
"""

SELECT_DISPLAY_FAULT_DELAY = """
  ldr x4, [x0, #{saved_pc_offset}]
  adrp x5, display_begin
  add x5, x5, :lo12:display_begin
  cmp x4, x5
  b.lo 4f
  adrp x5, display_end
  add x5, x5, :lo12:display_end
  cmp x4, x5
  b.lo 5f
4:
  adrp x5, console_begin
  add x5, x5, :lo12:console_begin
  cmp x4, x5
  b.lo 6f
  adrp x5, console_end
  add x5, x5, :lo12:console_end
  cmp x4, x5
  b.hs 6f
5:
  mov x3, #3
  ubfx x4, x1, #26, #6
  cmp x4, #0x07
  b.eq 3f
  mov x3, #7
  cmp x4, #0x26
  b.eq 3f
  mov x3, #11
  cmp x4, #0x25
  b.ne 7f
  and x4, x1, #0x3f
  cmp x4, #0x21
  b.eq 3f
  mov x3, #15
  b 3f
7:
  mov x3, #19
  cmp x4, #0x09
  b.eq 3f
  mov x3, #23
3:
"""

SELECT_DISPLAY_PANIC_DELAY = """
  cbz x0, 6f
  adrp x8, display_stage
  ldr w8, [x8, :lo12:display_stage]
  mov w9, #4
  cmp w8, w9
  csel w8, w8, w9, lo
  mov x9, #4
  mov x3, #3
  madd x3, x8, x9, x3
"""

SELECT_PANIC_FORMAT_DELAY = """
  cbz x0, 6f
"""

SELECT_PANIC_ADDRESS_DELAY = """
  adr x9, bounds
  adr x11, _start
  sub x11, {value}, x11
  ldp x8, x10, [x9], #16
  mov x3, #26
  cmp x11, x8
  b.lt 3f
  cmp x11, x10
  b.ge 3f
  mov x3, #2
  mov w8, #{thresholds}
4:
  cbz w8, 3f
  ldr x10, [x9], #8
  cmp x11, x10
  b.lt 3f
  add x3, x3, #3
  sub w8, w8, #1
  b 4b
3:
"""

CHECK_PLATFORM_ROOT_NUB = """
  adrp x4, root_nub
  ldr x5, [x4, :lo12:root_nub]
  cmp x0, x5
  b.ne 4f
"""

PSCI_RESET_LOOP = """
  mrs x1, cntpct_el0
  mrs x2, cntfrq_el0
  madd x2, x2, x3, x1
1:
  isb
  mrs x1, cntpct_el0
  cmp x1, x2
  b.lo 1b
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
2:
  wfe
  b 2b
"""

PSCI_RESET_ENTRY = """
.text
.global _start
_start:
"""

TIMED_PSCI_RESET = PSCI_RESET_ENTRY + """
  mov x3, #{delay}
{register_check}
""" + PSCI_RESET_LOOP

UFS_SMMU = "__ZL16smmuBypassStreamtR11OSSharedPtrI11IOMemoryMapEPjyy"
UFS_HOST_BRINGUP = "__ZN12_GLOBAL__N_111hostBringUpEPPKc"
UFS_SCSI = "__ZN12_GLOBAL__N_111hostScsiDirERKNS_7UfsSlotEhPKhjjjjPjPKNS_6UfsPrdEjPKv"


def load_entry_probe(ctx, data):
    tool = ctx.tree / "scripts/patch-xnu-entry-probe.py"
    spec = importlib.util.spec_from_file_location("entry_probe", tool)
    probe = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(probe)
    probe.load_segments(data)
    return probe


def inspect_native_bootstrap(ctx, kernel):
    data = kernel.read_bytes()
    probe = load_entry_probe(ctx, data)
    symbols = {name: va for va, name in probe.kernel_symbols(kernel).items()}
    first_cpu = symbols["_start_first_cpu"]
    common = symbols["common_start"]

    def instruction(address):
        return struct.unpack_from("<I", data, probe.file_offset(address))[0]

    # Inspect instructions from the linked kernel. A standalone header check
    # missed the case where start.s lacked the board define.
    sequence = [instruction(common + offset) for offset in range(0, 20, 4)]
    if sequence[4] != 0xD5182041:  # msr TCR_EL1, x1
        raise SystemExit("Unexpected OPD2404 bootstrap TCR write")
    tcr = 0
    for opcode, shift in zip(sequence[:4], (48, 32, 16, 0)):
        if (opcode & 0xFFE0001F) != (0xF2800001 | ((shift // 16) << 21)):
            raise SystemExit("Unexpected OPD2404 bootstrap TCR immediate sequence")
        tcr |= ((opcode >> 5) & 0xFFFF) << shift
    tg0, tg1 = (tcr >> 14) & 3, (tcr >> 30) & 3
    count_32_mib = sum(instruction(address) == 0xD359FF05  # lsr x5, x24, #25
                       for address in range(first_cpu, common, 4))
    if (tg0, tg1) != (2, 1) or count_32_mib != 2:
        raise SystemExit(f"OPD2404 requires linked 16 KiB bootstrap tables (TG0={tg0}, TG1={tg1}, "
                         f"32 MiB mappings={count_32_mib})")
    return dict(tcr_el1_boot=hex(tcr), tg0=tg0, tg1=tg1,
                ttbr0_va_bits=64 - (tcr & 0x3f), ttbr1_va_bits=64 - ((tcr >> 16) & 0x3f),
                l2_block_bytes=32 << 20)


def panic_sites(probe, candidate, data, names, function, prefix, count):
    start, end = probe.function_range(probe.kernel_symbols(candidate), function)
    sites = []
    for address in range(start, end, 4):
        offset = probe.file_offset(address)
        call = probe.branch(address, names["_panic"]) | (1 << 31)
        if struct.unpack_from("<I", data, offset)[0] != call:
            continue
        adrp, add = struct.unpack_from("<II", data, offset - 8)
        if adrp & 0x9F00001F != 0x90000000 or add & 0xFFC003FF != 0x91000000:
            raise SystemExit(f"Unexpected panic format load in {function} at {address:#x}")
        pages = ((adrp >> 5) & 0x7FFFF) << 2 | ((adrp >> 29) & 3)
        if pages & (1 << 20):
            pages -= 1 << 21
        fmt = ((address - 8) & ~0xFFF) + (pages << 12) + ((add >> 10) & 0xFFF)
        at = probe.file_offset(fmt)
        message = data[at:at + 160].split(b"\0", 1)[0].decode("ascii")
        if not message.startswith(prefix):
            raise SystemExit(f"Unexpected panic format in {function} at {fmt:#x}")
        sites.append((address, message))
    if len(sites) != count:
        raise SystemExit(f"Review panic checkpoint in {function} with {len(sites)} call sites")
    return sites


def add_pmgr_panic_checkpoint(probe, candidate, data, names, cave, capacity, directory):
    """Identify which board PMGR assertion ran using the PSCI reset delay."""
    sites = panic_sites(probe, candidate, data, names, "_sheng_pmgr_run", "OPD2404 PMGR: ", 9)
    reset = probe.assemble(TIMED_PSCI_RESET.format(register_check="  mov x3, x4", delay=0),
                           cave, {}, directory)
    if len(reset) + 8 * len(sites) > capacity:
        raise SystemExit("PMGR panic dispatcher exceeds the reserved kernel padding")
    at = probe.file_offset(cave)
    data[at:at + len(reset)] = reset
    stages = []
    for index, (address, message) in enumerate(sites):
        delay = 1 + 3 * index
        stub = cave + len(reset) + 8 * index
        struct.pack_into("<II", data, probe.file_offset(stub), 0xD2800004 | (delay << 5),
                         probe.branch(stub + 4, cave))
        struct.pack_into("<I", data, probe.file_offset(address), probe.branch(address, stub))
        stages.append(dict(delay_seconds=delay, call_site=hex(address), message=message))
    candidate.write_bytes(data)
    return {"pmgr_panic_reset_delays": stages}


def ufs_smmu_panic_sites(probe, candidate, data, names):
    sites = panic_sites(probe, candidate, data, names, UFS_SMMU, "NATIVE_UFS smmu: ", 3)
    for (_, fmt), expected in zip(sites, ("map failed", "%s slot=", "%s idx=")):
        if not fmt.startswith("NATIVE_UFS smmu: " + expected):
            raise SystemExit("Unexpected SMMU panic call order or argument layout")
    return sites


def linked_cstring(probe, data, message):
    encoded = message.encode("ascii") + b"\0"
    if data.count(encoded) != 1:
        raise SystemExit(f"SMMU checkpoint needs one linked string for {message}")
    at = data.index(encoded)
    matches = [va + at - start for va, _, start, size in probe.SEGMENTS if start <= at < start + size]
    if len(matches) != 1:
        raise SystemExit(f"SMMU diagnostic string is outside the linked image: {message}")
    return matches[0]


def add_ufs_smmu_conflict_checkpoint(probe, candidate, data, names, cave, capacity, directory):
    """Distinguish a firmware exact match from a masked group and its context type."""
    sites = ufs_smmu_panic_sites(probe, candidate, data, names)
    address, _ = sites[1]
    reason = linked_cstring(probe, data, "conflicting UFS stream mapping")
    code = probe.assemble("""
.text
.global _start
_start:
  ldr x4, [sp]
  adrp x5, conflict_reason
  add x5, x5, :lo12:conflict_reason
  cmp x4, x5
  mov x3, #23
  b.ne reset
  // %s, slot, smr, s2cr are the four variadic arguments.
  ldr w4, [sp, #16]
  ldr w5, [sp, #24]
  ubfx w4, w4, #16, #15
  ubfx w5, w5, #16, #2
  mov w6, #3
  add w3, w6, w5, lsl #2
  cbz w4, reset
  add w3, w3, #2
reset:
""" + PSCI_RESET_LOOP, cave, {"conflict_reason": reason}, directory)
    offset = probe.file_offset(cave)
    if len(code) > capacity or probe.file_offset(cave + len(code) - 1) != offset + len(code) - 1:
        raise SystemExit("SMMU conflict dispatcher exceeds the reserved kernel padding")
    data[offset:offset + len(code)] = code
    struct.pack_into("<I", data, probe.file_offset(address), probe.branch(address, cave))
    candidate.write_bytes(data)
    records = [dict(delay_seconds=3 + 4 * kind + 2 * masked, s2cr_type=kind, smr_masked=masked)
               for kind in range(4) for masked in (False, True)]
    return {"ufs_smmu_conflict_delays": records}


def add_ufs_smmu_checkpoint(probe, candidate, data, names, cave, capacity, directory):
    """Export the scoped SMMU failure reason through the reset timing."""
    sites = ufs_smmu_panic_sites(probe, candidate, data, names)
    reasons = (
        "SMMU AArch64 stage 1 unsupported", "DMA exceeds SMMU address width",
        "unsupported SMMU geometry", "no free context bank", "conflicting UFS stream mapping",
        "reserved context bank already used", "reserved context bank not bypass", "no free stream-match group",
        "SMMU bypass disable readback", "SMMU VA64 bypass readback",
        "SMMU stream context readback", "SMMU stream mapping readback",
    )
    references = {}
    table = []
    delays = [{"delay_seconds": 1, "reason": "SMMU MMIO map failed"}]
    for index, reason in enumerate(reasons):
        symbol = f"smmu_reason_{index}"
        references[symbol] = linked_cstring(probe, data, reason)
        delay = 3 + 2 * index
        table.append(f"  .word {symbol} - ., {delay}\n")
        delays.append({"delay_seconds": delay, "reason": reason})
    delays.append({"delay_seconds": 27, "reason": "unknown SMMU configuration error"})
    # Darwin arm64 passes the first variadic argument at [sp]. The linked
    # plan and readback errors both pass the exact static reason pointer.
    source = f"""
.text
.global _start
_start:
  b map_failed
  b select_reason
map_failed:
  mov x3, #1
  b reset
select_reason:
  ldr x4, [sp]
  adr x5, reason_table
  mov w6, #{len(reasons)}
find_reason:
  ldrsw x7, [x5]
  add x7, x5, x7
  cmp x7, x4
  b.eq found_reason
  add x5, x5, #8
  subs w6, w6, #1
  b.ne find_reason
  mov x3, #27
  b reset
found_reason:
  ldr w3, [x5, #4]
reset:
""" + PSCI_RESET_LOOP + "reason_table:\n" + "".join(table)
    code = probe.assemble(source, cave, references, directory)
    at = probe.file_offset(cave)
    if len(code) > capacity or probe.file_offset(cave + len(code) - 1) != at + len(code) - 1:
        raise SystemExit("SMMU reason dispatcher exceeds the reserved kernel padding")
    data[at:at + len(code)] = code
    for index, (address, _) in enumerate(sites):
        target = cave if index == 0 else cave + 4
        struct.pack_into("<I", data, probe.file_offset(address), probe.branch(address, target))
    candidate.write_bytes(data)
    return {"ufs_smmu_reset_delays": delays}


def kernel_cstrings(ctx, data):
    sys.path.insert(0, str(ctx.tree / "kits/XnuPrelink"))
    from kc_image import Image
    root = Image(data)
    formats = {}
    members = [root, *(Image(data, offset) for _, offset in root.entries.values())]
    for member in members:
        for section in member.sections:
            if not section["name"].startswith("__cstring"):
                continue
            address = section["va"]
            try:
                contents = root.read(address, section["size"])
            except ValueError:
                continue
            for match in re.finditer(rb"[\x09\x0a\x20-\x7e]{4,}(?=\x00)", contents):
                formats[address + match.start()] = match.group().decode("ascii")
    return formats


def panic_format_buckets(ctx, data, bounds):
    formats = kernel_cstrings(ctx, data)
    if not formats:
        raise SystemExit("No backed kernel format strings found")
    if bounds == "auto":
        low, high = min(formats), max(formats) + 1
    else:
        low, high = [int(value, 0) for value in bounds.split(":")]
    addresses = sorted(address for address in formats if low <= address < high)
    if not addresses:
        raise SystemExit("The selected kernel format range contains no strings")
    count = min(len(addresses), 8)
    points = [low, *(addresses[len(addresses) * i // count] for i in range(1, count)), high]
    buckets = []
    for index, (start, stop) in enumerate(zip(points, points[1:])):
        selected = [address for address in addresses if start <= address < stop]
        bucket = {"low": hex(start), "high": hex(stop), "delay_seconds": 2 + 3 * index,
                  "candidate_count": len(selected)}
        if len(selected) <= 8:
            bucket["strings"] = [{"address": hex(address), "text": formats[address]} for address in selected]
        buckets.append(bucket)
    return buckets


def panic_fault_checkpoint(ctx, probe, data, resume_address, instruction, cave, bounds):
    # Match the saved-state panic from sleh.c, as observed on this kernel.
    marker = "%s at pc 0x%016llx, lr 0x%016llx (saved state: %p%s)\n"
    matches = [address for address, value in kernel_cstrings(ctx, data).items() if value.startswith(marker)]
    if len(matches) != 1:
        raise SystemExit("Expected one linked XNU saved-state panic format")
    at = probe.file_offset(matches[0])
    if data[at:at + len(marker)] != marker.encode("ascii"):
        raise SystemExit("The saved-state panic format has no file backing")
    headers = list((ctx.tree / "build/xnu/ios-obj").glob("*/osfmk/DEVELOPMENT/assym.s"))
    if len(headers) != 1:
        raise SystemExit("Expected the linked kernel's generated exception offsets")
    field = "PC" if bounds else "ESR"
    offset = re.findall(rf"(?m)^#define SS64_{field}\s+(\d+)\s*$", headers[0].read_text())
    if len(offset) != 1:
        raise SystemExit(f"Expected the generated {field} offset in the saved state")
    # Darwin arm64 passes a pointer to the stack va_list. Argument 4 in this
    # specific format is the arm_saved_state_t* (the first field of arm_context_t).
    register_check = f"""
  adrp x8, saved_format
  add x8, x8, :lo12:saved_format
  cmp x0, x8
  b.ne 6f
  ldr x8, [x1]
  ldr x8, [x8, #24]
  ldr x12, [x8, #{int(offset[0])}]
"""
    references = {"saved_format": matches[0], "resume": resume_address}
    resume = f"6:\n  .inst {instruction:#x}\n  b resume\n"
    if bounds:
        low, high = [int(value, 0) for value in bounds.split(":")]
        if (low | high) & 3 or high <= low:
            raise SystemExit("The saved PC range needs ascending instruction-aligned bounds")
        count = min((high - low) // 4, 8)
        size = (high - low) // 4
        points = [low + 4 * (size * index // count) for index in range(count + 1)]
        buckets = [{"low": hex(start), "high": hex(end), "delay_seconds": 2 + 3 * index}
                   for index, (start, end) in enumerate(zip(points, points[1:]))]
        offsets = ", ".join(str(address - cave) for address in (low, high, *points[1:-1]))
        register_check += SELECT_PANIC_ADDRESS_DELAY.format(value="x12", thresholds=count - 1)
        resume += f"  .balign 8\nbounds:\n  .quad {offsets}\n"
        return register_check, references, resume, {"saved_pc_buckets": buckets, "other_delay_seconds": 26}
    classes = [(0x21, "kernel instruction abort"), (0x25, "kernel data abort"),
               (0x1c, "pointer authentication fault"), (0x0d, "branch target exception"),
               (0x26, "stack alignment fault"), (0x07, "floating-point/SIMD access trap"),
               (0x3c, "breakpoint trap")]
    delays = [{"exception_class": hex(value), "meaning": meaning, "delay_seconds": 2 + 3 * index}
              for index, (value, meaning) in enumerate(classes)]
    register_check += """
  ubfx x8, x12, #26, #6
  mov x3, #23
"""
    for item in delays:
        register_check += (f"  cmp x8, #{item['exception_class']}\n"
                           f"  mov x9, #{item['delay_seconds']}\n"
                           "  csel x3, x9, x3, eq\n")
    return register_check, references, resume, {"exception_classes": delays, "other_delay_seconds": 23}


def add_mmu_checkpoint(ctx, candidate, checkpoint, directory, panic_bounds=None):
    data = bytearray(candidate.read_bytes())
    probe = load_entry_probe(ctx, data)
    names = probe.rebase(candidate, data)
    if "_start_first_cpu" not in names:
        raise SystemExit("OPD2404 MMU checkpoint requires the verified bootstrap sequence")
    call_checkpoints = {
        "after-vm": ("_arm_init", "_arm_vm_init"),
        "after-console": ("_arm_init", "_PE_init_printf"),
        "after-timebase": ("_arm_init", "_cpu_timebase_init"),
        "before-vm-memory": ("_kernel_bootstrap", "_vm_mem_bootstrap"),
        "after-vm-pages": ("_vm_mem_bootstrap", "_vm_page_bootstrap"),
        "after-kmem": ("_vm_mem_bootstrap", "_kmem_init"),
        "after-kmem-startups": ("_vm_mem_bootstrap", "_kernel_startup_initialize_upto"),
        "after-vm-fault": ("_vm_mem_bootstrap", "_vm_fault_init"),
        "after-vm-memory": ("_kernel_bootstrap", "_vm_mem_bootstrap"),
        "after-iokit": ("_kernel_bootstrap_thread", "_PE_init_iokit"),
        "after-screen": ("_kernel_bootstrap_thread", "_initialize_screen"),
        "after-trust-cache": ("_kernel_bootstrap_thread", "_load_static_trust_cache"),
        "after-machine-lockdown": ("_kernel_bootstrap_thread", "_machine_lockdown"),
        "before-iokit-matching": ("_kernel_bootstrap_thread", "_PE_lockdown_iokit"),
        "after-iokit-matching": ("_kernel_bootstrap_thread", "_PE_lockdown_iokit"),
        "before-kperf": ("_kernel_bootstrap_thread", "_kperf_init_early"),
        "before-bsd": ("_kernel_bootstrap_thread", "_bsd_init"),
        "after-bsd-bufferinit": ("_bsd_init", "_bsd_bufferinit"),
        "after-bsd-pmgr": ("_bsd_init", "_sheng_pmgr_run"),
        "after-bsd-iokit-time": ("_bsd_init", "_IOKitInitializeTime"),
        "after-bsd-rtc-wait": ("_IOKitInitializeTime", "__ZN9IOService14waitForServiceEP12OSDictionaryP13mach_timespec"),
        "after-pmgr-original-load": ("_sheng_pmgr_run", "_OSKextLoadKextWithIdentifier"),
        "before-pmgr-nub-create": ("_sheng_pmgr_run", "_pad_original_pmgr_nub_create"),
        "after-pmgr-nub-create": ("_sheng_pmgr_run", "_pad_original_pmgr_nub_create"),
        "before-ufs-attach": ("_bsd_init", "_native_source_storage_start"),
        "after-ufs-attach": ("_bsd_init", "_native_source_storage_start"),
        "before-ufs-source-create": ("_native_source_storage_start", "_native_ufs_source_create"),
        "after-ufs-source-create": ("_native_source_storage_start", "_native_ufs_source_create"),
        "before-ufs-host-bringup": ("__ZN9NativeUfs9startRootEP9IOService", UFS_HOST_BRINGUP),
        "after-ufs-host-bringup": ("__ZN9NativeUfs9startRootEP9IOService", UFS_HOST_BRINGUP),
        "before-ufs-gpt-read": ("__ZN9NativeUfs9startRootEP9IOService", "__ZN12_GLOBAL__N_114findRootLayoutEPNS_10RootLayoutEPPKc"),
        "before-ufs-smmu": (UFS_HOST_BRINGUP, UFS_SMMU),
        "after-ufs-smmu": (UFS_HOST_BRINGUP, UFS_SMMU),
        "before-ufs-nop": (UFS_HOST_BRINGUP, "__ZN12_GLOBAL__N_17hostNopEv"),
        "after-ufs-nop": (UFS_HOST_BRINGUP, "__ZN12_GLOBAL__N_17hostNopEv"),
        "after-ufs-power-query": (UFS_HOST_BRINGUP, "__ZN12_GLOBAL__N_113hostQueryReadEhhPj"),
        "after-ufs-wake": (UFS_HOST_BRINGUP, UFS_SCSI),
        "after-ufs-tur": (UFS_HOST_BRINGUP, UFS_SCSI),
        "after-ufs-poll-arg": (UFS_HOST_BRINGUP, "_PE_parse_boot_argn"),
        "before-ufs-data-start": ("_native_source_storage_start", "_native_ufs_pad_start_data"),
        "after-mobile-graphics-load": ("_bsd_init", "_native_mobile_graphics_probe_checkpoint"),
        "after-display-metaclasses": ("_native_legacy_display_probe", "__ZN11OSMetaClass11postModLoadEPv"),
        "before-display-console-call": ("_native_legacy_display_probe", "_PE_current_console"),
        "before-display-console": ("_native_legacy_display_probe", "_PE_current_console"),
        "after-display-console": ("_native_legacy_display_probe", "_PE_current_console"),
        "before-display-allocation": ("_native_legacy_display_probe", "_native_legacy_display_allocate"),
        "after-display-allocation": ("_native_legacy_display_probe", "_native_legacy_display_allocate"),
        "display-vtable": ("_native_legacy_display_probe", "_native_legacy_display_allocate"),
        "after-display-class-size": ("_native_legacy_display_probe", "__ZNK11OSMetaClass12getClassSizeEv"),
        "after-display-first-metacast": ("_native_legacy_display_probe", "__ZNK15OSMetaClassBase8metaCastEPKc"),
        "after-early-display": ("_bsd_init", "_native_legacy_display_probe"),
        "before-late-display": ("_bsd_init", "_native_legacy_display_late_probe"),
        "after-late-display": ("_bsd_init", "_native_legacy_display_late_probe"),
        "before-root-selection": ("_bsd_init", "_IOFindBSDRoot"),
        "before-root-mount": ("_bsd_init", "_vfs_mountroot"),
        "after-root-mount": ("_bsd_init", "_vfs_mountroot"),
        "platform-uuid-crypto-state": ("__ZN16IOPlatformExpert5startEP9IOService",
                                       "__ZN16IOPlatformExpert28publishPlatformUUIDAndSerialEv"),
        "after-platform-mapper": ("__ZN16IOPlatformExpert5startEP9IOService",
                                  "__ZN8IOMapper17setMapperRequiredEb"),
        "after-platform-ranges": ("__ZN16IOPlatformExpert5startEP9IOService",
                                  "__ZN16IORangeAllocator9withRangeEyyjj"),
        "before-platform-install": ("__ZN16IOPlatformExpert5startEP9IOService",
                                     "__ZN9IOService11setPlatformEP16IOPlatformExpert"),
        "after-platform-install": ("__ZN16IOPlatformExpert5startEP9IOService",
                                   "__ZN9IOService11setPlatformEP16IOPlatformExpert"),
        "before-platform-notify-init": ("__ZN9IOService11setPlatformEP16IOPlatformExpert",
                                         "__ZN25IOSystemStateNotification10initializeEv"),
        "after-platform-notify-init": ("__ZN9IOService11setPlatformEP16IOPlatformExpert",
                                        "__ZN25IOSystemStateNotification10initializeEv"),
        "before-platform-notify-create": ("__ZN25IOSystemStateNotification10initializeEv",
                                           "__ZN9IOService27StateNotificationItemCreateEP8OSStringP12OSDictionaryPFiP15OSMetaClassBase5IORPCE"),
        "after-platform-notify-create": ("__ZN25IOSystemStateNotification10initializeEv",
                                          "__ZN9IOService27StateNotificationItemCreateEP8OSStringP12OSDictionaryPFiP15OSMetaClassBase5IORPCE"),
    }
    root_worker_checkpoints = {
        "platform-match-worker": ("__ZN9IOService14doServiceMatchEj", 0xD10203FF),
        "platform-probe-candidates": ("__ZN9IOService15probeCandidatesEP12OSOrderedSet", 0xD10543FF),
        "platform-start-candidate": ("__ZN9IOService14startCandidateEPS_", 0xD10243FF),
    }
    method_checkpoints = {
        "platform-entry": ("__ZN13ArmDTPlatform9configureEP9IOService", 0xD10203FF),
        "platform-pm-entry": ("__ZN16IOPlatformExpert25PMInstantiatePowerDomainsEv", 0xA9BE4FF4),
        "platform-power-domain-start": ("__ZN14IOPMrootDomain5startEP9IOService", 0xD10603FF),
        "display-synchronous-fault": ("_sleh_synchronous", 0xD10403FF),
        "display-startup-panic": ("_panic_trap_to_debugger", 0xD10683FF),
        "panic-format": ("_panic_trap_to_debugger", 0xD10683FF),
        "panic-fault": ("_panic_trap_to_debugger", 0xD10683FF),
        "panic-pc": ("_panic_trap_to_debugger", 0xD10683FF),
    }
    if checkpoint in call_checkpoints:
        caller, callee = call_checkpoints[checkpoint]
        # The first SCSI call in hostBringUp wakes the device WLUN. The
        # second submits TEST UNIT READY to LUN 0 on each retry.
        ordinal = {"after-ufs-tur": 2, "after-ufs-poll-arg": 5}.get(checkpoint, 1)
        call, _ = probe.find_call(data, probe.kernel_symbols(candidate), caller, callee, ordinal)
        address = call if checkpoint.startswith("before-") or checkpoint == "platform-uuid-crypto-state" else call + 4
    elif checkpoint in root_worker_checkpoints:
        symbol, saved_instruction = root_worker_checkpoints[checkpoint]
        entry = names[symbol]
        if struct.unpack_from("<II", data, probe.file_offset(entry)) != (0xD503237F, saved_instruction):
            raise SystemExit(f"Unexpected {checkpoint} entry sequence")
        address = entry + 4
    elif checkpoint == "platform-selected-driver":
        driver_entries = (("__ZN16IOPlatformExpert5startEP9IOService", 0xD10103FF, 3),
                          ("__ZN15IOPanicPlatform5startEP9IOService", 0xD100C3FF, 10))
        for symbol, stack_setup, delay in driver_entries:
            address = names[symbol]
            if struct.unpack_from("<II", data, probe.file_offset(address)) != (0xD503237F, stack_setup):
                raise SystemExit(f"Unexpected platform driver prologue for {symbol}")
    elif checkpoint in method_checkpoints:
        symbol, saved_instruction = method_checkpoints[checkpoint]
        entry = names[symbol]
        if struct.unpack_from("<II", data, probe.file_offset(entry)) != (0xD503237F, saved_instruction):
            raise SystemExit(f"Unexpected {checkpoint} entry sequence")
        # Retain the authenticated indirect-branch landing instruction.
        address = entry + 4
    elif checkpoint in ("ufs-host-guard", "ufs-host-return"):
        symbols = probe.kernel_symbols(candidate)
        start, end = probe.function_range(symbols, UFS_HOST_BRINGUP)
        if checkpoint == "ufs-host-guard":
            fail_call, _ = probe.find_call(data, symbols, UFS_HOST_BRINGUP, "___stack_chk_fail", 1)
            branches = []
            for va in range(start, end, 4):
                word = struct.unpack_from("<I", data, probe.file_offset(va))[0]
                if word & 0xFF00001F == 0x54000001:  # b.ne to __stack_chk_fail
                    displacement = ((word >> 5) & 0x7FFFF) ^ 0x40000
                    if va + (displacement - 0x40000) * 4 == fail_call:
                        branches.append(va)
            if len(branches) != 1:
                raise SystemExit("Expected one stack guard branch in OPD2404 UFS host initialization")
            address = branches[0]
        else:
            returns = [va for va in range(start, end, 4)
                       if struct.unpack_from("<I", data, probe.file_offset(va))[0] == 0xD65F0FFF]
            if len(returns) != 1:
                raise SystemExit("Expected one authenticated return in OPD2404 UFS host initialization")
            address = returns[0]
    elif checkpoint == "before-interrupts":
        call, _ = probe.find_call(data, probe.kernel_symbols(candidate), "_kernel_bootstrap_thread",
                                  "_kernel_startup_initialize_upto", 3)
        if struct.unpack_from("<I", data, probe.file_offset(call - 4))[0] != 0x52800240:
            raise SystemExit("Expected the STARTUP_SUB_EARLY_BOOT phase immediately before enabling interrupts")
        address = call + 4
    elif checkpoint == "cold-entry":
        address = names["_start_first_cpu"]
        if struct.unpack_from("<II", data, probe.file_offset(address)) != (0xD510109F, 0xD5034FDF):
            raise SystemExit("Unexpected OPD2404 cold entry register setup")
    elif checkpoint == "before-table-clear":
        start, end = names["_start_first_cpu"], names["common_start"]
        addresses = [address for address in range(start, end, 4)
                     if struct.unpack_from("<I", data, probe.file_offset(address))[0] == 0xF8008420]
        if len(addresses) != 1:
            raise SystemExit(f"Require one occurrence of the reviewed {checkpoint} instruction")
        address = addresses[0]
    elif checkpoint == "before-display-simd":
        start, end = probe.function_range(probe.kernel_symbols(candidate), "_native_legacy_display_probe")
        sites = [va + 4 for va in range(start, end - 8, 4)
                 if struct.unpack_from("<III", data, probe.file_offset(va)) ==
                 (0x910043E8, 0x6F00E400, 0x3D802100)]
        if len(sites) != 1:
            raise SystemExit("Expected the original SIMD initialization of PE_Video")
        address = sites[0]
    elif checkpoint in ("before-display-init", "after-display-init"):
        start, end = probe.function_range(probe.kernel_symbols(candidate), "_native_legacy_display_probe")
        sites = [va + 4 for va in range(start, end - 4, 4)
                 if struct.unpack_from("<II", data, probe.file_offset(va)) == (0xF2E87551, 0xD73F0931)]
        if len(sites) != 1:
            raise SystemExit("Expected one authenticated display init dispatch")
        address = sites[0] + (4 if checkpoint == "after-display-init" else 0)
    elif checkpoint not in ("bsd-pmgr-panic", "ufs-smmu-panic", "ufs-smmu-conflict"):
        address = {"bootstrap-tables": names["common_start"], "pre-mmu": probe.MMU_ENABLE_VA,
                   "early-mmu": probe.AFTER_MMU_VA}[checkpoint]
    if checkpoint == "cold-entry":
        # This checkpoint ends the run at the original entry branch target.
        # Put it there inline so it needs no second branch or literal read.
        offset = probe.file_offset(address)
        code = probe.assemble(TIMED_PSCI_RESET.format(register_check="", delay=3), address, {}, directory)
        if len(code) > probe.CAVE_SIZE or probe.file_offset(address + len(code) - 1) != offset + len(code) - 1:
            raise SystemExit("OPD2404 cold entry checkpoint exceeds its instruction window")
        data[offset:offset + len(code)] = code
        candidate.write_bytes(data)
        print(f"OPD2404 {checkpoint} PSCI checkpoint at {address:#x}")
        return
    cave = probe.unixthread_pc(data) + 4
    offset = probe.file_offset(cave)
    capacity = 0x100
    end = offset + capacity
    if len(data[offset:end]) != capacity or any(data[offset:end]):
        raise SystemExit("OPD2404 MMU checkpoint requires empty kernel entry padding")
    if checkpoint == "bsd-pmgr-panic":
        return add_pmgr_panic_checkpoint(probe, candidate, data, names, cave, capacity, directory)
    if checkpoint == "ufs-smmu-panic":
        return add_ufs_smmu_checkpoint(probe, candidate, data, names, cave, capacity, directory)
    if checkpoint == "ufs-smmu-conflict":
        return add_ufs_smmu_conflict_checkpoint(probe, candidate, data, names, cave, capacity, directory)
    if checkpoint == "platform-selected-driver":
        for index, (symbol, _, delay) in enumerate(driver_entries):
            destination = cave + index * 0x80
            source = TIMED_PSCI_RESET.format(register_check="", delay=delay)
            code = probe.assemble(source, destination, {}, directory)
            target = probe.file_offset(destination)
            if len(code) > 0x80 or probe.file_offset(destination + len(code) - 1) != target + len(code) - 1:
                raise SystemExit("Platform identification checkpoint exceeds the reserved padding")
            data[target:target + len(code)] = code
            address = names[symbol] + 4
            struct.pack_into("<I", data, probe.file_offset(address), probe.branch(address, destination))
        candidate.write_bytes(data)
        print("OPD2404 platform driver checkpoint: IOPlatformExpert=3s, IOPanicPlatform=10s")
        return
    # The relative branch works through the physical and kernel mappings.
    # Use registers only so neither a frame buffer nor a literal load is needed.
    register_check = CHECK_LIVE_MMU if checkpoint in ("early-mmu", "after-vm") else ""
    references = {}
    if checkpoint == "after-vm":
        register_check += CHECK_VM_PAGES
        references = {"vm_page_shift": names["_page_shift"], "vm_page_bytes": names["_page_size"]}
    elif checkpoint == "platform-uuid-crypto-state":
        register_check = SELECT_PLATFORM_CRYPTO_DELAY
        references = {"crypto_table": names["_g_crypto_funcs"]}
    elif checkpoint in ("after-platform-notify-create", "after-pmgr-original-load",
                        "after-display-metaclasses", "after-root-mount",
                        "after-ufs-nop", "after-ufs-power-query", "after-ufs-wake", "after-ufs-tur"):
        register_check = SELECT_CALL_RESULT_DELAY
    elif checkpoint == "after-ufs-poll-arg":
        load = struct.unpack_from("<I", data, probe.file_offset(address))[0]
        if load & 0xFFC003FF != 0xB94003E8:
            raise SystemExit("Expected the stack-local UFS polling argument load")
        register_check = f"  .inst {load:#x}\n" + SELECT_RETURN_PRESENT_DELAY.format(result="w8")
    elif checkpoint == "ufs-host-guard":
        register_check = """
  b.eq 3f
  mov x3, #10
3:
"""
    elif checkpoint == "ufs-host-return":
        register_check = SELECT_RETURN_PRESENT_DELAY.format(result="w0")
    elif checkpoint == "after-mobile-graphics-load":
        register_check = "  adrp x4, graphics_status\n  ldr w0, [x4, :lo12:graphics_status]\n" + SELECT_CALL_RESULT_DELAY
        references = {"graphics_status": names["_native_mobile_graphics_load_status"]}
    elif checkpoint == "before-display-simd":
        register_check = SELECT_DISPLAY_SIMD_DELAY
    elif checkpoint == "before-display-console":
        # PE_state_t starts with boolean_t followed by eight-byte-aligned PE_Video.
        setup = "  adrp x6, console_video\n  add x6, x6, :lo12:console_video\n"
        register_check = SELECT_DISPLAY_CONSOLE_DELAY.format(video_address=setup)
        references = {"console_video": names["_PE_state"] + 8}
    elif checkpoint == "after-display-console":
        # Decode ADD x0, sp, #imm from the reviewed PE_current_console call.
        video_arg = struct.unpack_from("<I", data, probe.file_offset(address - 8))[0]
        if video_arg & 0xFFC003FF != 0x910003E0:
            raise SystemExit("Expected a stack-local PE_Video argument")
        setup = f"  mov x3, #7\n  cbnz w0, 3f\n  add x6, sp, #{(video_arg >> 10) & 0xFFF}\n"
        register_check = SELECT_DISPLAY_CONSOLE_DELAY.format(video_address=setup)
    elif checkpoint in ("after-early-display", "before-late-display", "after-late-display"):
        # Stage 3 retains the initialized display; stage 10 publishes it.
        expected = 10 if checkpoint == "after-late-display" else 3
        register_check = SELECT_DISPLAY_STAGE_DELAY.format(expected=expected)
        references = {"display_stage": names["_native_legacy_stage"]}
    elif checkpoint in ("after-ufs-host-bringup", "after-display-allocation",
                        "after-display-first-metacast", "after-display-init"):
        result = "x0" if checkpoint in ("after-display-allocation", "after-display-first-metacast") else "w0"
        register_check = SELECT_RETURN_PRESENT_DELAY.format(result=result)
    elif checkpoint == "display-vtable":
        # Compare the actual signed entries against equivalently signed
        # addresses. A mismatch is never used as an indirect call target.
        sys.path.insert(0, str(ctx.tree / "kits/XnuPrelink"))
        from kc_image import Image
        vtable = names["__ZTV19NativeLegacyDisplay"] + 16
        fixups = Image(data).fixups()
        get_class = fixups.get(vtable + 0x38)
        init = fixups.get(vtable + 0x268)
        if get_class != (names["__ZNK19NativeLegacyDisplay12getMetaClassEv"], 1, 0, 0xFFFC, 1):
            raise SystemExit("Unexpected OPD2404 display getMetaClass chained pointer")
        if init is None or init[1:] != (1, 0, 0x43AA, 1):
            raise SystemExit("Unexpected OPD2404 display init chained pointer")
        register_check = SELECT_DISPLAY_VTABLE_DELAY
        references = {"display_vtable": vtable, "display_class": get_class[0], "display_init": init[0]}
    elif checkpoint == "after-bsd-pmgr":
        register_check = SELECT_PMGR_PUBLICATION_DELAY
        references = {"pmgr_observation": names["_pad_pmgr_observation"]}
    resume = ""
    if checkpoint in root_worker_checkpoints:
        register_check = CHECK_PLATFORM_ROOT_NUB
        references = {"root_nub": names["__ZL8gRootNub"], "resume": address + 4}
        # Leave every other service on its original matching path.
        resume = f"4:\n  .inst {saved_instruction:#x}\n  b resume\n"
    elif checkpoint == "display-synchronous-fault":
        symbols = probe.kernel_symbols(candidate)
        display_begin, display_end = probe.function_range(symbols, "_native_legacy_display_probe")
        console_begin, console_end = probe.function_range(symbols, "_PE_current_console")
        headers = list((ctx.tree / "build/xnu/ios-obj").glob("*/osfmk/DEVELOPMENT/assym.s"))
        if len(headers) != 1:
            raise SystemExit("Expected the linked kernel's generated exception offsets")
        pc_defs = [line.split() for line in headers[0].read_text().splitlines()
                   if line.startswith("#define SS64_PC ")]
        if len(pc_defs) != 1:
            raise SystemExit("Expected one saved PC offset in the exception record")
        register_check = SELECT_DISPLAY_FAULT_DELAY.format(saved_pc_offset=int(pc_defs[0][2], 0))
        references = {"display_begin": display_begin, "display_end": display_end,
                      "console_begin": console_begin, "console_end": console_end, "resume": address + 4}
        # Continue the original handler for exceptions outside the measured display routines.
        resume = f"6:\n  .inst {saved_instruction:#x}\n  b resume\n"
    elif checkpoint == "display-startup-panic":
        # Catch panics from every CPU. Leave debugger requests without a
        # panic message on their original path.
        register_check = SELECT_DISPLAY_PANIC_DELAY
        references = {"display_stage": names["_native_legacy_stage"], "resume": address + 4}
        resume = f"6:\n  .inst {saved_instruction:#x}\n  b resume\n"
    elif checkpoint == "panic-format":
        buckets = panic_format_buckets(ctx, data, panic_bounds)
        boundaries = [int(buckets[0]["low"], 16), int(buckets[-1]["high"], 16)]
        boundaries.extend(int(bucket["low"], 16) for bucket in buckets[1:])
        # Relative values keep working at the live kernel slide.
        offsets = ", ".join(str(boundary - cave) for boundary in boundaries)
        register_check = SELECT_PANIC_FORMAT_DELAY + SELECT_PANIC_ADDRESS_DELAY.format(
            value="x0", thresholds=len(buckets) - 1)
        references = {"resume": address + 4}
        resume = f"6:\n  .inst {saved_instruction:#x}\n  b resume\n  .balign 8\nbounds:\n  .quad {offsets}\n"
    elif checkpoint in ("panic-fault", "panic-pc"):
        register_check, references, resume, fault_detail = panic_fault_checkpoint(
            ctx, probe, data, address + 4, saved_instruction, cave, panic_bounds)
    # Calendar initialization may already have spent 30 seconds waiting for RTC.
    delay = 0 if checkpoint in ("after-bsd-iokit-time", "after-bsd-rtc-wait") else 3
    if checkpoint in ("display-synchronous-fault", "display-startup-panic", "panic-format", "panic-fault", "panic-pc"):
        source = PSCI_RESET_ENTRY + register_check + PSCI_RESET_LOOP + resume
    else:
        source = TIMED_PSCI_RESET.format(register_check=register_check, delay=delay) + resume
    code = probe.assemble(source, cave, references, directory)
    if len(code) > capacity or probe.file_offset(cave + len(code) - 1) != offset + len(code) - 1:
        raise SystemExit("OPD2404 MMU checkpoint exceeds the kernel entry padding")
    data[offset:offset + len(code)] = code
    struct.pack_into("<I", data, probe.file_offset(address), probe.branch(address, cave))
    candidate.write_bytes(data)
    print(f"OPD2404 {checkpoint} PSCI checkpoint at {address:#x}")
    if checkpoint == "display-startup-panic":
        return {"display_panic_reset_delays": {"before_display": 3, "metaclasses": 7,
                                               "object": 11, "init": 15, "late": 19}}
    if checkpoint == "panic-format":
        return {"panic_format_buckets": buckets, "panic_outside_range_delay_seconds": 26}
    if checkpoint in ("panic-fault", "panic-pc"):
        return fault_detail


def write_ufs_fat(stage, image, label, size_mib, trace_token=0):
    image.parent.mkdir(parents=True, exist_ok=True)
    partition_bytes = size_mib << 20
    trace_bytes = (1 << 20) if trace_token else 0
    volume_bytes = partition_bytes - trace_bytes
    with tempfile.TemporaryDirectory(dir=image.parent, prefix=".ufs-fat-") as directory:
        candidate = Path(directory) / "boot.fat"
        with candidate.open("xb") as target:
            target.truncate(volume_bytes)
        subprocess.run(["mkfs.fat", "-F", "32", "-S", "4096", "-n", label, "-i", "53484e47", candidate], check=True)
        env = dict(os.environ, MTOOLS_SKIP_CHECK="1", TZ="UTC")
        for entry in sorted(stage.iterdir()):
            subprocess.run(["mcopy", "-i", candidate, "-s", "-Q", "-m", entry, "::/"], env=env, check=True)
        if trace_token:
            with candidate.open("r+b") as target:
                target.truncate(partition_bytes)
                target.seek(volume_bytes)
                target.write(struct.pack("<8sQ", b"PADBTINI", trace_token))
        candidate.replace(image)


def prepare_direct_addon(runtime_dir, artifacts, addon, kernel, wifi, iris, compositor_options=()):
    codec = runpy.run_path(str(ROOT / "sources/UniXNU/scripts/addon-add-dir.py"))
    entries = codec["read"](addon) if addon else []
    files = {name: (mode, data) for name, mode, data in entries}
    if len(files) != len(entries):
        raise SystemExit("The OPD2404 addon has duplicate paths")
    if compositor_options:
        _, plugin = files.get("GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal", (None, b""))
        unsupported = [option for option in compositor_options if option.encode("ascii") + b"\0" not in plugin]
        if unsupported:
            raise SystemExit(f"The selected OPD2404 Metal binary does not implement {', '.join(unsupported)}")
    if wifi:
        from build_pad_wifi_addon import PREFIX
        firmware = artifacts.get("firmware", {})
        for name in ("board.bin", "regdb.bin", "amss.bin", "m3.bin"):
            record = firmware.get(name, {})
            _, contents = files.get(f"{PREFIX}/{name}", (None, b""))
            if (not contents or len(contents) != record.get("bytes") or
                    hashlib.sha256(contents).hexdigest() != record.get("sha256")):
                raise SystemExit(f"The selected addon is missing verified OPD2404 wireless firmware {name}")
    if not iris:
        return addon, None

    from stage_pad_iris_firmware import stage
    runtime_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=runtime_dir) as directory:
        folder = Path(directory)
        info = stage(folder, ROOT / "out/power-caihong/oneplus/vpu33_4v.mbn")
        entry = f"{info['firmware_prefix']}/{Path(info['file']).name}"
        with kernel.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as linked:
            if (linked.find(bytes.fromhex(info["sha256"])) < 0 or
                    linked.find(f"/private/var/ngpu/{entry}\0".encode()) < 0):
                raise SystemExit("The selected IRIS33 kernel was built for different firmware")
        firmware = (0o600, (folder / entry).read_bytes())
        if entry in files and files[entry] != firmware:
            raise SystemExit("The selected addon already has different IRIS33 firmware")
        files[entry] = firmware
        merged = [(name, mode, contents) for name, (mode, contents) in files.items()]
        pending = folder / "opd2404-iris33-addon.bin"
        codec["write"](pending, merged)
        if codec["read"](pending) != merged:
            raise SystemExit("The merged IRIS33 addon differs from its inputs")
        digest = hashlib.sha256(pending.read_bytes()).hexdigest()
        combined = runtime_dir / f"opd2404-iris33-addon-{digest}.bin"
        pending.replace(combined)
    return combined, dict(path=entry, sha256=info["sha256"], bytes=info["bytes"])


def build_direct(ctx, base, checkpoint, panic_bounds=None, graphics_console=False, ufs_poll=False, metal_runtime=None,
                 cpu_limit=None, kernel=None, bluetooth_encoding=None, report_dir=None, boot_image=None):
    if not ctx.config.get("XNU_OWNER_DATA_MOUNT"):
        raise SystemExit("This image-window payload uses an independent Data seed. "
                         "The physical APFS kernel requires native System and Preboot restore artifacts.")
    data_record = ROOT / "out/ufs-100g/unixnu-data.apfs.json"
    data = json.loads(data_record.read_text())
    if not data["direct_ufs_partition"] or data["image_bytes"] != 82 << 30:
        raise SystemExit("Direct UFS needs the prepared 82 GiB Data partition")
    if ctx.config.get("XNU_OWNER_DATA_VOLUME_UUID", "").upper() != data["volume_uuid"]:
        raise SystemExit("The direct UFS kernel and APFS Data UUIDs differ")
    staged_kernel = kernel is None
    if staged_kernel:
        kernel = ctx.work / "kernel/kernel.macho"
    with kernel.open("rb") as stream:
        base_hash = hashlib.file_digest(stream, "sha256").hexdigest()
    if staged_kernel:
        build = json.loads((ctx.work / "kernel/kernel.json").read_text())
        if base_hash != build["candidate_sha256"]:
            raise SystemExit("The staged kernel differs from its link record")
    bootstrap = inspect_native_bootstrap(ctx, kernel)
    symbols = subprocess.check_output(["llvm-nm", "--defined-only", kernel], text=True)
    symbol_names = {line.split()[-1] for line in symbols.splitlines() if line.strip()}
    if not any(line.endswith(" _native_ufs_pad_start_data") for line in symbols.splitlines()):
        raise SystemExit("The linked kernel has no direct OPD2404 UFS Data provider")
    if not any(line.endswith(" _native_ufs_pad_volume") for line in symbols.splitlines()):
        raise SystemExit("The linked kernel cannot resolve the OPD2404 APFS Data volume")
    if "opd2404-a750-gmu-dma=1" in ctx.board["payload"]["kernel_args"] and not any(
            line.endswith(" _ArmSmmu4KAttachStreams") for line in symbols.splitlines()):
        raise SystemExit("The linked kernel does not include the A750 GMU DMA context objects")
    if "opd2404-a750-gmu-firmware=1" in ctx.board["payload"]["kernel_args"] and not any(
            line.endswith(" _ShengGmuLoadAndStartHfi") for line in symbols.splitlines()):
        raise SystemExit("The linked kernel does not include the A750 GMU firmware loader")
    if "opd2404-a750-hfi-start=1" in ctx.board["payload"]["kernel_args"] and not any(
            line.endswith(" _ShengGmuBuildStartup") for line in symbols.splitlines()):
        raise SystemExit("The linked kernel does not include the A750 HFI startup vote builder")
    if "opd2404-a750-gpu-dma=1" in ctx.board["payload"]["kernel_args"] and not any(
            line.endswith(" _pad_a750_sqe_image_size") for line in symbols.splitlines()):
        raise SystemExit("The linked kernel does not include the original A750 SQE image")
    if "opd2404-a750-cp=1" in ctx.board["payload"]["kernel_args"] and not any(
            "NativeAdrenoCpInit3run" in line for line in symbols.splitlines()):
        raise SystemExit("The linked kernel does not include the A750 CP startup path")
    if "opd2404-a750-zap=1" in ctx.board["payload"]["kernel_args"] and not any(
            line.endswith(" _pad_a750_zap_image_size") for line in symbols.splitlines()):
        raise SystemExit("The linked kernel does not include the original signed A750 ZAP image")
    if "opd2404-a750-client-vm=1" in ctx.board["payload"]["kernel_args"] and not any(
            line.endswith(" _NativeAdrenoGpuContextBringup") for line in symbols.splitlines()):
        raise SystemExit("The linked kernel does not include the A750 client VM")
    if "opd2404-a750-graphics=1" in ctx.board["payload"]["kernel_args"] and not all(
            any(line.endswith(" " + symbol) for line in symbols.splitlines())
            for symbol in ("_native_adreno_publish", "_native_adreno_accelerator_allocate")):
        raise SystemExit("The linked kernel does not include the OPD2404 Metal accelerator")
    trace = checkpoint in ("boot-trace", "graphics-console-trace")
    if trace and not any(line.endswith(" _native_ufs_pad_start_boot_trace") for line in symbols.splitlines()):
        raise SystemExit("The linked kernel has no OPD2404 Boot trace provider")

    from pad_12g_memory import HANDOFF_BASE, verified_memory_and_cpu_count
    banks, cpu_count = verified_memory_and_cpu_count()
    low = min(start for start, size in banks)
    upper_start = min(start for start, size in banks if start >= 1 << 32)
    high = max(start + size for start, size in banks)
    old_generate = devicetree.generate
    initial_base = HANDOFF_BASE
    initial_size = dict(banks)[initial_base]
    board_defaults = ctx.board.get("adt", {}).get("defaults", {}).get("u32", {})
    if board_defaults.get("opd2404-panel-vfp-trace") == 1 and (
            board_defaults.get("opd2404-panel-register-trace") != 2 or
            b"OPD2404 VFP: stage=" not in kernel.read_bytes()):
        raise SystemExit("The OPD2404 VFP trace requires the timing-only probe in the selected kernel")
    if board_defaults.get("opd2404-display-frame-timing") == 1 and (
            "opd2404-a750-graphics=1" not in ctx.board["payload"]["kernel_args"] or
            b"CaihongFrameTiming\0" not in kernel.read_bytes()):
        raise SystemExit("The selected OPD2404 kernel and arguments must include board display timing")
    if board_defaults.get("opd2404-gpu-idle-thermal") == 1 and (
            board_defaults.get("opd2404-gpu-stock-dvfs") != 1 or
            b"opd2404-gpu-idle-thermal\0" not in kernel.read_bytes()):
        raise SystemExit("The selected OPD2404 kernel must include the optional GPU idle thermal policy")
    if board_defaults.get("opd2404-gpu-cache-unroll") == 1 and (
            "opd2404-a750-graphics=1" not in ctx.board["payload"]["kernel_args"] or
            b"opd2404-gpu-cache-unroll\0" not in kernel.read_bytes()):
        raise SystemExit("The selected OPD2404 kernel and arguments must include GPU cache-loop unrolling")
    wifi = board_defaults.get("opd2404-wifi-pcie") == 4
    iris = "_opd2404_iris33_start" in symbol_names
    if board_defaults.get("opd2404-iris-dma32") == 1 and (
            not iris or b"opd2404-iris-dma32\0" not in kernel.read_bytes()):
        raise SystemExit("The selected OPD2404 kernel must provide the IRIS PAS DMA32 option")
    if wifi and ("_opd2404_wifi_start" not in symbol_names or not metal_runtime):
        raise SystemExit("ath12k requires the selected kernel to provide Wi-Fi and a matching wireless addon")
    if board_defaults.get("opd2404-backlight-service") == 1 and "_opd2404_backlight_service_start" not in symbol_names:
        raise SystemExit("The selected kernel has no OPD2404 CoreBrightness service")
    if board_defaults.get("opd2404-gop-scanline-poll") == 1 and "_opd2404_latch_poll" not in symbol_names:
        raise SystemExit("The selected kernel lacks the OPD2404 scanline polling support")
    if board_defaults.get("opd2404-gop-bulk-flush") == 1 and (
            "opd2404-a750-graphics=1" not in ctx.board["payload"]["kernel_args"] or not {
                "_opd2404_try_flush_poc", "_opd2404_gop_flush_stats"} <= symbol_names):
        raise SystemExit("OPD2404 60 Hz bulk cache maintenance requires the board cache hook and active native graphics")
    if board_defaults.get("opd2404-display-fence-wake") == 1 and (
            "opd2404-a750-graphics=1" not in ctx.board["payload"]["kernel_args"] or not {
                "_opd2404_display_fence_wake_requested", "_native_adreno_publish",
                "_native_adreno_fences_detail"} <= symbol_names):
        raise SystemExit("OPD2404 60 Hz software fence wake requires display support and active native A750 graphics")
    if board_defaults.get("opd2404-touch-idle") == 1 and "_opd2404_touch_display_changed" not in symbol_names:
        raise SystemExit("The selected kernel lacks OPD2404 touch state notifications")
    if board_defaults.get("opd2404-cpu-tablet-tail") == 1 and (
            "opd2404-a750-graphics=1" not in ctx.board["payload"]["kernel_args"] or not {
                "_opd2404_cpufreq_policy_report", "_native_adreno_method_stats"} <= symbol_names):
        raise SystemExit("The OPD2404 tablet CPU policy requires active A750 submission telemetry")
    if board_defaults.get("opd2404-cpu-l3-demand") == 1 and (
            board_defaults.get("opd2404-cpu-tablet-tail") != 1 or
            b"opd2404-cpu-l3-demand\0" not in kernel.read_bytes()):
        raise SystemExit("The selected OPD2404 kernel requires tablet CPU and L3 demand policies")
    if "opd2404-edge-weighted-spill=1" in ctx.board["payload"]["kernel_args"] and (
            "armcpu-edge=1" not in ctx.board["payload"]["kernel_args"] or
            b"opd2404-edge-weighted-spill\0" not in kernel.read_bytes()):
        raise SystemExit("The selected OPD2404 kernel lacks weighted Edge cluster overflow")
    if board_defaults.get("opd2404-thermal-trace") == 1 and not {
            "_opd2404_thermal_trace_report", "_opd2404_thermal_report"} <= symbol_names:
        raise SystemExit("The selected kernel lacks OPD2404 thermal trace support")
    if ("opd2404-efi-memory-audit" in ctx.board.get("adt", {}).get("chosen", {}).get("bytes", {}) and
            "_opd2404_efi_memory_audit_report" not in symbol_names):
        raise SystemExit("The selected kernel lacks OPD2404 EFI memory audit export")
    if board_defaults.get("opd2404-dpu-no-overlap") == 1 and not {
            "_opd2404_dpu_overlap_mode", "_opd2404_dpu_overlap_disabled_for_boot"} <= symbol_names:
        raise SystemExit("The selected kernel lacks boot-time control of OPD2404 DPU swap overlap")
    if "platform-sleep=1" in ctx.board["payload"]["kernel_args"] and "_opd2404_platform_sleep_start" not in symbol_names:
        raise SystemExit("The selected kernel has no OPD2404 platform sleep provider")
    bluetooth_ready = wifi and "_opd2404_bluetooth_start" in symbol_names
    if bluetooth_ready and bluetooth_encoding is None:
        bluetooth_encoding = 3  # Native macOS 26C5035r UART transport.
    stock_bt_address = "_opd2404_bluetooth_read_public_address" in symbol_names

    def direct_adt(*args, **kwargs):
        encoded = old_generate(*args, **kwargs)
        # The DRAM envelope identifies addresses only. DarwinBoot excludes
        # gaps and firmware-owned pages from the upper window and the low runs.
        for name, old, value in ((b"dram-base", initial_base, low),
                                 (b"dram-size", initial_size, high - low),
                                 (b"darwinboot-memory-size", initial_size, high - upper_start)):
            before = struct.pack("<32sIQ", name, 8, old)
            if encoded.count(before) != 1:
                raise SystemExit(f"Unexpected generated ADT record {name.decode()}")
            encoded = encoded.replace(before, struct.pack("<32sIQ", name, 8, value), 1)
        encoded = bytearray(encoded)
        from pad_adt_identity import add_board_serial_number, add_board_soc_name, add_board_syscfg_v2
        add_board_serial_number(encoded)
        add_board_syscfg_v2(encoded)
        add_board_soc_name(encoded)
        if bluetooth_ready:
            from build_pad_bluetooth import add_bluetooth_properties
            add_bluetooth_properties(encoded, encoding=bluetooth_encoding, use_stock_address=stock_bt_address)
        encoded = bytes(encoded)
        return encoded

    def check_direct_data(_ctx, ramdisk):
        if ramdisk is not None:
            raise SystemExit("Direct UFS boot cannot carry a Data RAM disk")

    ctx.board["payload"]["size_mib"] = 1024
    ctx.board["payload"]["timeout"] = 3
    ctx.board["payload"]["adt"].update(owned_memory_excluded_ranges=64, owned_memory_outside_ranges=64)
    if checkpoint == "graphics-console-trace":
        ctx.board["payload"]["adt"]["loader_inputs"] = True
    ctx.board["payload"]["kernel_args"] += ["data-persist=2"]
    if ufs_poll:
        ctx.board["payload"]["kernel_args"].append("opd2404-ufs-poll=1")
    platform_stages = {"platform-configure": 1, "platform-registered": 5}
    if checkpoint in platform_stages:
        ctx.board["payload"]["kernel_args"].append(f"platform-stage={platform_stages[checkpoint]}")
    trace_token = 0
    if trace:
        trace_token = int.from_bytes(os.urandom(8), "little") or 1
        ctx.board["payload"]["kernel_args"].append("opd2404-boot-trace=1")
    if graphics_console or checkpoint == "graphics-console-trace":
        ctx.board["payload"]["kernel_args"] = [arg for arg in ctx.board["payload"]["kernel_args"]
                                                if not arg.startswith("vc-text=")]
    runtime_dir = ctx.work / "runtime"
    ctx.args.owner_trust_cache = str(runtime_dir / "profile-trust.bundle")
    ctx.args.gpu_addon = None
    artifacts = {}
    if metal_runtime:
        artifacts = json.loads(metal_runtime.read_text())
        for artifact, argument in (("addon", "gpu_addon"), ("owner_trust", "owner_trust_cache")):
            record = artifacts[artifact]
            path = ROOT / record["path"]
            with path.open("rb") as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != record["sha256"]:
                    raise SystemExit(f"The staged Linux Metal {artifact} differs from its build record")
            setattr(ctx.args, argument, str(path))
    iris_firmware = None
    compositor_options = [option for option in ("ca-triple-buffer=1", "ca-free-wakeup=1")
                          if option in ctx.board["payload"]["kernel_args"]]
    if wifi or iris or compositor_options:
        addon, iris_firmware = prepare_direct_addon(runtime_dir, artifacts, ctx.args.gpu_addon, kernel, wifi, iris,
                                                  compositor_options)
        ctx.args.gpu_addon = str(addon)
    if ctx.args.gpu_addon:
        ctx.board["payload"]["kernel_args"].append("gpu-addon=1")
    devicetree.generate = direct_adt
    payload.check_data_input = check_direct_data
    def write_direct_volume(stage, image, label, size_mib):
        write_ufs_fat(stage, image, label, size_mib, trace_token)

    payload.write_volume = write_direct_volume
    cli.prepare(ctx, ["payload"])
    payload.begin_build(ctx)
    checkpoint_detail = None
    if checkpoint and not trace and checkpoint not in platform_stages:
        with tempfile.TemporaryDirectory(dir=ctx.work, prefix="entry-check-") as directory:
            candidate = Path(directory) / "kernel.macho"
            shutil.copyfile(kernel, candidate)
            if checkpoint == "kernel-entry":
                subprocess.run([sys.executable, ctx.tree / "scripts/patch-xnu-entry-probe.py", candidate,
                                "--watchdog-wait", "--reset-delay", "3"], check=True)
            else:
                checkpoint_detail = add_mmu_checkpoint(ctx, candidate, checkpoint, Path(directory), panic_bounds)
            image = payload.build(ctx, candidate)
    else:
        image = payload.build(ctx, kernel)
    payload.finish_build(ctx)
    install_dir = ROOT / "out/ufs-100g"
    target = boot_image or install_dir / (f"unixnu-boot-{checkpoint}.fat" if checkpoint else "unixnu-boot.fat")
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target.parent) as directory:
        temporary = Path(directory) / target.name
        try:
            os.link(image.resolve(), temporary)
        except OSError as error:
            if error.errno != errno.EXDEV:
                raise
            shutil.copyfile(image, temporary)
        temporary.replace(target)
    root_image = base / "storage/userdata/userdata-root.img"
    root_target = install_dir / "unixnu-root.img"
    if not root_target.exists():
        os.link(root_image.resolve(), root_target)
    elif not root_target.samefile(root_image):
        raise SystemExit("Unexpected existing UFS root image")
    report = dict(boot=str(target), root=str(root_target), data=data["output"],
                  serial=json.loads((ROOT / "device.json").read_text())["adb_serial"],
                  memory_window_bytes=high - upper_start, memory_envelope=[low, high],
                  cpu_count=cpu_count, configured_cpu_count=cpu_limit or cpu_count,
                  android_ramdisk_included=False, data_ramdisk_included=False,
                  device_writes_performed=False, checkpoint=checkpoint, bootstrap=bootstrap,
                  base_kernel_sha256=base_hash,
                  payload=json.loads(payload.paths(ctx)[2].read_text()))
    if ctx.config.get("XNU_NATIVE_LEGACY_DISPLAY"):
        report["gop_reference"] = {
            "record": "evidence/direct-ufs-gop-device.json",
            "scope": "GOP handoff on the upstream reference unit",
            "bound_stock_splash_bounds_match": True,
            "bound_uefi_handoff_observed_by_build": False,
        }
    if bluetooth_ready:
        report["bluetooth_transport_encoding"] = bluetooth_encoding
    if iris_firmware:
        report["iris33_firmware"] = iris_firmware
    if checkpoint_detail:
        report.update(checkpoint_detail)
    if metal_runtime:
        packed_runtime = metal_runtime.resolve()
        if iris_firmware:
            addon = Path(ctx.args.gpu_addon).resolve()
            artifacts["addon"] = dict(path=str(addon), sha256=report["payload"]["gpu_addon_sha256"],
                                      bytes=addon.stat().st_size)
            artifacts["iris33_firmware"] = iris_firmware
            runtime_json = json.dumps(artifacts, indent=2) + "\n"
            digest = hashlib.sha256(runtime_json.encode()).hexdigest()
            packed_runtime = runtime_dir / f"opd2404-iris33-runtime-{digest}.json"
            with tempfile.TemporaryDirectory(dir=runtime_dir) as directory:
                pending = Path(directory) / packed_runtime.name
                pending.write_text(runtime_json)
                pending.replace(packed_runtime)
        report["metal_runtime"] = str(packed_runtime.resolve())
    if ctx.board["payload"].get("text_fixups"):
        report["text_fixups"] = ctx.board["payload"]["text_fixups"]
    if trace:
        report["boot_trace"] = {"offset_bytes": (1024 - 1) << 20, "bytes": 1 << 20,
                                "token": f"{trace_token:016x}"}
    report_name = f"direct-ufs-{checkpoint or 'payload'}-build.json"
    output = report_dir or ROOT / "evidence"
    output.mkdir(parents=True, exist_ok=True)
    (output / report_name).write_text(json.dumps(report, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--report-dir", type=Path, help="Destination for the direct UFS payload record")
    parser.add_argument("--work-dir", type=Path, help="Use the selected candidate's native kernel/configuration tree")
    parser.add_argument("--boot-image", type=Path, help="Write the direct UFS boot file at this candidate path")
    parser.add_argument("--ipi-evidence", type=Path, default=ROOT / "evidence/opd2404-ipi-inputs.json",
                        help="Interrupt routes captured from the bound tablet")
    parser.add_argument("--direct-ufs", action="store_true", help="Build the 100 GiB direct UFS installation files")
    parser.add_argument("--kernel-from-boot", type=Path, metavar="RUN",
                        help="Repackage the kernel from a previously verified OPD2404 desktop boot")
    parser.add_argument("--graphics-console", action="store_true",
                        help="Use XNU graphics console mode for a direct UFS checkpoint")
    parser.add_argument("--ufs-poll", action="store_true",
                        help="Use polled UFS completions for a direct UFS boot")
    cpu = parser.add_mutually_exclusive_group()
    cpu.add_argument("--single-cpu", action="store_const", const=1, dest="cpu_limit",
                     help="Limit a direct UFS diagnostic boot to the primary CPU")
    cpu.add_argument("--cpu-count", type=int, choices=range(1, 9), dest="cpu_limit", metavar="COUNT",
                     help="Limit a direct UFS diagnostic boot to COUNT CPUs and enable startup IPIs for SMP")
    parser.add_argument("--spi-ipis", action="store_true",
                        help="Use the existing ArmCpu software-pended SPI route for a direct UFS SMP boot")
    parser.add_argument("--desktop-window", type=int, nargs="?", const=90, metavar="SECONDS",
                        help="Refresh the OPD2404 diagnostic handoff watchdog for 90 seconds by default")
    parser.add_argument("--scanout-capture", action="store_true",
                        help="Preserve a reduced image of the actual GOP scanout in the Boot trace")
    parser.add_argument("--desktop-metrics-only", action="store_true",
                        help="Keep the resident Boot trace counters and panic record without framebuffer or user stack sampling")
    parser.add_argument("--pogo-keyboard", action="store_true",
                        help="Enable the physical tinno keyboard on OPD2404 QUP1 SE7")
    parser.add_argument("--pogo-active-watchdog", type=int, choices=(16, 100), metavar="{16,100}",
                        help="Measure the wired Pogo active receive watchdog at 100 ms or qualify 16 ms")
    parser.add_argument("--touch-transport", action="store_true",
                        help="Inspect the OPD2404 touch SPI engine and pins during macOS startup")
    parser.add_argument("--touch-idle", action="store_true",
                        help="Use a slower touch watchdog when hardware interrupts and state notifications are available")
    parser.add_argument("--cpu-tablet-tail", action="store_true",
                        help="Shorten isolated GPU-triggered CPU frequency holds while preserving interactive and sustained work")
    parser.add_argument("--cpu-l3-demand", action="store_true",
                        help="Hold peak shared L3 for real input or busy performance domains")
    parser.add_argument("--edge-weighted-spill", action="store_true",
                        help="Qualify weighted overflow from saturated performance cores to efficiency cores")
    parser.add_argument("--thermal-trace", action="store_true",
                        help="Record board temperatures and macOS thermal pressure with CPU load and clocks")
    parser.add_argument("--efi-memory-audit", action="store_true",
                        help="Reserve space for a compatible board loader to export raw final EFI memory descriptors")
    parser.add_argument("--power-button-wake", action="store_true",
                        help="Request display wake on a physical OPD2404 power key press")
    parser.add_argument("--backlight-ui", action="store_true",
                        help="Publish the dual-KTZ8866 backlight to CoreBrightness (macOS brightness slider and keys)")
    parser.add_argument("--platform-sleep", type=int, nargs="?", const=0, metavar="WAKE_AFTER",
                        help="Enable macOS platform sleep with the power key as wake source; wake after WAKE_AFTER seconds when given")
    parser.add_argument("--drop-boot-arg", action="append", default=[], metavar="NAME",
                        help="Drop a kernel argument by name; repeat for each, to stay inside the 1000-byte command line")
    parser.add_argument("--capture-at", type=int, help="Keep an unlocked desktop frame at this second of the trace")
    parser.add_argument("--wifi-pcie", type=int, choices=(1, 2, 3, 4), nargs="?", const=1, help="Observe PCIe0 (1), enumerate the WCN7850 (2), prepare its isolated DMA arena (3), or start ath12k (4)")
    parser.add_argument("--wifi-join", action="store_true", help="Request association to the temporary network in the qualification addon")
    parser.add_argument("--panel-120hz", action="store_true", help="Request the stock 120 Hz CSOT mode from the board display driver")
    parser.add_argument("--dpu-vblank", action="store_true", help="Use the stock display interrupt for direct scanout and compositor timing")
    parser.add_argument("--display-frame-timing", action="store_true",
                        help="Record bounded frame timing histograms in the board display IORegistry")
    parser.add_argument("--display-fence-wake", action="store_true",
                        help="Wake the 60 Hz display workloop when the A750 retires the pending swap fence")
    parser.add_argument("--gop-scanline-poll", action="store_true",
                        help="Reduce latch polling when both display links use the confirmed stock 60 Hz timing")
    parser.add_argument("--gop-bulk-flush", action="store_true",
                        help="Batch source cache maintenance for stock 60 Hz CPU scanout")
    parser.add_argument("--gpu-system-cache", action="store_true", help="Use the stock LLCC GPU slice after validating its configuration")
    parser.add_argument("--turnip-render", choices=("sysmem", "gmem"),
                        help="Select an existing Turnip render path for the Metal runtime")
    parser.add_argument("--gpu-average-bw", action="store_true", help="Apply the stock average-bandwidth vote if the GMU supports it")
    parser.add_argument("--gpu-stock-dvfs", action="store_true",
                        help="Allow stock common A750 clock levels after GMU battery-current limiting is acknowledged")
    parser.add_argument("--gpu-idle-thermal", action="store_true",
                        help="Reuse cool A750 thermal samples for up to 64 ms while the GPU is idle at its stock floor")
    parser.add_argument("--gpu-cache-unroll", action="store_true",
                        help="Qualify four cache operations per loop iteration on the board A750 path")
    parser.add_argument("--iris-dma32", action="store_true",
                        help="Qualify the IRIS firmware metadata allocation below 4 GiB")
    parser.add_argument("--triple-buffer", action="store_true",
                        help="Enable the signed Metal driver's compositor buffering option for direct scanout")
    parser.add_argument("--free-wakeup", action="store_true",
                        help="Use the signed Metal driver's 120 Hz compositor wakeup policy")
    parser.add_argument("--dpu-scanout", type=int, choices=(1, 2),
                        help="Map the inherited panel buffers (1) or also scan eligible IOSurfaces directly (2)")
    parser.add_argument("--dpu-no-overlap", action="store_true",
                        help="Boot 60 Hz direct scanout with early swap overlap disabled")
    panel_trace = parser.add_mutually_exclusive_group()
    panel_trace.add_argument("--panel-register-trace", action="store_true",
                             help="Record the inherited panel pipeline from a separate XNU thread")
    panel_trace.add_argument("--panel-timing-trace", action="store_true",
                             help="Record the inherited dual-link panel timings without programming display registers")
    parser.add_argument("--panel-vfp-trace", action="store_true",
                        help="Measure a bounded common VFP interval with the read-only panel timing trace")
    parser.add_argument("--stay-in-macos", action="store_true",
                        help="Continue servicing the watchdog after the logged-in desktop presents a frame")
    parser.add_argument("--observe-a750-clocks", action="store_true",
                        help="Record the board's A750 clock and power status in the Boot trace")
    parser.add_argument("--activate-a750-cx", action="store_true",
                        help="Vote for the original A750 CX supply level and bring up the CX power domain")
    parser.add_argument("--observe-a750-smmu", action="store_true",
                        help="Enable the A750 SMMU clocks after CX starts and record its global registers")
    parser.add_argument("--survey-a750-dma", action="store_true",
                        help="Record existing A750 GPU SMMU stream and context bank registers")
    parser.add_argument("--start-a750-gmu-clocks", action="store_true",
                        help="Vote for the A750 MX supply and start the original 260 MHz GMU clock")
    parser.add_argument("--program-a750-gmu-dma", action="store_true",
                        help="Allocate and configure the GMU's isolated SMMU context before firmware start")
    parser.add_argument("--boot-a750-gmu-firmware", action="store_true",
                        help="Load the bound A750 GMU firmware after qualifying its clocks and DMA context")
    parser.add_argument("--start-a750-hfi", action="store_true",
                        help="Exchange startup commands after the original A750 GMU and HFI controller are ready")
    parser.add_argument("--observe-a750-gx", action="store_true",
                        help="Record the GMU's GX power response to the original lowest operating point and OOB request")
    parser.add_argument("--prepare-a750-gpu-dma", action="store_true",
                        help="Prepare the normal A750 command processor's DMA context and verified SQE image")
    parser.add_argument("--start-a750-cp", action="store_true",
                        help="Start the A750 SQE and submit the first command processor initialization packet")
    parser.add_argument("--load-a750-zap", action="store_true",
                        help="Authenticate the original A750 ZAP firmware and run a fenced command after CP startup")
    parser.add_argument("--a750-native-bo", action="store_true",
                        help="Run a fenced command through a native XNU GPU buffer after ZAP authentication")
    parser.add_argument("--a750-client-vm", action="store_true",
                        help="Use the native A750 per-process GPU address space for the first private GPU buffer")
    parser.add_argument("--a750-graphics", action="store_true",
                        help="Publish the native A750 accelerator for the original macOS Metal runtime")
    parser.add_argument("--a750-metal-runtime", type=Path,
                        help="Use a verified Linux AdrenoMetal addon and its matching owner trust bundle")
    parser.add_argument("--a750-metal-flow", type=int, choices=range(4),
                        help="Select AdrenoMetal's render lowering and commit submission flags")
    parser.add_argument("--a750-metal-telemetry", action="store_true",
                        help="Enable the project's GPU diagnostics, including WindowServer's Metal surface refusal table")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--checkpoint", choices=("cold-entry", "after-vm", "after-console", "after-timebase",
                                                "before-vm-memory", "after-vm-pages", "after-kmem", "after-kmem-startups",
                                                "after-vm-fault", "after-vm-memory", "after-iokit", "before-interrupts",
                                                "after-screen", "after-trust-cache", "after-machine-lockdown",
                                                "before-iokit-matching", "after-iokit-matching", "before-kperf", "before-bsd",
                                                "after-bsd-bufferinit", "after-bsd-pmgr", "after-bsd-iokit-time",
                                                "after-bsd-rtc-wait", "bsd-pmgr-panic",
                                                "after-pmgr-original-load", "before-pmgr-nub-create", "after-pmgr-nub-create",
                                                "before-ufs-attach", "after-ufs-attach", "before-ufs-source-create",
                                                "after-ufs-source-create", "before-ufs-host-bringup", "after-ufs-host-bringup",
                                                "before-ufs-smmu", "after-ufs-smmu", "ufs-smmu-panic", "ufs-smmu-conflict",
                                                "before-ufs-nop", "after-ufs-nop", "after-ufs-power-query",
                                                "after-ufs-wake", "after-ufs-tur", "after-ufs-poll-arg",
                                                "ufs-host-guard", "ufs-host-return",
                                                "before-ufs-data-start", "after-mobile-graphics-load",
                                                "before-ufs-gpt-read",
                                                "after-display-metaclasses", "before-display-simd",
                                                "before-display-console-call", "before-display-console", "after-display-console",
                                                "display-synchronous-fault", "display-startup-panic", "panic-fault",
                                                "before-display-allocation",
                                                "after-display-allocation", "after-early-display",
                                                "display-vtable", "after-display-class-size", "after-display-first-metacast",
                                                "before-display-init", "after-display-init",
                                                "before-late-display", "after-late-display",
                                                "before-root-selection",
                                                "before-root-mount", "after-root-mount",
                                                "platform-configure",
                                                "platform-registered", "platform-entry",
                                                "platform-uuid-crypto-state", "platform-match-worker",
                                                "platform-probe-candidates", "platform-start-candidate",
                                                "platform-selected-driver", "platform-pm-entry",
                                                "platform-power-domain-start", "after-platform-mapper",
                                                "after-platform-ranges", "before-platform-install",
                                                "after-platform-install", "before-platform-notify-init",
                                                "after-platform-notify-init", "before-platform-notify-create",
                                                "after-platform-notify-create"),
                      help="Build a direct UFS payload that resets at the selected checkpoint")
    mode.add_argument("--early-mmu-check", action="store_const", const="early-mmu", dest="checkpoint",
                      help="Build a direct UFS payload that resets after enabling the MMU")
    mode.add_argument("--pre-mmu-check", action="store_const", const="pre-mmu", dest="checkpoint",
                      help="Build a direct UFS payload that resets immediately before enabling the MMU")
    mode.add_argument("--bootstrap-tables-check", action="store_const", const="bootstrap-tables", dest="checkpoint",
                      help="Build a direct UFS payload that resets after constructing the bootstrap tables")
    mode.add_argument("--before-table-clear-check", action="store_const", const="before-table-clear", dest="checkpoint",
                      help="Build a direct UFS payload that resets before the first write to the table pool")
    mode.add_argument("--kernel-entry-check", action="store_const", const="kernel-entry", dest="checkpoint",
                      help="Build a direct UFS payload that resets at kernel entry")
    mode.add_argument("--boot-trace", action="store_const", const="boot-trace", dest="checkpoint",
                      help="Build a direct UFS payload with a bounded diagnostic log in the Boot partition tail")
    mode.add_argument("--graphics-console-trace", action="store_const", const="graphics-console-trace",
                      dest="checkpoint", help="Collect the Boot trace with XNU's graphics console mode")
    mode.add_argument("--panic-format", metavar="AUTO_OR_START:END",
                      help="Identify the kernel panic format using the selected address range")
    mode.add_argument("--panic-pc", metavar="START:END",
                      help="Identify the saved fault PC using the selected kernel address range")
    opts = parser.parse_args()
    if opts.kernel_from_boot and not (opts.direct_ufs and opts.checkpoint == "graphics-console-trace"):
        parser.error("--kernel-from-boot requires a direct UFS graphics console trace")
    if opts.panic_format:
        if opts.panic_format != "auto" and not re.fullmatch(r"0x[0-9a-fA-F]+:0x[0-9a-fA-F]+", opts.panic_format):
            parser.error("Use 'auto' or two hexadecimal kernel addresses separated by ':'")
        opts.checkpoint = "panic-format"
    if opts.panic_pc:
        if not re.fullmatch(r"0x[0-9a-fA-F]+:0x[0-9a-fA-F]+", opts.panic_pc):
            parser.error("Use two hexadecimal kernel addresses separated by ':' for --panic-pc")
        opts.checkpoint = "panic-pc"
    if (opts.checkpoint or opts.graphics_console or opts.ufs_poll or opts.cpu_limit) and not opts.direct_ufs:
        parser.error("The OPD2404 boot checkpoint requires direct UFS")
    if opts.direct_ufs:
        from pad_12g_memory import verified_memory_and_cpu_count
        _, cpu_count = verified_memory_and_cpu_count()
        if opts.cpu_limit is None:
            opts.cpu_limit = cpu_count
        if opts.cpu_limit == cpu_count:
            opts.spi_ipis = True
    if opts.spi_ipis:
        if not opts.direct_ufs or not opts.cpu_limit or opts.cpu_limit < 2:
            parser.error("SPI IPIs require a direct UFS boot with multiple CPUs")
        routes = json.loads(opts.ipi_evidence.read_text())
        serial = json.loads((ROOT / "device.json").read_text())["adb_serial"]
        selected_spis = set(range(1008, 1008 + opts.cpu_limit))
        if (routes["serial"] != serial or max(selected_spis) > routes["implemented_intid_max"]
                or not selected_spis.issubset(routes["unused_in_stock_fdt"])):
            parser.error("The bound OPD2404 GIC evidence does not cover the requested SPI routes")
    if opts.a750_metal_runtime and not opts.direct_ufs:
        parser.error("The OPD2404 AdrenoMetal addon requires direct UFS")
    if opts.a750_graphics and not opts.a750_metal_runtime:
        parser.error("The native OPD2404 accelerator needs its matching AdrenoMetal runtime")
    if opts.a750_metal_flow is not None and not opts.a750_graphics:
        parser.error("The AdrenoMetal flow flags require native A750 graphics")
    if opts.a750_metal_telemetry and not opts.a750_graphics:
        parser.error("AdrenoMetal telemetry requires native A750 graphics")
    if opts.pogo_keyboard and (not opts.direct_ufs or opts.checkpoint != "graphics-console-trace"):
        parser.error("--pogo-keyboard requires the direct UFS graphics console trace")
    if opts.pogo_active_watchdog is not None and not opts.pogo_keyboard:
        parser.error("--pogo-active-watchdog requires --pogo-keyboard")
    if opts.touch_transport and (not opts.direct_ufs or opts.checkpoint != "graphics-console-trace"):
        parser.error("--touch-transport requires the direct UFS graphics console trace")
    if opts.touch_idle and not opts.touch_transport:
        parser.error("--touch-idle requires --touch-transport")
    if opts.cpu_tablet_tail and (not opts.direct_ufs or not opts.a750_graphics or opts.checkpoint != "graphics-console-trace"):
        parser.error("--cpu-tablet-tail requires a direct UFS graphics console trace with native A750 graphics")
    if opts.cpu_l3_demand and not opts.cpu_tablet_tail:
        parser.error("--cpu-l3-demand requires --cpu-tablet-tail")
    if opts.thermal_trace and (not opts.direct_ufs or opts.checkpoint != "graphics-console-trace"):
        parser.error("--thermal-trace requires the direct UFS graphics console trace")
    if opts.efi_memory_audit and (not opts.direct_ufs or opts.checkpoint != "graphics-console-trace"):
        parser.error("--efi-memory-audit requires the direct UFS graphics console trace")
    if opts.power_button_wake and (not opts.direct_ufs or opts.checkpoint != "graphics-console-trace"):
        parser.error("--power-button-wake requires the direct UFS graphics console trace")
    if opts.backlight_ui and (not opts.direct_ufs or opts.checkpoint != "graphics-console-trace"):
        parser.error("--backlight-ui requires the direct UFS graphics console trace")
    if opts.platform_sleep is not None and (not opts.direct_ufs or opts.checkpoint != "graphics-console-trace"):
        parser.error("--platform-sleep requires the direct UFS graphics console trace")
    if opts.platform_sleep is not None and opts.dpu_scanout:
        parser.error("--platform-sleep requires firmware scanout until the DPU routing can be requalified after resume")
    if opts.wifi_pcie and (not opts.direct_ufs or opts.checkpoint != "graphics-console-trace"):
        parser.error("--wifi-pcie requires the direct UFS graphics console trace")
    if opts.wifi_pcie == 4 and not opts.a750_metal_runtime:
        parser.error("ath12k requires the board wireless firmware addon")
    if opts.wifi_join and (opts.wifi_pcie != 4 or opts.stay_in_macos or not opts.a750_metal_runtime or not
            json.loads(opts.a750_metal_runtime.read_text()).get("disposable_join")):
        parser.error("--wifi-join requires a bounded boot with the qualification addon and ath12k")
    if opts.panel_120hz and not opts.a750_graphics:
        parser.error("--panel-120hz requires native A750 graphics")
    if opts.dpu_vblank and (not opts.panel_120hz or opts.dpu_scanout != 2):
        parser.error("--dpu-vblank requires 120 Hz direct scanout")
    if opts.display_frame_timing and (not opts.direct_ufs or not opts.a750_graphics or
                                      opts.checkpoint != "graphics-console-trace"):
        parser.error("--display-frame-timing requires the direct UFS native graphics console")
    if opts.display_fence_wake and (not opts.direct_ufs or not opts.a750_graphics or opts.panel_120hz):
        parser.error("--display-fence-wake requires 60 Hz scanout with direct UFS and native A750 graphics")
    if opts.gop_scanline_poll and (not opts.direct_ufs or not opts.a750_graphics or opts.panel_120hz or opts.dpu_scanout == 2):
        parser.error("--gop-scanline-poll requires 60 Hz CPU scanout with direct UFS and native graphics")
    if opts.gop_bulk_flush and (not opts.direct_ufs or not opts.a750_graphics or opts.panel_120hz or opts.dpu_scanout == 2):
        parser.error("--gop-bulk-flush requires 60 Hz CPU scanout with direct UFS and native graphics")
    if opts.gpu_stock_dvfs and not opts.a750_graphics:
        parser.error("--gpu-stock-dvfs requires native A750 graphics")
    if opts.gpu_average_bw and not opts.gpu_stock_dvfs:
        parser.error("--gpu-average-bw requires stock GPU DVFS")
    if opts.gpu_idle_thermal and (not opts.direct_ufs or not opts.gpu_stock_dvfs):
        parser.error("--gpu-idle-thermal requires direct UFS and stock GPU DVFS")
    if opts.gpu_cache_unroll and (not opts.direct_ufs or not opts.a750_graphics):
        parser.error("--gpu-cache-unroll requires direct UFS and native A750 graphics")
    if opts.iris_dma32 and not opts.direct_ufs:
        parser.error("--iris-dma32 requires direct UFS with a linked IRIS driver")
    if opts.gpu_system_cache and not opts.a750_graphics:
        parser.error("--gpu-system-cache requires native A750 graphics")
    if opts.turnip_render and not opts.a750_metal_runtime:
        parser.error("--turnip-render requires the Metal runtime")
    if opts.dpu_scanout and (not opts.a750_graphics or not opts.direct_ufs):
        parser.error("--dpu-scanout requires direct UFS and native graphics")
    if opts.dpu_no_overlap and (opts.dpu_scanout != 2 or opts.panel_120hz):
        parser.error("--dpu-no-overlap requires 60 Hz direct scanout (--dpu-scanout 2)")
    if opts.triple_buffer and (opts.dpu_scanout != 2 or not opts.panel_120hz or not opts.a750_metal_runtime):
        parser.error("--triple-buffer requires 120 Hz direct scanout and the Metal runtime")
    if opts.free_wakeup and not opts.triple_buffer:
        parser.error("--free-wakeup requires the direct-scanout triple-buffer configuration")
    if (opts.panel_register_trace or opts.panel_timing_trace) and (not opts.direct_ufs or opts.checkpoint != "graphics-console-trace"):
        parser.error("panel register and timing traces require the direct UFS graphics console trace")
    if opts.panel_vfp_trace and not opts.panel_timing_trace:
        parser.error("--panel-vfp-trace requires --panel-timing-trace")
    if opts.desktop_metrics_only and (not opts.stay_in_macos or opts.scanout_capture):
        parser.error("--desktop-metrics-only requires --stay-in-macos without --scanout-capture")
    if opts.stay_in_macos:
        if not opts.direct_ufs or opts.checkpoint != "graphics-console-trace":
            parser.error("--stay-in-macos requires the direct UFS graphics console trace")
        if opts.desktop_window is None:
            opts.desktop_window = 120
        opts.scanout_capture = not opts.desktop_metrics_only
    if opts.desktop_window is not None:
        if not 2 <= opts.desktop_window <= 360:
            parser.error("The OPD2404 desktop window must be 2 to 360 seconds for bounded recovery")
        if opts.checkpoint not in ("boot-trace", "graphics-console-trace"):
            parser.error("The OPD2404 desktop window requires a boot trace checkpoint")
    if opts.scanout_capture and opts.desktop_window is None:
        parser.error("Scanout capture requires a desktop window")
    if opts.capture_at is not None and (not opts.scanout_capture or not 1 <= opts.capture_at <= opts.desktop_window):
        parser.error("--capture-at must be within a desktop window with scanout capture")
    client_vm = opts.a750_client_vm or opts.a750_graphics
    if client_vm and opts.a750_native_bo:
        parser.error("Select either the A750 kernel buffer or the A750 client VM")
    load_a750_zap = opts.load_a750_zap or opts.a750_native_bo or client_vm
    start_a750_cp = opts.start_a750_cp or load_a750_zap
    prepare_gpu_dma = opts.prepare_a750_gpu_dma or start_a750_cp
    observe_a750_gx = opts.observe_a750_gx or prepare_gpu_dma
    start_a750_hfi = opts.start_a750_hfi or observe_a750_gx
    load_gmu_firmware = opts.boot_a750_gmu_firmware or start_a750_hfi
    start_gmu_clocks = opts.start_a750_gmu_clocks or load_gmu_firmware
    program_gmu_dma = opts.program_a750_gmu_dma or load_gmu_firmware
    observe_a750_smmu = opts.observe_a750_smmu or opts.survey_a750_dma or start_gmu_clocks or program_gmu_dma
    activate_a750_cx = opts.activate_a750_cx or observe_a750_smmu
    if (opts.observe_a750_clocks or activate_a750_cx) and opts.checkpoint not in ("boot-trace", "graphics-console-trace"):
        parser.error("A750 clock and power diagnostics require a boot trace checkpoint")
    args = cli.parser().parse_args(["build", "payload", "-D", str(ROOT), "--os", "macos-27", "--target", "DEBUG"])
    ctx = Context(args)
    base = ctx.work
    ctx.work = opts.work_dir.resolve() if opts.work_dir else base / ("storage-ufs" if opts.direct_ufs else "storage")
    ctx.tree, ctx.logs = ctx.work / "tree", ctx.work / "logs"
    ctx.config_path = ctx.work / ".config"
    ctx.config = parse_config(ctx.config_path.read_text())
    display = ctx.config.get("XNU_NATIVE_LEGACY_DISPLAY")
    if display:
        gop = json.loads((ROOT / "evidence/direct-ufs-gop-device.json").read_text())
        if not (opts.direct_ufs and gop.get("gop_hardware_verified") and gop.get("ready_to_boot_observed")
                and gop.get("no_ramdisk")):
            raise SystemExit("Native GOP requires the reference direct UFS framebuffer handoff record")
        from compose_pad_dtb import fdt_nodes
        from pad_12g_memory import LIVE_FDT
        splash = fdt_nodes(LIVE_FDT.read_bytes())["/reserved-memory/splash_region"]["reg"]
        splash_base, splash_size = struct.unpack(">QQ", splash)
        if [splash_base, splash_base + splash_size] != gop["verified_carveout"]:
            raise SystemExit("The bound stock splash reservation differs from the observed GOP range")
    link_record = opts.kernel_from_boot / "kernel-build.json" if opts.kernel_from_boot else ctx.work / "kernel/kernel.json"
    linked = json.loads(link_record.read_text())
    if not linked.get("mapping_complete") or linked.get("missing") or linked.get("stubbed"):
        raise SystemExit("Storage checkpoint requires the complete strict kernel collection")
    ctx.board["payload"]["root_policies"] = str(ctx.tree / "build/sheng-source-storage/root-policies.bin")
    ctx.board["payload"]["title"] = "OPD2404 macOS" if display else "OPD2404 authenticated storage checkpoint"
    ctx.board["payload"]["timeout"] = -1
    ctx.board["payload"]["kernel_args"] += ["native-source-storage=1", "native-ufs-root=1", "pmgr=2"]
    if display:
        ctx.board["payload"]["kernel_args"] += [
            "offline-mobile-graphics-load=1", "offline-legacy-phase=4", "offline-legacy-register=1",
            "offline-legacy-gop=1", "offline-legacy-pm=1", "offline-legacy-validate=1",
            "offline-legacy-transfer=1", "offline-legacy-cpu-present=1",
        ]
    if opts.direct_ufs:
        if opts.cpu_limit:
            ctx.board["payload"]["kernel_args"].append(f"cpus={opts.cpu_limit}")
            if opts.cpu_limit > 1:
                # XNU keeps cross-core signals disabled until each CPU takes its first IPI.
                ctx.board["payload"]["kernel_args"].append("armcpu-self-ipi=1")
        if opts.spi_ipis:
            ctx.board["payload"]["kernel_args"].append("armcpu-spi-ipi=1")
            # With all cores online, a real pmap teardown measured 6.472 ms
            # against the generic 6.250 ms limit.
            machine_timeouts = ctx.board.setdefault("adt", {}).setdefault("chosen", {}).setdefault("machine-timeouts", {})
            preemption_limit_ps = 12_500_000_000
            timeouts = machine_timeouts.setdefault("u64", {})
            timeouts["sched-preemption-b"] = preemption_limit_ps
            if opts.stay_in_macos or (opts.panel_register_trace and opts.desktop_window):
                # Use the same scheduling limits when capturing the panel as
                # when keeping the desktop active (SCHED_HYGIENE_MODE_TRACE).
                resident_preemption_limit_ps = 25_000_000_000
                timeouts["sched-preemption"] = resident_preemption_limit_ps
                timeouts["sched-preemption-b"] = resident_preemption_limit_ps
                machine_timeouts.setdefault("u32", {})["sched-preemption-disable-mode"] = 1
                # The phone-class budget also capped spins during a context
                # switch. Use XNU's macOS interval in physical time.
                interrupt_mask_limit_ps = 35_500_000_000
                timeouts["interrupt-masked"] = interrupt_mask_limit_ps
                timeouts["interrupt-masked-b"] = interrupt_mask_limit_ps
        if opts.desktop_window:
            ctx.board["payload"]["kernel_args"].append("opd2404-desktop-window=1")
            if opts.desktop_window != 90:
                defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
                defaults.setdefault("u32", {})["opd2404-desktop-window-seconds"] = opts.desktop_window
        if opts.scanout_capture:
            ctx.board["payload"]["kernel_args"].append("opd2404-scanout-capture=1")
            if opts.capture_at:
                defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
                defaults.setdefault("u32", {})["opd2404-capture-second"] = opts.capture_at
        if opts.desktop_metrics_only:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-desktop-metrics-only"] = 1
        if opts.touch_transport:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-touch-transport"] = 1
            if opts.touch_idle:
                defaults["u32"]["opd2404-touch-idle"] = 1
            firmware = json.loads((ROOT / "evidence/opd2404-touch-transport.json").read_text())["production_firmware"]
            container = (ROOT / firmware["container_file"]).read_bytes()
            if (len(container) != firmware["container_bytes"] or hashlib.sha256(container).hexdigest() != firmware["container_sha256"]
                    or container[:4] != b"FwUp" or struct.unpack_from("<I", container, 4)[0] != firmware["version"]
                    or container[20:80].split(b"\0", 1)[0].decode() != firmware["stock_path"].removeprefix("/odm/firmware/")):
                raise SystemExit("The touchscreen update differs from the stock package selected by bound Android")
            size, = struct.unpack_from("<I", container, 12)
            image = container[firmware["payload_offset"]:firmware["payload_offset"] + size]
            if size != firmware["payload_bytes"] or hashlib.sha256(image).hexdigest() != firmware["payload_sha256"]:
                raise SystemExit("The embedded Novatek image differs from the selected panel firmware")
            chosen = ctx.board["adt"].setdefault("chosen", {})
            chosen.setdefault("bytes", {})["opd2404-nt36532-fw"] = image.hex()
            from prepare_pad_touch_inputs import probe_firmware
            from pad_12g_memory import LIVE_FDT
            chosen["bytes"]["opd2404-nt36532-probe-fw"] = probe_firmware(LIVE_FDT).hex()

        if opts.cpu_tablet_tail:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-cpu-tablet-tail"] = 1
            if opts.cpu_l3_demand:
                defaults["u32"]["opd2404-cpu-l3-demand"] = 1
        if opts.edge_weighted_spill:
            ctx.board["payload"]["kernel_args"].append("opd2404-edge-weighted-spill=1")
        if opts.thermal_trace:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-thermal-trace"] = 1
        if opts.efi_memory_audit:
            from pad_efi_memory_audit import enable_efi_memory_audit
            enable_efi_memory_audit(ctx.board)

        if opts.pogo_keyboard:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            u32 = defaults.setdefault("u32", {})
            u32["opd2404-pogo-keyboard"] = 1
            if opts.pogo_active_watchdog is not None:
                u32["opd2404-pogo-active-watchdog-ms"] = opts.pogo_active_watchdog
        if opts.power_button_wake or opts.stay_in_macos:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-power-button-wake"] = 1
        if opts.backlight_ui:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-backlight-service"] = 1
        if opts.platform_sleep is not None:
            # The same argument arms ArmCpu's sleep hook and the board's SPMI/PDC wake source.
            ctx.board["payload"]["kernel_args"].append("platform-sleep=1")
            if opts.platform_sleep > 0:
                ctx.board["payload"]["kernel_args"].append(f"platform-sleep-wake-after={opts.platform_sleep}")
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-platform-sleep"] = 1
        if opts.panel_120hz:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-panel-120hz"] = 1
        if opts.dpu_vblank:
            defaults.setdefault("u32", {})["opd2404-dpu-vblank"] = 1
        if opts.display_frame_timing:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-display-frame-timing"] = 1
        if opts.display_fence_wake:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-display-fence-wake"] = 1
        if opts.gop_scanline_poll:
            defaults.setdefault("u32", {})["opd2404-gop-scanline-poll"] = 1
        if opts.gop_bulk_flush:
            defaults.setdefault("u32", {})["opd2404-gop-bulk-flush"] = 1
        if opts.dpu_scanout:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-dpu-scanout"] = opts.dpu_scanout
        if opts.dpu_no_overlap:
            defaults.setdefault("u32", {})["opd2404-dpu-no-overlap"] = 1
        if opts.gpu_stock_dvfs:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-gpu-stock-dvfs"] = 1
            if opts.gpu_average_bw:
                defaults["u32"]["opd2404-gpu-average-bw"] = 1
            if opts.gpu_idle_thermal:
                defaults["u32"]["opd2404-gpu-idle-thermal"] = 1
        if opts.gpu_cache_unroll:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-gpu-cache-unroll"] = 1
        if opts.iris_dma32:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-iris-dma32"] = 1
        if opts.gpu_system_cache:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-gpu-system-cache"] = 1
        if opts.wifi_pcie:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-wifi-pcie"] = opts.wifi_pcie
        if opts.wifi_join:
            ctx.board["payload"]["kernel_args"].append("wifi-aj=2")
        if opts.panel_register_trace or opts.panel_timing_trace:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            display_defaults = defaults.setdefault("u32", {})
            display_defaults["opd2404-panel-register-trace"] = 2 if opts.panel_timing_trace else 1
            if opts.panel_vfp_trace:
                display_defaults["opd2404-panel-vfp-trace"] = 1
        if opts.stay_in_macos:
            defaults = ctx.board.setdefault("adt", {}).setdefault("defaults", {})
            defaults.setdefault("u32", {})["opd2404-stay-in-macos"] = 1
        if opts.observe_a750_clocks or activate_a750_cx:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-clock-observe=1")
        if activate_a750_cx:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-cx-activate=1")
        if observe_a750_smmu:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-smmu-observe=1")
        if opts.survey_a750_dma:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-dma-survey=1")
        if start_gmu_clocks:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-gmu-clocks=1")
        if program_gmu_dma:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-gmu-dma=1")
        if load_gmu_firmware:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-gmu-firmware=1")
        if start_a750_hfi:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-hfi-start=1")
        if observe_a750_gx:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-gx=1")
        if prepare_gpu_dma:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-gpu-dma=1")
        if start_a750_cp:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-cp=1")
        if load_a750_zap:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-zap=1")
        if opts.a750_native_bo:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-bo=1")
        if client_vm:
            ctx.board["payload"]["kernel_args"].append("opd2404-a750-client-vm=1")
        if opts.a750_graphics:
            # The board driver overrides the firmware GOP rate after proving
            # both physical links have switched.
            ctx.board["payload"]["kernel_args"].extend([
                "opd2404-a750-graphics=1", "opd2404-framebuffer-power=1", "vsync=60",
            ])
            if opts.a750_metal_flow is not None:
                ctx.board["payload"]["kernel_args"].append(f"metal-flow={opts.a750_metal_flow}")
            if opts.turnip_render:
                ctx.board["payload"]["kernel_args"].append(f"tu-debug={opts.turnip_render}")
            if opts.triple_buffer:
                ctx.board["payload"]["kernel_args"].append("ca-triple-buffer=1")
            if opts.free_wakeup:
                ctx.board["payload"]["kernel_args"].append("ca-free-wakeup=1")
            if opts.a750_metal_telemetry:
                ctx.board["payload"]["kernel_args"].append("diag=1")
        if opts.drop_boot_arg:
            dropped = set(opts.drop_boot_arg)
            ctx.board["payload"]["kernel_args"] = [arg for arg in ctx.board["payload"]["kernel_args"]
                                                   if arg.split("=", 1)[0] not in dropped]
        direct_args = (ctx, base, opts.checkpoint, opts.panic_format or opts.panic_pc,
                       opts.graphics_console, opts.ufs_poll, opts.a750_metal_runtime, opts.cpu_limit)
        if not opts.kernel_from_boot:
            build_direct(*direct_args, report_dir=opts.report_dir, boot_image=opts.boot_image)
            return
        run = opts.kernel_from_boot
        saved = json.loads((run / "kernel-build.json").read_text())
        payload_record = json.loads((run / "payload-build.json").read_text())
        written = json.loads((run / "boot-update.json").read_text())
        boot = json.loads((run / "xnu/boot-trace.json").read_text())
        binding = json.loads((ROOT / "device.json").read_text())
        serial = binding["adb_serial"]
        expected = saved["kernel_sha256"]
        if not (saved["mapping_complete"] and not saved["missing"] and not saved["stubbed"] and
                saved["mode"] == "direct-ufs" and saved["selected_page_size"] == 16384 and
                payload_record["base_kernel_sha256"] == expected == payload_record["payload"]["payload_kernel_sha256"] and
                saved["data_volume_uuid"].upper() == ctx.config["XNU_OWNER_DATA_VOLUME_UUID"].upper() and
                written["readback_verified"] and written["target"] == "/dev/block/sda15" and
                 written["serial"] == boot["serial"] == binding["fastboot_serial"] == serial and
                 serial not in binding["excluded_serials"] and payload_record.get("serial", serial) == serial and
                written["sha256"] == payload_record["payload"]["payload_sha256"] and
                boot["kernel_sha256"] == expected and boot.get("desktop_scanout", {}).get("presented_after_unlock") and
                boot["ram_latest"]["page_bytes"] == 16384 and boot["cpu_latest"]["user_online"] == 8 and not boot["panic"]):
            raise SystemExit("The saved records do not identify a verified native OPD2404 desktop kernel")
        with tempfile.TemporaryDirectory(dir=ctx.work, prefix="desktop-kernel-") as folder:
            kernel = Path(folder) / "kernel.macho"
            subprocess.run(["mcopy", "-i", run / "boot.fat", "::/EFI/UniXNU/Payloads/kernel.macho", kernel], check=True)
            with kernel.open("rb") as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
                    raise SystemExit("The extracted kernel differs from the verified desktop")
            encoding = saved.get("bluetooth_transport_encoding")
            build_direct(*direct_args, kernel=kernel, bluetooth_encoding=encoding, report_dir=opts.report_dir,
                         boot_image=opts.boot_image)
        return
    args.data_ramdisk = str(base / "runtime/data-linux-candidate.dbr")
    ctx.board["bootimg"]["image"]["ramdisk_compression"] = "uefi-chunks"
    cli.cmd_build(ctx)
    fd = firmware.fd_path(ctx, ctx.option("uefi", "UNIXNU_UEFI"), "DEBUG")
    bootimg.build(ctx, ctx.option("uefi", "UNIXNU_UEFI"), fd, ROOT / ".cache/firmware/caihong.dtb",
                  payload.paths(ctx)[1], ctx.work / "boot/boot.img")
    record = dict(checkpoint="Authenticated UFS root and Data mount", desktop_verified=False,
                  xnu_display_runtime_enabled=False, automatic_kernel_boot=False,
                  device_writes_performed=False, physical_boot_authorized=False,
                  userdata_installation_authorized=False,
                  boot=json.loads((ctx.work / "boot/boot.json").read_text()),
                  payload=json.loads(payload.paths(ctx)[2].read_text()))
    (ROOT / "evidence/storage-payload-build.json").write_text(json.dumps(record, indent=2) + "\n")


if __name__ == "__main__":
    main()
