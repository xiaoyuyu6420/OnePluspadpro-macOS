#!/usr/bin/env python3
"""Cross-compile and sign unixnu-coverd (dual-mode cover + Apple native battery) for OPD2404."""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / ".cache/pad-metal-linux"
SRC = ROOT / "package/coverd/unixnu-coverd.c"
SRC_BT = ROOT / "package/coverd/coverd_bt.m"
ENTITLEMENTS = ROOT / "package/coverd/entitlements.plist"
OUT = ROOT / "out/power-caihong/coverd"


def main() -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    bin_dir = OUT / "bin"
    ld_dir = OUT / "Library/LaunchDaemons"
    bin_dir.mkdir(parents=True, exist_ok=True)
    ld_dir.mkdir(parents=True, exist_ok=True)
    binary = bin_dir / "unixnu-coverd"

    llvm = WORK / "llvm-apt/sysroot/usr"
    sdk = WORK / "sdk-extract/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk"
    bindir = WORK / "bin"
    env = dict(
        os.environ,
        PATH=f"{bindir}:{os.environ['PATH']}",
        PAD_METAL_SDK=str(sdk),
        PAD_METAL_BIN=str(bindir),
        PAD_METAL_LLVM=str(llvm / "lib/llvm-24/bin"),
        LD_LIBRARY_PATH=f"{llvm}/lib/x86_64-linux-gnu:{llvm}/lib/llvm-24/lib",
    )

    obj_c = OUT / "unixnu-coverd.o"
    obj_m = OUT / "coverd_bt.o"
    subprocess.run(
        [
            str(bindir / "clang"),
            "-target", "arm64e-apple-macos27.0",
            "-isysroot", str(sdk),
            "-O2", "-Wall", "-Wextra", "-Werror",
            "-c", "-o", str(obj_c), str(SRC),
        ],
        env=env,
        check=True,
    )
    subprocess.run(
        [
            str(bindir / "clang"),
            "-target", "arm64e-apple-macos27.0",
            "-isysroot", str(sdk),
            "-O2", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
            "-Wno-deprecated-declarations",
            "-c", "-o", str(obj_m), str(SRC_BT),
        ],
        env=env,
        check=True,
    )
    subprocess.run(
        [
            str(bindir / "clang"),
            "-target", "arm64e-apple-macos27.0",
            "-isysroot", str(sdk),
            "-fobjc-arc",
            "-framework", "Foundation",
            "-framework", "CoreFoundation",
            "-framework", "IOKit",
            "-framework", "CoreBluetooth",
            "-framework", "IOBluetooth",
            "-o", str(binary),
            str(obj_c), str(obj_m),
        ],
        env=env,
        check=True,
    )
    subprocess.run([str(llvm / "lib/llvm-24/bin/llvm-strip"), "-x", str(binary)], env=env, check=True)
    subprocess.run(
        [str(bindir / "ldid-metal"), f"-S{ENTITLEMENTS}", "-Hsha256", "-Iorg.unixnu.coverd", str(binary)],
        env=env,
        check=True,
    )

    data = binary.read_bytes()
    magic, cpu, sub, kind, count = struct.unpack_from("<5I", data)
    if (magic, cpu, kind) != (0xfeedfacf, 0x100000c, 2) or sub not in (0x80000002, 0x81000002):
        raise ValueError(f"Unexpected arm64e executable header: {(hex(magic), hex(cpu), hex(sub), kind)}")
    at = 32
    for _ in range(count):
        cmd, size = struct.unpack_from("<2I", data, at)
        if cmd == 0x1d:
            offset, length = struct.unpack_from("<2I", data, at + 8)
            break
        at += size
    else:
        raise ValueError("Missing code signature")
    packed = data[offset : offset + length]
    smagic, send, entries = struct.unpack_from(">3I", packed)
    if smagic != 0xfade0cc0 or send > len(packed):
        raise ValueError("Invalid signature superblob")
    cd = None
    for slot, pos in struct.iter_unpack(">2I", packed[12 : 12 + 8 * entries]):
        limit = pos + struct.unpack_from(">I", packed, pos + 4)[0]
        if slot == 0:
            cd = packed[pos:limit]
            break
    if not cd:
        raise ValueError("Missing CodeDirectory")
    cmagic, csize, _, flags, hashes, ident, specials, pages, limit = struct.unpack_from(">9I", cd)
    name = cd[ident : cd.index(b"\0", ident)].decode()
    page_shift = cd[39]
    page_size = 1 << page_shift
    if (cmagic, csize, limit, name) != (0xfade0c02, len(cd), offset, "org.unixnu.coverd") or not (flags & 2):
        raise ValueError(f"Unexpected CodeDirectory for {name}")
    for i in range(pages):
        start = hashes + 32 * i
        if cd[start : start + 32] != hashlib.sha256(data[i * page_size : min((i + 1) * page_size, limit)]).digest():
            raise ValueError(f"Code page {i} hash mismatch")

    plist = dict(
        Label="org.unixnu.coverd",
        ProgramArguments=["/private/var/ngpu/bin/unixnu-coverd"],
        RunAtLoad=True,
        KeepAlive=True,
        UserName="root",
        ProcessType="Interactive",
        StandardErrorPath="/private/var/log/unixnu-coverd.log",
    )
    plist_path = ld_dir / "org.unixnu.coverd.plist"
    plist_path.write_bytes(plistlib.dumps(plist))

    info = dict(
        cdhash=hashlib.sha256(cd).hexdigest()[:40],
        sha256=hashlib.sha256(data).hexdigest(),
        bytes=len(data),
        cpu_subtype=hex(sub),
        code_directory_page_bytes=page_size,
    )
    report = {
        "built": True,
        "target": "macos27",
        "source": str(SRC.relative_to(ROOT)),
        "cdhash": info["cdhash"],
        "sha256": info["sha256"],
        "bytes": info["bytes"],
        "code_directory_page_bytes": info["code_directory_page_bytes"],
        "files": {
            "bin/unixnu-coverd": info["sha256"],
            "Library/LaunchDaemons/org.unixnu.coverd.plist": hashlib.sha256(plist_path.read_bytes()).hexdigest(),
        },
    }
    (OUT / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"SUCCESS: unixnu-coverd cdhash={info['cdhash']} bytes={info['bytes']} sha256={info['sha256'][:16]}...")


if __name__ == "__main__":
    main()
