#!/usr/bin/env python3
"""Prepare the narrow Linux host interfaces needed by the project's boot shim."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tarfile
import tempfile
import urllib.request


ROOT = Path(__file__).resolve().parents[1]
SYMBOLS = ("_fprintf", "___stderrp")


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def link_stub(path, exports):
    # A standard MH_DYLIB_STUB is host link metadata, never a runtime library.
    # Resolve only the two symbols the unchanged project C source consumes.
    available = set(re.findall(r"(?<![\w])(_[A-Za-z0-9_$]+)", exports))
    if not set(SYMBOLS) <= available or "arm64e-macos" not in exports:
        raise ValueError("Original macOS umbrella does not export the required arm64e interface")
    version = re.search(r"current-version:\s+([0-9.]+)", exports).group(1)
    numbers = [int(part) for part in version.split(".")] + [0, 0]
    current = numbers[0] << 16 | numbers[1] << 8 | numbers[2]
    strings, symbols = b"\0", b""
    for index, name in enumerate(SYMBOLS):
        offset = len(strings)
        strings += name.encode() + b"\0"
        symbols += struct.pack("<IBBHQ", offset, 0xF, 1, 0, 0x100000000 + index * 8)
    segment = struct.pack("<II16sQQQQiiII", 0x19, 152, b"__TEXT", 0x100000000, 0x4000, 0, 0, 7, 5, 1, 0)
    segment += struct.pack("<16s16sQQIIIIIIII", b"__text", b"__TEXT", 0x100000000, 16, 0, 3, 0, 0, 0, 0, 0, 0)
    install = b"/usr/lib/libSystem.B.dylib\0"
    size = (24 + len(install) + 7) & ~7
    identity = struct.pack("<6I", 0xD, size, 24, 2, current, 1 << 16) + install
    identity += bytes(size - len(identity))
    build = struct.pack("<6I", 0x32, 24, 1, 27 << 16, 27 << 16, 0)
    offset = 32 + len(segment) + len(identity) + 24 + 80 + len(build)
    symtab = struct.pack("<6I", 2, 24, offset, 2, offset + len(symbols), len(strings))
    dysym = struct.pack("<20I", 0xB, 80, 0, 0, 0, 2, 2, 0, *([0] * 12))
    commands = segment + identity + symtab + dysym + build
    header = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0x80000002, 9, 5, len(commands), 0x84, 0)
    path.write_bytes(header + commands + symbols + strings)


def main():
    spec = json.loads((ROOT / "sources/UniXNU/scripts/appsync/signer-sources.json").read_text())["ldid"]
    archive = ROOT / ".cache/ldid-linux.tar.gz"
    if not archive.exists():
        urllib.request.urlretrieve(spec["url"], archive)
    if sha(archive) != spec["sha256"]:
        raise SystemExit("Pinned signer source archive differs")
    patch = ROOT / "toolchain/ldid-pad.patch"
    key = hashlib.sha256(patch.read_bytes()).hexdigest()[:16]
    work = ROOT / ".cache" / ("ldid-native-" + key)
    source = work / spec["directory"]
    if not source.exists():
        work.mkdir(parents=True, exist_ok=True)
        with tarfile.open(archive) as stream:
            stream.extractall(work, filter="data")
        subprocess.run(["patch", "-p1", "-i", patch], cwd=source, check=True, stdout=subprocess.DEVNULL)
    subprocess.run(["make", "-j4", "CXX=/usr/bin/clang++-21", "VERSION=2.1.5-unixnu-pad16k"], cwd=source, check=True)
    tools = ROOT / ".cache/runtime-tools"
    tools.mkdir(exist_ok=True)
    shutil.copy2(source / "ldid", tools / "ldid16k")
    image = json.loads((ROOT / "evidence/macos-root-images.json").read_text())["images"]["SystemOS"]
    original = ROOT / image["image"]
    if sha(original) != image["sha256"]:
        raise SystemExit("Original SystemOS image differs from the selected profile")
    ipsw = tools / "ipsw"
    ipsw_record = json.loads((ROOT / "evidence/linux-image-tools.json").read_text())
    if sha(ipsw) != ipsw_record["binary_sha256"]:
        raise SystemExit("Unrecorded dyld metadata reader")
    sdk = ROOT / ".cache/pad-boot-link-sdk"
    (sdk / "usr/lib").mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=ROOT / ".cache", prefix="boot-link-interface-") as directory:
        temp = Path(directory)
        mount, output = temp / "systemos", temp / "interfaces"
        mount.mkdir()
        output.mkdir()
        # Sealed catalog nodes have no object header/checksum. linux-apfs's
        # optional cknodes Fletcher check rejects those valid nodes. The input
        # has already matched its complete profile SHA-256, and stays read-only.
        subprocess.run(["mount", "-t", "apfs", "-o", "loop,ro", original, mount], check=True)
        try:
            cache = mount / "System/Library/dyld/dyld_shared_cache_arm64e"
            subprocess.run([ipsw, "dyld", "tbd", cache, "/usr/lib/libSystem.B.dylib", "--output", output], check=True)
        finally:
            subprocess.run(["umount", mount], check=True)
        metadata = (output / "libSystem.B.dylib.tbd").read_bytes()
        (sdk / "libSystem.B.dylib.tbd").write_bytes(metadata)
        link_stub(sdk / "usr/lib/libSystem.dylib", metadata.decode())
    record = dict(systemos_sha256=image["sha256"], interface_metadata_sha256=sha(sdk / "libSystem.B.dylib.tbd"),
                  link_stub_sha256=sha(sdk / "usr/lib/libSystem.dylib"), verified_exports=list(SYMBOLS),
                  runtime_implementation_in_stub=False, signer_source=spec,
                  signer_patch_sha256=sha(patch), signer_binary_sha256=sha(tools / "ldid16k"),
                  code_signature_page_size=16384, test_suites_run=False)
    (ROOT / "evidence/macos-boot-tools.json").write_text(json.dumps(record, indent=2) + "\n")


if __name__ == "__main__":
    main()
