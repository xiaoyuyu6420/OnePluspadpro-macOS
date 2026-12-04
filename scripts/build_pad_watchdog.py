#!/usr/bin/env python3
"""Bind the OPD2404 Gunyah adapter to the pinned macOS IOWatchdog ABI."""

import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess

from build_pad_pmgr import Image, object_table, sha, unique
from kernel_target import check_object


TREE = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ["UNIXNU_DEVICE"]).resolve()
ORIGINAL_SIZE = 0xF8
WATCHDOG_BINDINGS = (
    "__ZN10IOWatchdogC2EPK11OSMetaClass",
    "__ZN10IOWatchdogD2Ev",
    "__ZN10IOWatchdog5startEP9IOServiceyy",
    "__ZN10IOWatchdog4stopEP9IOService",
    "__ZN10IOWatchdog13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient",
    "__ZN10IOWatchdog17publishPropertiesEv",
)


def main():
    if os.environ.get("UNIXNU_PAD_DIRECT_UFS") != "1":
        return

    output = TREE / "build/opd2404-watchdog"
    output.mkdir(parents=True, exist_ok=True)
    cache = (DEVICE / "out/build/ipsw/26C5035r/kernelcache.decompressed").read_bytes()
    if sha(cache) != "d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9":
        raise SystemExit("IOWatchdog ABI requires the pinned macOS collection")
    root = Image(cache)
    image = Image(cache, root.entries["com.apple.driver.AppleARMWatchdogTimer"][1])
    symbols = image.symbols()
    fixes = root.fixups()
    table = unique(symbols, "__ZTV10IOWatchdog") + 16
    meta_constructor = unique(symbols, "__ZN10IOWatchdog9MetaClassC1Ev")
    mov_size, = struct.unpack("<I", root.read(meta_constructor + 0x20, 4))
    if mov_size != (0x52800003 | (ORIGINAL_SIZE << 5)):
        raise SystemExit("Original IOWatchdog allocation size differs")

    entries = [fixes[table + 8 * index] for index in range(276)]
    hardware_table = unique(symbols, "__ZTV21AppleARMWatchdogTimer") + 16
    for slot, name in ((272, "enableWatchdog"), (273, "disableWatchdog"),
                       (274, "extendWatchdog"), (275, "publishProperties")):
        target, *schema = fixes[hardware_table + 8 * slot]
        expected = f"__ZN21AppleARMWatchdogTimer{len(name)}{name}Ev"
        if target != unique(symbols, expected) or tuple(schema) != entries[slot][1:]:
            raise SystemExit(f"Original IOWatchdog method slot {slot} differs")

    (output / "OriginalWatchdogABI.h").write_text("""// Generated from the pinned macOS collection.
#pragma once
#include <IOKit/IOService.h>

class IOWatchdog : public IOService {
    OSDeclareAbstractStructors(IOWatchdog)
    unsigned char originalPrivate[0xf8 - sizeof(IOService)];

public:
    bool start(IOService *, unsigned long long, unsigned long long);
    void stop(IOService *) override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
    virtual void enableWatchdog() = 0;
    virtual void disableWatchdog() = 0;
    virtual void extendWatchdog() = 0;
    virtual void publishProperties();
};

static_assert(sizeof(IOWatchdog) == 0xf8, "Original macOS IOWatchdog storage");
""")
    record_path = TREE / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    record = json.loads(record_path.read_text().strip().rstrip(","))
    spec = importlib.util.spec_from_file_location("pad_source_compile", TREE / "scripts/build-sheng-source-drivers.py")
    build = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(build)
    source = TREE / "kits/opd2404/PadWatchdog.cpp"
    obj = output / "PadWatchdog.o"
    cmd = build.compile_command(record, source, obj,
                                ["-I", str(output), "-I", str(TREE / "kits/opd2404")], [])
    subprocess.run(cmd, cwd=record["directory"], check=True)
    check_object(obj.read_bytes(), "OPD2404 IOWatchdog")
    compiled = object_table(obj.read_bytes(), "__ZTV11PadWatchdog")
    if len(compiled) != len(entries):
        raise SystemExit(f"Watchdog table has {len(compiled)} entries, original has {len(entries)}")
    for index, (candidate, original) in enumerate(zip(compiled, entries)):
        keys = ("auth", "key", "diversity", "address_diversity")
        if tuple(candidate[key] for key in keys) != original[1:5]:
            raise SystemExit(f"Watchdog slot {index} pointer-authentication schema differs")

    delta = 0xFFFFFFF007004000 - root.base
    branches = [".text", ".p2align 2"]
    addresses = []
    for name in WATCHDOG_BINDINGS:
        target = unique(symbols, name) + delta
        branches.extend((f".globl {name}", f"{name}:", "  bti c", f"  b {name}.original"))
        addresses.extend((f".globl {name}.original", f".set {name}.original, {target:#x}"))
    meta = "__ZN10IOWatchdog10gMetaClassE"
    addresses.extend((f".globl {meta}", f".set {meta}, {unique(symbols, meta) + delta:#x}"))
    for name, lines in (("bindings", branches), ("addresses", addresses)):
        assembly = output / f"{name}.S"
        assembly.write_text("\n".join(lines) + "\n")
        subprocess.run(["xcrun", "clang", "-target", "arm64e-apple-ios27.0", "-c",
                        assembly, "-o", output / f"{name}.o"], check=True)
    late = output / "PadWatchdog.late.o"
    subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                    "--globalize-symbol=__GLOBAL__sub_I_PadWatchdog.cpp", obj, late], check=True)
    archive = output / "libPadWatchdog.a"
    subprocess.run(["xcrun", "ar", "rcs", archive, late, output / "bindings.o",
                    output / "addresses.o"], check=True)
    report = dict(original_kernelcache_sha256=sha(cache), source_sha256=sha(source.read_bytes()),
                  archive_sha256=sha(archive.read_bytes()), original_bytes=ORIGINAL_SIZE,
                  authenticated_slots_checked=len(compiled), physical_service_verified=False)
    (output / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
