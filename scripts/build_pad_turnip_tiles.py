#!/usr/bin/env python3
"""Build sheng's independent Turnip tile optimization for the OPD2404 guarded Metal driver."""
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys

from build_pad_guarded_metal import seal_resources, sha, signed_gpu_binary, signed_plugin, write_json


ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / ".cache/pad-metal-linux"
BASE = WORK / "tree"
STAGE = WORK / "sheng-tile"
GUARDED = ROOT / "out/gpu-a750-inputs/linux-metal-guarded"
OUT = GUARDED.with_name("linux-metal-sheng-tiles")
CORE = "10eccf96e78a06d0a1b271e500fe1bc1f473e2bf"
PATCH = "patches/mesa/turnip-skip-invisible-tiles-and-clip-render-area.patch"
PATCH_SHA = "c28d555ddbb49c5a371d71498d62777a4d6a7b73aa77452d3242d51d075d8da7"
BUNDLE = "NativeAdrenoMetal.bundle"


def tool_environment():
    llvm = WORK / "llvm-apt/sysroot/usr"
    sdk = WORK / "sdk-extract/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk"
    return dict(os.environ, PAD_METAL_SDK=str(sdk), PAD_METAL_BIN=str(WORK/"bin"),
                PAD_METAL_LLVM=str(llvm/"lib/llvm-24/bin"),
                PATH=f"{WORK}/bin:{WORK}/shader-tools/usr/bin:{os.environ['PATH']}",
                LD_LIBRARY_PATH=f"{llvm}/lib/x86_64-linux-gnu:{llvm}/lib/llvm-24/lib:{WORK}/shader-tools/usr/lib/x86_64-linux-gnu")


def build_turnip(env, stage=STAGE, patches=((PATCH, PATCH_SHA),), drivers=BASE / "drivers"):
    cache = stage / ".cache"
    cache.mkdir(parents=True, exist_ok=True)
    for name in ("scripts", "patches"):
        shutil.copytree(BASE/name, stage/name, dirs_exist_ok=True, symlinks=True)
    for link, target in [(stage/"drivers", drivers), (cache/"mesa-venv", BASE/".cache/mesa-venv")]:
        if not link.exists() and link != target:
            link.symlink_to(target, target_is_directory=True)
        if link.resolve() != target.resolve():
            raise ValueError(f"Unexpected GPU build input at {link}")
    mesa = cache / "mesa-work"
    if not mesa.exists():
        subprocess.run(["cp", "--reflink=auto", "-a", BASE/".cache/mesa-work", mesa], check=True)
    inputs = stage / "scripts/data/adreno-compiler-inputs.json"
    pins = json.loads(inputs.read_text())
    base_count = len(pins["patches"])
    for name, digest, *local in patches:
        patch = Path(local[0]).read_bytes() if local else subprocess.check_output(["git", "-C", ROOT/"sources/UniXNU", "show", f"{CORE}:{name}"])
        if hashlib.sha256(patch).hexdigest() != digest:
            raise ValueError(f"Unexpected upstream patch {name}")
        patchfile = stage / name
        patchfile.write_bytes(patch)
        if name not in pins["patches"]:
            pins["patches"].append(name)
    # Older and newer Darwin patches edit the same hunks. Reversing one
    # patch on its own cannot tell whether the complete stack is present.
    verify = runpy.run_path(str(stage/"scripts/mesa_patch_identity.py"))["validate_recorded_patches"]
    for count in range(len(pins["patches"]), base_count - 1, -1):
        try:
            verify(stage, mesa, dict(pins, patches=pins["patches"][:count]))
        except (SystemExit, subprocess.CalledProcessError):
            if count == base_count:
                raise
        else:
            for name in pins["patches"][count:]:
                subprocess.run(["git", "apply", stage/name], cwd=mesa, check=True)
            break
    write_json(inputs, pins)
    # The upstream recipe reconstructs the pinned Mesa source by reversing every registered patch.
    subprocess.run([sys.executable, stage/"scripts/build-turnip-darwin.py", "--target", "macos27"], check=True, env=env)


def trust_modules(path):
    data = path.read_bytes()
    count = struct.unpack_from("<I", data)[0]
    offsets = [*struct.unpack_from(f"<{count}I", data, 4), len(data)]
    if offsets[0] != 4 + 4 * count or offsets != sorted(offsets):
        raise ValueError("Invalid trust module offsets")
    return [data[start:end] for start, end in zip(offsets, offsets[1:])]


