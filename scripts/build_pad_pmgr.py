#!/usr/bin/env python3
"""Generate the macOS 27 PMGR board ABI and build its guarded provider."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys


TREE = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ["UNIXNU_DEVICE"]).resolve()
sys.path.insert(0, str(TREE / "kits/XnuPrelink"))
sys.path.insert(0, str(TREE / "scripts"))
from kc_image import Image
from kernel_target import check_object


def sha(data):
    return hashlib.sha256(data).hexdigest()


def unique(symbols, name):
    addresses = [address for address, values in symbols.items() if name in values]
    if len(addresses) != 1:
        raise SystemExit(f"Need one qualified original symbol: {name}: {addresses}")
    return addresses[0]


def object_table(data, name):
    # MH_OBJECT sections share one unnamed segment with a nonzero file offset;
    # the fileset Image helper intentionally expects an executable header map.
    commands, at = [], 32
    for _ in range(struct.unpack_from("<I", data, 16)[0]):
        command, length = struct.unpack_from("<II", data, at)
        commands.append((command, at, length))
        at += length
    at = next(position for command, position, _ in commands if command == 2)
    symoff, count, strings, _ = struct.unpack_from("<4I", data, at + 8)
    names, values = [], {}
    for index in range(count):
        offset, kind, ordinal, _, value = struct.unpack_from("<IBBHQ", data, symoff + index * 16)
        text = data[strings + offset:data.index(b"\0", strings + offset)].decode()
        names.append(text)
        if not kind & 0xE0 and kind & 0xE == 0xE:
            values[text] = value
    base = values[name] + 16
    for command, at, _ in commands:
        if command != 0x19:
            continue
        for index in range(struct.unpack_from("<I", data, at + 64)[0]):
            section = at + 72 + 80 * index
            address, size = struct.unpack_from("<QQ", data, section + 32)
            if not address <= base < address + size:
                continue
            fileoff, _, relocs, count = struct.unpack_from("<4I", data, section + 48)
            mapping = {}
            for index in range(count):
                offset, bits = struct.unpack_from("<II", data, relocs + index * 8)
                if bits >> 27 & 1 and bits >> 28 == 11:
                    mapping[address + offset] = names[bits & 0xFFFFFF]
            result = []
            for index in range(1024):
                site = base + index * 8
                if site not in mapping:
                    return result
                value, = struct.unpack_from("<Q", data, fileoff + site - address)
                result.append(dict(symbol=mapping[site], auth=value >> 63,
                                   key=(value >> 49) & 3, diversity=(value >> 32) & 0xFFFF,
                                   address_diversity=(value >> 48) & 1))
    raise SystemExit("Compiled provider vtable not found")


def main():
    if os.environ.get("XNU_SHENG_PMGR") != "1":
        print("OPD2404 PMGR composition is disabled")
        return
    record_path = TREE / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    if not record_path.exists() and os.environ.get("XNU_BOOTSTRAP") == "1":
        print("OPD2404 PMGR awaits the first kernel compile records")
        return
    out = TREE / "build/sheng-platform-power"
    out.mkdir(parents=True, exist_ok=True)
    cache = DEVICE / "out/build/ipsw/26C5035r/kernelcache.decompressed"
    raw = cache.read_bytes()
    if sha(raw) != "d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9":
        raise SystemExit("Original kernelcache differs from the selected macOS profile")
    root = Image(raw)
    pmgr = Image(raw, root.entries["com.apple.driver.ApplePMGR"][1])
    symbols, fixups = pmgr.symbols(), root.fixups()
    vtable = unique(symbols, "__ZTV9ApplePMGR")
    entries = []
    for index in range(1024):
        value = fixups.get(vtable + 16 + index * 8)
        if not value or value[1:3] != (1, 0):
            break
        entries.append(value)
    if len(entries) != 544 or entries[384][3:5] != (13516, 1) or entries[385][3:5] != (61900, 1):
        raise SystemExit("Original macOS PMGR vtable extent/schema differs")
    # The original nub initializer calls these read-only state queries on its
    # provider. Bind the original getters to the provider's original storage.
    nub_queries = {
        343: ("__ZN9ApplePMGR6_pmpV2Ev", 0xFE0A, (0xD503245F, 0xB95BD808, 0x7100091F, 0x1A9F17E0, 0xD65F03C0)),
        370: ("__ZN9ApplePMGR13inBringupModeEv", 0xBC0E, (0xD503245F, 0x39443008, 0x12000100, 0xD65F03C0)),
        400: ("__ZN9ApplePMGR10_ptdExistsEv", 0x7288, (0xD503245F, 0xB95BC808, 0x7100051F, 0x1A9F17E0, 0xD65F03C0)),
    }
    for index, (symbol, discriminator, instructions) in nub_queries.items():
        target, _, _, actual_discriminator, diversify = entries[index]
        reference = struct.pack(f"<{len(instructions)}I", *instructions)
        if (symbol not in symbols.get(target, ()) or (actual_discriminator, diversify) != (discriminator, 1)
                or root.read(target, len(reference)) != reference):
            raise SystemExit(f"Original PMGR nub query {symbol} differs from its reviewed ABI")
    if struct.unpack("<3I", root.read(entries[384][0], 12)) != (0xD503245F, 0x12800000, 0xD65F03C0):
        raise SystemExit("Original generic AON getter is no longer the unsupported default")
    if struct.unpack("<2I", root.read(entries[385][0], 8)) != (0xD503245F, 0xD65F03C0):
        raise SystemExit("Original generic AON setter is no longer the no-hardware default")
    generator = out / "pac-guard-names"
    host_env = dict(os.environ, PATH="/usr/bin:/bin")
    host_env.pop("CCC_OVERRIDE_OPTIONS", None)
    subprocess.run([host_env.get("CXX_FOR_BUILD", "clang++"), "-std=c++17", "-O2",
                    DEVICE / "tools/PacGuardNames.cpp", "-o", generator], check=True, env=host_env)
    # A retained public symbol spelling need not be the original virtual
    # declaration used for its discriminator. Give typed original methods ABI
    # aliases using the authenticated pointer schemas from their slots.
    requested = "".join(f"{index} {entries[index][3]}\n" for index in range(281, 544) if index != 385)
    generated = subprocess.check_output([generator], input=requested, text=True)
    generated += subprocess.check_output([generator, "j"], input=f"385 {entries[385][3]}\n", text=True)
    guards = {int(line.split()[0]): line.split()[1] for line in generated.splitlines()}
    if len(guards) != 263:
        raise SystemExit("Incomplete opaque-operation guard declarations")
    header = '''// Generated from the pinned macOS original; private fields stay opaque.
#pragma once
#include <IOKit/IOPMGR.h>
class ApplePMGR : public IOPMGR {
 OSDeclareAbstractStructors(ApplePMGR)
 unsigned char originalPrivate[0x738d8-sizeof(IOPMGR)];
public:
'''
    overrides = ""
    for index in range(281, 544):
        if index in nub_queries:
            header += f" virtual bool {guards[index]}();\n"
        elif index == 384:
            header += f" virtual uint32_t {guards[index]}();\n"
        elif index == 385:
            header += f" virtual void {guards[index]}(unsigned);\n"
        else:
            name = guards[index]
            header += f" virtual void {name}() = 0;\n"
            overrides += f" void {name}() override {{ unavailable({index}); }}\n"
    header += '};\nstatic_assert(sizeof(ApplePMGR)==0x738d8,"Original macOS storage");\n'
    (out / "OriginalPMGRABI.h").write_text(header)
    (out / "GuardedPMGRSlots.inc").write_text(overrides)
    record = json.loads(record_path.read_text().strip().rstrip(","))
    spec = importlib.util.spec_from_file_location("pad_source_compile", TREE / "scripts/build-sheng-source-drivers.py")
    build = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(build)
    source, obj = TREE / "kits/opd2404/PadPlatformPower.cpp", out / "PadPlatformPower.o"
    command = build.compile_command(record, source, obj,
        ["-I", str(out), "-I", str(TREE / ".cache/xnu-work/osfmk")], [])
    result = subprocess.run(command, cwd=record["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (out / "compile.log").write_text(result.stdout)
    (out / "compile-command.json").write_text(json.dumps(command, indent=2) + "\n")
    if result.returncode:
        raise SystemExit(result.stdout[-6000:])
    check_object(obj.read_bytes(), "OPD2404 PMGR")
    compiled = object_table(obj.read_bytes(), "__ZTV16PadPlatformPower")
    if len(compiled) != len(entries):
        raise SystemExit(f"Provider table has {len(compiled)} entries, original has {len(entries)}")
    for index, (own, original) in enumerate(zip(compiled, entries)):
        if (own["auth"], own["key"], own["diversity"], own["address_diversity"]) != original[1:5]:
            raise SystemExit(f"Provider slot {index} pointer-authentication schema differs: {own}, expected {original}")
    bindings = {
        "__ZN9ApplePMGRC2EPK11OSMetaClass": unique(symbols, "__ZN9ApplePMGRC2EPK11OSMetaClass"),
        "__ZN9ApplePMGRD2Ev": unique(symbols, "__ZN9ApplePMGRD2Ev"),
        f"__ZN9ApplePMGR{len(guards[384])}{guards[384]}Ev": entries[384][0],
        f"__ZN9ApplePMGR{len(guards[385])}{guards[385]}Ej": entries[385][0],
        "_pad_original_pmgr_nub_create": unique(symbols, "__ZN12ApplePMGRNub17withRegistryEntryEP15IORegistryEntryP9IOService"),
        "_pad_original_pmgr_nub_read": unique(symbols, "__ZN12ApplePMGRNub25getPMGRAONSecuritySetOnlyEv"),
        "_pad_original_pmgr_nub_write": unique(symbols, "__ZN12ApplePMGRNub25setPMGRAONSecuritySetOnlyEj"),
    }
    for index in nub_queries:
        alias = guards[index]
        bindings[f"__ZN9ApplePMGR{len(alias)}{alias}Ev"] = entries[index][0]
    # Original retained code stays relative to the collection root. The emitter
    # relocates these native BTI/branch adapters again after placing segments.
    slide = 0xFFFFFFF007004000 - root.base
    assembly, absolutes = ".text\n.p2align 2\n", ""
    for name, target in bindings.items():
        assembly += f".globl {name}\n{name}:\n  bti c\n  b {name}.original\n"
        absolutes += f".globl {name}.original\n.set {name}.original, {(target + slide) & ((1 << 64) - 1):#x}\n"
    meta = unique(symbols, "__ZN9ApplePMGR10gMetaClassE") + slide
    absolutes += f".globl __ZN9ApplePMGR10gMetaClassE\n.set __ZN9ApplePMGR10gMetaClassE, {meta:#x}\n"
    (out / "original-bindings.S").write_text(assembly)
    (out / "original-absolutes.S").write_text(absolutes)
    # Keep definitions in a separate object: the assembler must leave a branch
    # relocation for ld, rather than resolving a PC-relative absolute value.
    subprocess.run(["xcrun", "clang", "-target", "arm64e-apple-ios27.0", "-c", out / "original-bindings.S", "-o", out / "original-bindings.o"], check=True)
    subprocess.run(["xcrun", "clang", "-target", "arm64e-apple-ios27.0", "-c", out / "original-absolutes.S", "-o", out / "original-absolutes.o"], check=True)
    late = out / "PadPlatformPower.late.o"
    subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                    "--globalize-symbol=__GLOBAL__sub_I_PadPlatformPower.cpp", obj, late], check=True)
    archive = out / "libShengPlatformPower.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", archive, late, out / "original-bindings.o", out / "original-absolutes.o"], check=True)
    report = dict(original_kernelcache_sha256=sha(raw), source_sha256=sha(source.read_bytes()),
                  compiled_object_sha256=sha(obj.read_bytes()), archive_sha256=sha(archive.read_bytes()),
                  provider_bytes=0x738D8, virtual_entries=544, authenticated_entries_checked=len(compiled),
                  bindings={name: hex(target) for name, target in bindings.items()},
                  nub_state_query_slots={index: item[0] for index, item in nub_queries.items()},
                  original_code_modified=False, power_operations_implemented=False,
                  runtime_qualified=False, test_suites_run=False)
    (out / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
    report_dir = Path(os.environ.get("UNIXNU_PAD_BUILD_REPORT_DIR", DEVICE / "evidence"))
    (report_dir / "pmgr-27-build.json").write_text(json.dumps(report, indent=2) + "\n")
    print("Built the macOS PMGR provider with all 544 original pointer-authentication schemas preserved")


if __name__ == "__main__":
    main()
