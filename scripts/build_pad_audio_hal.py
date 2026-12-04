#!/usr/bin/env python3
"""Cross-compile and sign the OPD2404 CoreAudio HAL AudioServerPlugIn bundle on Linux."""
import argparse
import hashlib
import json
import os
import plistlib
import struct
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOLS = Path(".cache/caihong-metal-r3")
SDK = Path(".cache/caihong-metal-sdk/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk")
SHENG = ROOT / "sources/UniXNU-sheng"
SRC = SHENG / "hal/ShengAudioPlugIn.c"
OUT = ROOT / "out/power-caihong/audio-hal"
BUNDLE_REL = "Library/Audio/Plug-Ins/HAL/OPD2404Audio.driver"
BUNDLE_ID = "org.unixnu.opd2404.audio"


def verify_and_cdhash(binary: Path, expected_ident: str) -> dict:
    data = binary.read_bytes()
    magic, cpu, sub, kind, count = struct.unpack_from("<5I", data)
    # kind 8 = MH_BUNDLE
    if (magic, cpu, kind) != (0xfeedfacf, 0x100000c, 8) or sub not in (0x80000002, 0x81000002):
        raise ValueError(f"Unexpected arm64e bundle header: {(hex(magic), hex(cpu), hex(sub), kind)}")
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
    cmagic, csize, _, flags, hashes, ident, _, pages, limit = struct.unpack_from(">9I", cd)
    name = cd[ident : cd.index(b"\0", ident)].decode()
    hash_size, hash_type, _, page_shift = cd[36:40]
    page_size = 16384
    if ((cmagic, csize, limit, name) != (0xfade0c02, len(cd), offset, expected_ident) or
            not (flags & 2) or (hash_size, hash_type, page_shift) != (32, 2, 14) or
            pages != (limit + page_size - 1) // page_size or hashes + pages * hash_size > csize):
        raise ValueError(f"Unexpected CodeDirectory for {name}")
    for i in range(pages):
        start = hashes + hash_size * i
        if cd[start : start + hash_size] != hashlib.sha256(data[i * page_size : min((i + 1) * page_size, limit)]).digest():
            raise ValueError(f"Code page {i} hash mismatch")
    return dict(
        cdhash=hashlib.sha256(cd).hexdigest()[:40],
        sha256=hashlib.sha256(data).hexdigest(),
        bytes=len(data),
        cpu_subtype=hex(sub),
        code_directory_page_bytes=page_size,
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=OUT, help="Directory for the HAL bundle and signed file receipt")
    parser.add_argument("--toolchain", type=Path, default=TOOLS, help="Isolated macOS arm64e toolchain root")
    parser.add_argument("--sdk", type=Path, default=SDK, help="macOS SDK for the selected profile")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    bundle = output / BUNDLE_REL
    contents = bundle / "Contents"
    macos_dir = contents / "MacOS"
    macos_dir.mkdir(parents=True, exist_ok=True)
    binary = macos_dir / "OPD2404Audio"

    bindir = args.toolchain / "bin"
    llvm = args.toolchain / "llvm/usr/lib"
    env = dict(os.environ)
    llvm_libs = [str(llvm / "x86_64-linux-gnu"), str(llvm / "llvm-24/lib")]
    if env.get("LD_LIBRARY_PATH"):
        llvm_libs.append(env["LD_LIBRARY_PATH"])
    env["LD_LIBRARY_PATH"] = ":".join(llvm_libs)

    subprocess.run(
        [
            str(bindir / "clang"),
            "-target", "arm64e-apple-macos27.0",
            "-isysroot", str(args.sdk),
            "-I", str(SHENG / "package"),
            "-O2", "-g0",
            "-Wall", "-Wextra", "-Werror",
            "-bundle",
            "-fvisibility=hidden",
            "-framework", "CoreFoundation",
            "-framework", "IOKit",
            "-o", str(binary),
            str(SRC),
        ],
        env=env,
        check=True,
    )
    subprocess.run([bindir / "llvm-strip", "-x", binary], env=env, check=True)
    subprocess.run(
        [bindir / "ldid16k", "-S", "-Hsha256", f"-I{BUNDLE_ID}", binary],
        env=env,
        check=True,
    )

    info = plistlib.loads((SHENG / "hal/Info.plist").read_bytes())
    info["CFBundleExecutable"] = "OPD2404Audio"
    info["CFBundleIdentifier"] = BUNDLE_ID
    info["CFBundleName"] = "OPD2404Audio"
    info["CFBundleSupportedPlatforms"] = ["MacOSX"]
    info.pop("MinimumOSVersion", None)
    info["LSMinimumSystemVersion"] = "27.0"
    plist_path = contents / "Info.plist"
    plist_path.write_bytes(plistlib.dumps(info))

    meta = verify_and_cdhash(binary, BUNDLE_ID)
    plist_sha = hashlib.sha256(plist_path.read_bytes()).hexdigest()
    report = {
        "built": True,
        "target": "macos27",
        "source": str(SRC.relative_to(ROOT)),
        "bundle": BUNDLE_REL,
        "cdhash": meta["cdhash"],
        "sha256": meta["sha256"],
        "bytes": meta["bytes"],
        "cpu_subtype": meta["cpu_subtype"],
        "code_directory_page_bytes": meta["code_directory_page_bytes"],
        "files": {
            f"{BUNDLE_REL}/Contents/MacOS/OPD2404Audio": meta["sha256"],
            f"{BUNDLE_REL}/Contents/Info.plist": plist_sha,
        },
    }
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"SUCCESS: OPD2404Audio.driver cdhash={meta['cdhash']} bytes={meta['bytes']} sha256={meta['sha256'][:16]}...")


if __name__ == "__main__":
    main()