def package(env, stage=STAGE, out=OUT, frontend=None, variant=None):
    core_scripts = ROOT / "sources/UniXNU/scripts"
    build = stage / "build/mesa-tu-macos27"
    guarded = json.loads((GUARDED/"plugin-build.json").read_text())
    previous = json.loads((GUARDED/"build.json").read_text())
    for entry in ("addon", "owner_trust"):
        if sha(ROOT/previous[entry]["path"]) != previous[entry]["sha256"]:
            raise ValueError("Guarded Metal package differs from its record")
    bundle = out / "staging" / BUNDLE
    shutil.copytree(GUARDED/"staging"/BUNDLE, bundle, dirs_exist_ok=True)
    contents = bundle / "Contents"
    binary = contents / "MacOS/NativeAdrenoMetal"
    if sha(binary) != guarded["plugin"]["sha256"]:
        raise ValueError("Guarded Metal bridge differs from its signed baseline")
    if frontend:
        shutil.copyfile(frontend / BUNDLE / "Contents/MacOS/NativeAdrenoMetal", binary)
    turnip = contents / "MacOS/libvulkan_freedreno.dylib"
    shutil.copyfile(build/"src/freedreno/vulkan"/turnip.name, turnip)
    llvm = Path(env["PAD_METAL_LLVM"])
    def run(*args):
        subprocess.run(args, check=True, env=env)
    run(llvm/"llvm-strip", "-x", turnip)
    run(sys.executable, BASE/"scripts/macho-self-bind-weak-imports.py", turnip)
    signer = WORK / "bin/ldid-metal"
    turnip_id = "org.blu-sharky.turnip"
    run(signer, "-S", "-Hsha256", "-I"+turnip_id, turnip)
    dylib_info = signed_gpu_binary(turnip, 6, turnip_id, {})
    uuid_text = subprocess.check_output([llvm/"llvm-dwarfdump", "--uuid", turnip], text=True, env=env)
    uuid = re.search(r"UUID:\s+([0-9A-Fa-f-]{36})", uuid_text)[1].replace("-", "").lower()
    metadata = contents / "Resources/gpu-build.json"
    manifest = json.loads(metadata.read_text())
    if frontend:
        if "bridge" in variant:
            identity = variant["bridge"]["identity"]
            if identity["runtime"] == manifest["runtime"] or identity["component"] != variant["metal_revision"]:
                raise ValueError("The authenticated driver bridge needs a distinct, matching cache identity")
            manifest.update(runtime=identity["runtime"], bridge_component=identity["component"])
        manifest["component"] = variant["metal_revision"]
        manifest["metal_source_sha256"] = (frontend / "metal-build-id.txt").read_text().strip()
    profile = json.loads((build/"builtin-build-profile.json").read_text())
    if uuid == manifest["turnip_uuid"] or profile["source_id"] == manifest["turnip"]["source_id"]:
        raise ValueError("Candidate reused the previous Turnip cache identity")
    manifest.update(turnip=profile, turnip_uuid=uuid, cache_build=manifest["runtime"]+"-"+uuid)
    write_json(metadata, manifest)
    seal = seal_resources(contents)
    run(signer, "-S", "-Hsha256", "-Iorg.blu-sharky.NativeAdrenoMetal",
        f"-E1:{contents/'Info.plist'}", f"-E3:{seal}", binary)
    plugin = signed_plugin(binary, contents)
    prefix = "GPUBundles/"+BUNDLE
    addon = out / "gpu-addon.bin"
    run(sys.executable, core_scripts/"addon-add-dir.py", GUARDED/"gpu-addon.bin", addon, prefix, bundle)
    read = runpy.run_path(str(core_scripts/"addon-add-dir.py"))["read"]
    old_entries = {name:(mode,body) for name,mode,body in read(GUARDED/"gpu-addon.bin")}
    actual = {name:(mode,body) for name,mode,body in read(addon)}
    expected = old_entries.copy()
    for rel in ("MacOS/libvulkan_freedreno.dylib", "MacOS/NativeAdrenoMetal", "Resources/gpu-build.json", "_CodeSignature/CodeResources"):
        name = prefix + "/Contents/" + rel
        expected[name] = (old_entries[name][0], (contents/rel).read_bytes())
    if actual != expected:
        raise ValueError("Unexpected change in the GPU addon")
    trust = out / "owner-trust.bundle"
    digests = sorted([dylib_info["cdhash"], plugin["cdhash"]])
    run(sys.executable, core_scripts/"trust-append-module.py", GUARDED/"owner-trust.bundle", trust, *digests)
    modules = trust_modules(trust)
    if modules[:-1] != trust_modules(GUARDED/"owner-trust.bundle") or struct.unpack_from("<I",modules[-1],20)[0] != 2:
        raise ValueError("Original trust modules or new entry count differ")
    if modules[-1][24:] != b"".join(bytes.fromhex(digest) + bytes((2,0,0,0)) for digest in digests):
        raise ValueError("New trust module does not match the two signed binaries")
    record = dict(upstream_core=CORE, patch=PATCH, patch_sha256=PATCH_SHA,
        kernel_abi="existing unscoped submit", bridge=guarded["bridge"]["identity"],
        upstream_guard_sha256=guarded["upstream_guard_sha256"], plugin=plugin, turnip=dylib_info,
        turnip_source_id=profile["source_id"], turnip_uuid=uuid, cache_build=manifest["cache_build"],
        resource_seal_sha256=sha(seal), hardware_measurement=None)
    if variant:
        record.update(variant)
    write_json(out/"plugin-build.json", record)
    write_json(out/"build.json", dict(plugin_metadata=str((out/"plugin-build.json").relative_to(ROOT)),
        addon=dict(path=str(addon.relative_to(ROOT)),sha256=sha(addon)),
        owner_trust=dict(path=str(trust.relative_to(ROOT)),sha256=sha(trust))))


if __name__ == "__main__":
    environment = tool_environment()
    build_turnip(environment)
    package(environment)
