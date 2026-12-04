#!/usr/bin/env python3
"""Build the guarded AdrenoMetal bundle in caihong's prepared Linux Metal tree."""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import struct
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / ".cache/pad-metal-linux"
TREE = WORK / "tree"
BUILD = TREE / "build/adreno-metal-plugin-macos27-linux"
BASE = ROOT / "out/gpu-a750-inputs/linux-metal-metallib"
OUT = BASE.with_name("linux-metal-guarded")
GUARD = ROOT / "patches/adreno-metal/upstream/0064-copies-leave-unreachable-pages-alone.patch"
RECIPE_SHA = "b87153a5d025dd0eeb0b98150a362ca016f5c2ec263ed3a9a05ff40f69feae9a"
GUARD_SHA = "6396a317d7163c1ed7432ca4dd6bc88706568de66666598bccdd8bac12547b8c"


def sha(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n")


def signed_gpu_binary(path, expected_kind, identifier, resources):
    data = path.read_bytes()
    magic, cpu, sub, kind, count = struct.unpack_from("<5I", data)
    if (magic, cpu, sub, kind) != (0xfeedfacf, 0x100000c, 0x80000002, expected_kind):
        raise ValueError(f"Unexpected arm64e Mach-O type for {path.name}")
    at = 32
    for _ in range(count):
        cmd, size = struct.unpack_from("<2I", data, at)
        if cmd == 0x1d:
            offset, length = struct.unpack_from("<2I", data, at + 8)
            break
        at += size
    else:
        raise ValueError("Missing code signature")
    packed = data[offset:offset + length]
    magic, end, entries = struct.unpack_from(">3I", packed)
    if magic != 0xfade0cc0 or end > len(packed):
        raise ValueError("Invalid signature superblob")
    blobs = {}
    for slot, pos in struct.iter_unpack(">2I", packed[12:12 + 8 * entries]):
        limit = pos + struct.unpack_from(">I", packed, pos + 4)[0]
        if limit > end or slot in blobs:
            raise ValueError("Invalid signature slot")
        blobs[slot] = packed[pos:limit]
    cd = blobs[0]
    magic, size, _, flags, hashes, ident, specials, pages, limit = struct.unpack_from(">9I", cd)
    name = cd[ident:cd.index(b"\0", ident)].decode()
    if (magic, size, limit, cd[36:40], name) != (0xfade0c02, len(cd), offset, bytes((32, 2, 0, 12)), identifier) or not flags & 2:
        raise ValueError("Unexpected Metal signing geometry or identifier")
    if pages != (limit + 4095) // 4096 or specials < max(resources, default=0):
        raise ValueError("Incomplete code signature")
    def check(slot, digest):
        start = hashes + 32 * slot
        if cd[start:start + 32] != digest:
            raise ValueError(f"Signature hash mismatch in slot {slot}")
    for i in range(pages):
        check(i, hashlib.sha256(data[i*4096:min((i+1)*4096, limit)]).digest())
    blobs.update({slot: file.read_bytes() for slot, file in resources.items()})
    for i in range(1, specials + 1):
        check(-i, hashlib.sha256(blobs[i]).digest() if i in blobs else bytes(32))
    return dict(cdhash=hashlib.sha256(cd).hexdigest()[:40], sha256=sha(path), bytes=len(data),
                identifier=name, signature_pages=pages, code_directory_page_bytes=4096)


def signed_plugin(path, contents):
    return signed_gpu_binary(path, 8, "org.blu-sharky.NativeAdrenoMetal",
                             {1: contents / "Info.plist", 3: contents / "_CodeSignature/CodeResources"})


def seal_resources(contents):
    seal = contents / "_CodeSignature/CodeResources"
    resources = plistlib.loads(seal.read_bytes())
    for name, sealed in resources["files2"].items():
        body = (contents/name).read_bytes()
        sealed.update(hash=hashlib.sha1(body).digest(), hash2=hashlib.sha256(body).digest())
        if name in resources["files"]:
            resources["files"][name] = sealed["hash"]
    seal.write_bytes(plistlib.dumps(resources))
    return seal


def main():
    OUT.mkdir(exist_ok=True)
    patch_dir = TREE / "drivers/AdrenoMetal/bridge/patches"
    if sha(GUARD) != GUARD_SHA:
        raise SystemExit("Unexpected upstream Metal guard")
    shutil.copyfile(GUARD, patch_dir / GUARD.name)
    recipe = TREE / "scripts/build-adreno-metal-bridge.py"
    original = (ROOT / "sources/UniXNU/scripts" / recipe.name).read_bytes()
    old = b"    '0063-main-optimizations-on-development-46e7cc96.patch']]"
    updated = original if hashlib.sha256(original).hexdigest() == RECIPE_SHA else original.replace(
        old, old[:-2] + b",\n    '" + GUARD.name.encode() + b"']]")
    if hashlib.sha256(updated).hexdigest() != RECIPE_SHA:
        raise SystemExit("The registered bridge recipe differs from UniXNU PR 309")
    recipe.write_bytes(updated)
    llvm = WORK / "llvm-apt/sysroot/usr"
    sdk = WORK / "sdk-extract/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk"
    bindir = WORK / "bin"
    env = dict(os.environ, PATH=f"{bindir}:/root/.cargo/bin:{os.environ['PATH']}", RUSTUP_HOME=str(WORK/"rustup"),
               CARGO_HOME=str(WORK/"cargo"), CARGO_NET_OFFLINE="true", SDKROOT=str(sdk), PAD_METAL_SDK=str(sdk),
               PAD_METAL_BIN=str(bindir), PAD_METAL_LLVM=str(llvm/"lib/llvm-24/bin"),
               LD_LIBRARY_PATH=f"{llvm}/lib/x86_64-linux-gnu:{llvm}/lib/llvm-24/lib",
               CC_arm64e_apple_darwin=str(bindir/"clang"), CXX_arm64e_apple_darwin=str(bindir/"clang++"),
               AR_arm64e_apple_darwin=str(bindir/"llvm-ar"))
    def run(*args):
        subprocess.run(args, env=env, check=True)
    run(sys.executable, recipe, "--target", "macos27", "--source", WORK/"metal2vulkan", "--reuse-current")
    bridge = TREE/"build/adreno-metal-bridge/macos27/libadreno_metal_bridge.a"
    record = json.loads(bridge.with_suffix(".a.json").read_text())
    identity = record["identity"]
    if sha(bridge) != record["sha256"]:
        raise ValueError("Bridge archive mismatch")
    run(llvm/"lib/llvm-24/bin/llvm-objcopy", f"--redefine-syms={BUILD/'rust-pac-symbols.txt'}", bridge, BUILD/"libadreno_metal_bridge_pac.a")
    run("bash", WORK/"build-plugin-linux.sh")
    bundle = Path("NativeAdrenoMetal.bundle")
    staged = OUT/"staging"/bundle
    shutil.copytree(BASE/"staging"/bundle, staged, dirs_exist_ok=True)
    contents = staged/"Contents"
    binary = contents/"MacOS/NativeAdrenoMetal"
    shutil.copy2(BUILD/bundle/"Contents/MacOS/NativeAdrenoMetal", binary)
    metadata = contents/"Resources/gpu-build.json"
    manifest = json.loads(metadata.read_text())
    if manifest["runtime"] == identity["runtime"]:
        raise ValueError("Guarded bridge kept the prior shader cache identity")
    turnip = contents/"MacOS/libvulkan_freedreno.dylib"
    if sha(turnip) != json.loads((BASE/"plugin-build.json").read_text())["turnip"]["sha256"]:
        raise ValueError("Baseline Turnip changed")
    uuid = re.search(r"UUID:\s+([0-9a-fA-F-]{36})", (BUILD/"turnip-uuid.txt").read_text())[1]
    if uuid.replace("-", "").lower() != manifest["turnip_uuid"]:
        raise ValueError("Different Turnip build")
    manifest.update(runtime=identity["runtime"], bridge_component=identity["component"],
                    metal_source_sha256=(BUILD/"metal-build-id.txt").read_text().strip(),
                    cache_build=identity["runtime"]+"-"+manifest["turnip_uuid"])
    write_json(metadata, manifest)
    seal = seal_resources(contents)
    run(bindir/"ldid-metal", "-S", "-Hsha256", "-Iorg.blu-sharky.NativeAdrenoMetal",
        f"-E1:{contents/'Info.plist'}", f"-E3:{seal}", binary)
    plugin = signed_plugin(binary, contents)
    core = ROOT/"sources/UniXNU/scripts"
    addon = OUT/"gpu-addon.bin"
    prefix = "GPUBundles/"+bundle.name
    run(sys.executable, core/"addon-add-dir.py", BASE/"gpu-addon.bin", addon, prefix, staged)
    read = runpy.run_path(str(core/"addon-add-dir.py"))["read"]
    actual = {n: (m,b) for n,m,b in read(addon)}
    previous = {n: (m,b) for n,m,b in read(BASE/"gpu-addon.bin")}
    if actual.keys() != previous.keys():
        raise ValueError("GPU addon paths changed")
    for name, (mode, body) in previous.items():
        if name.startswith(prefix + "/"):
            body = (staged / name.removeprefix(prefix + "/")).read_bytes()
        if actual[name] != (mode, body):
            raise ValueError(f"GPU addon entry mismatch: {name}")
    trust = OUT/"owner-trust.bundle"
    run(sys.executable, core/"trust-append-module.py", BASE/"owner-trust.bundle", trust, plugin["cdhash"])
    write_json(OUT/"plugin-build.json", dict(plugin=plugin, bridge=record, upstream_guard_sha256=GUARD_SHA,
               build_recipe_sha256=RECIPE_SHA, resource_seal_sha256=sha(seal), turnip_sha256=sha(turnip)))
    write_json(OUT/"build.json", dict(plugin_metadata=str((OUT/"plugin-build.json").relative_to(ROOT)),
               addon=dict(path=str(addon.relative_to(ROOT)), sha256=sha(addon)),
               owner_trust=dict(path=str(trust.relative_to(ROOT)), sha256=sha(trust))))


if __name__ == "__main__":
    main()
