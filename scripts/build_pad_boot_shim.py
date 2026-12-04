#!/usr/bin/env python3
"""Build the owner apfs_boot_util shim for macOS and stage it into the runtime addon.

The kernel shows bootshim/apfs_boot_util over apfs.fs/Contents/Resources when the
payload carries apfs-boot-shim=1. The addon must hold the signed file and the owner
trust bundle must contain its CDHash, otherwise launchd runs Apple's original tool
and mount-phase-1 aborts on the missing xART volume.

Run inside the isolated Linux macOS toolchain (WSL), passing the arm64e clang
wrapper, the macOS SDK and the 16 KiB-page ldid. The Metal runtime addon and trust
are rebuilt in place after verified backups.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "sources/UniXNU/scripts"
SOURCE = CORE / "macos-boot-shims/apfs_boot_util.c"
IDENTIFIER = "org.unixnu.apfs_boot_util"


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def trust_contains(data, cdhash):
    count = struct.unpack_from("<I", data)[0]
    starts = list(struct.unpack_from(f"<{count}I", data, 4)) + [len(data)]
    expected = bytes.fromhex(cdhash)
    for start, end in zip(starts, starts[1:]):
        module = data[start:end]
        if len(module) < 24 or struct.unpack_from("<I", module)[0] != 2:
            continue
        entries = struct.unpack_from("<I", module, 20)[0]
        if len(module) != 24 + 24 * entries:
            raise SystemExit("the owner trust bundle contains an invalid version-2 module")
        for offset in range(24, len(module), 24):
            if module[offset:offset + 21] == expected + b"\x02":
                return True
    return False


def build_shim(clang, sdk, ldid, out):
    out.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    toolchain = Path(clang).resolve().parents[1]
    llvm_lib = toolchain / "llvm/usr/lib/x86_64-linux-gnu"
    if llvm_lib.is_dir():
        env["LD_LIBRARY_PATH"] = str(llvm_lib) + (":" + env["LD_LIBRARY_PATH"] if env.get("LD_LIBRARY_PATH") else "")
    obj = out / "apfs_boot_util.o"
    exe = out / "apfs_boot_util"
    subprocess.run([str(clang), "-target", "arm64e-apple-macos27.0", "-isysroot", str(sdk),
                    "-O2", "-Wall", "-Werror", "-c", str(SOURCE), "-o", str(obj)],
                   check=True, env=env)
    subprocess.run([str(clang), "-target", "arm64e-apple-macos27.0", "-isysroot", str(sdk),
                    str(obj), "-o", str(exe)], check=True, env=env)
    subprocess.run([str(ldid), "-S", "-Hsha256", "-I" + IDENTIFIER, str(exe)], check=True)
    sys.path.insert(0, str(ROOT / "toolchain"))
    import macho_signature
    info = macho_signature.inspect(exe, identifier=IDENTIFIER)
    if info["code_signature_page_size"] != 16384 or not info["adhoc"]:
        raise SystemExit("the shim signature is not the 16 KiB ad-hoc form")
    return exe, info


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", required=True, type=Path,
                        help="runtime.json holding the addon and owner trust records")
    parser.add_argument("--clang", default=".cache/caihong-metal-r3/bin/clang")
    parser.add_argument("--ldid", default=".cache/caihong-metal-r3/bin/ldid16k")
    parser.add_argument("--sdk", default=".cache/caihong-metal-sdk/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk")
    parser.add_argument("--output", type=Path, default=ROOT / "out/caihong-12g/bootshim")
    opts = parser.parse_args()

    runtime_path = opts.runtime.resolve()
    runtime = json.loads(runtime_path.read_text())
    addon = (ROOT / runtime["addon"]["path"]).resolve()
    trust = (ROOT / runtime["owner_trust"]["path"]).resolve()
    if sha(addon) != runtime["addon"]["sha256"] or sha(trust) != runtime["owner_trust"]["sha256"]:
        raise SystemExit("the runtime addon or owner trust differs from its record")

    exe, info = build_shim(opts.clang, opts.sdk, opts.ldid, opts.output)
    codec = runpy.run_path(str(CORE / "addon-add-dir.py"))
    entries = codec["read"](addon)
    shim_path = "bootshim/apfs_boot_util"
    shim = (shim_path, 0o755, exe.read_bytes())
    if len({entry[0] for entry in entries}) != len(entries):
        raise SystemExit("the runtime addon contains duplicate paths")
    addon_changes = shim not in entries
    trust_changes = not trust_contains(trust.read_bytes(), info["cdhash"])
    with (tempfile.TemporaryDirectory(dir=addon.parent) as addon_folder,
          tempfile.TemporaryDirectory(dir=trust.parent) as trust_folder):
        candidate = Path(addon_folder) / addon.name
        if addon_changes:
            merged = [entry for entry in entries if entry[0] != shim_path] + [shim]
            codec["write"](candidate, merged)
            if codec["read"](candidate) != merged:
                raise SystemExit("the runtime addon does not match the signed shim and its original entries")

        trust_candidate = Path(trust_folder) / trust.name
        if trust_changes:
            subprocess.run([sys.executable, str(CORE / "trust-append-module.py"), str(trust),
                            str(trust_candidate), info["cdhash"]], check=True)
            if not trust_contains(trust_candidate.read_bytes(), info["cdhash"]):
                raise SystemExit("the owner trust module does not hold the shim CDHash")

        for original, suffix in ((addon, ".before-shim"), (trust, ".before-shim"),
                                 (runtime_path, ".before-shim")):
            backup = original.with_suffix(original.suffix + suffix)
            if not backup.exists():
                shutil.copyfile(original, backup)
        if addon_changes:
            candidate.replace(addon)
        if trust_changes:
            trust_candidate.replace(trust)

    runtime["addon"] = dict(path=str(addon.relative_to(ROOT)), sha256=sha(addon), bytes=addon.stat().st_size)
    runtime["owner_trust"] = dict(path=str(trust.relative_to(ROOT)), sha256=sha(trust), bytes=trust.stat().st_size)
    runtime["boot_shim"] = dict(path=str(exe.relative_to(ROOT)), sha256=sha(exe), bytes=exe.stat().st_size,
                                cdhash=info["cdhash"], identifier=IDENTIFIER,
                                code_signature_page_size=info["code_signature_page_size"],
                                source=str(SOURCE.relative_to(ROOT)))
    temporary = runtime_path.with_suffix(".pending")
    temporary.write_text(json.dumps(runtime, indent=2) + "\n")
    temporary.replace(runtime_path)
    print(json.dumps({k: runtime[k] for k in ("addon", "owner_trust", "boot_shim")}, indent=2))


if __name__ == "__main__":
    main()
