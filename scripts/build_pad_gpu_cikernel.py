#!/usr/bin/env python3
"""Rebuild NativeAdrenoMetal with CoreImage CIKernel compile-options support.

Reuses the verified signed Turnip dylib from out/gpu-a750-inputs/linux-metal-upstream-20261126
so only the arm64e Rust bridge (cached once built) and NativeBridgeMetalFrontend.mm are compiled.
"""
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_pad_upstream_gpu_sync as up
from build_pad_guarded_metal import seal_resources, sha, signed_gpu_binary, signed_plugin, write_json
from build_pad_turnip_tiles import BUNDLE, ROOT, WORK, tool_environment

PREV_OUT = ROOT / "out/gpu-a750-inputs/linux-metal-upstream-20261126"
OUT = ROOT / "out/gpu-a750-inputs/linux-metal-upstream-20261126-cikernel"
CI_PATCH = ROOT / "patches/adreno-metal/opd2404-cikernel-compile-options.patch"


def ensure_stage_deps() -> None:
    up.STAGE.mkdir(parents=True, exist_ok=True)
    adreno_dst = up.STAGE / "drivers/Adreno740"
    if not adreno_dst.exists():
        adreno_dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(
            up.UP / "Adreno740",
            adreno_dst,
            ignore=shutil.ignore_patterns(".git", "build", "out", "tests"),
        )
    cache = up.STAGE / ".cache"
    cache.mkdir(parents=True, exist_ok=True)
    for link, target in (
        (up.STAGE / "kits", up.BASE / "kits"),
        (up.STAGE / "build/turnip-smoke", up.BASE / "build/turnip-smoke"),
        (cache / "mesa-work", up.BASE / ".cache/mesa-work"),
    ):
        link.parent.mkdir(parents=True, exist_ok=True)
        if not link.exists():
            link.symlink_to(target, target_is_directory=True)


def prepare_frontend_with_ci_patch() -> Path:
    metal_dst = up.prepare_frontend()
    subprocess.run(["git", "apply", str(CI_PATCH)], cwd=metal_dst, check=True)
    return metal_dst


def build_adreno_pm4(env: dict, build_dir: Path) -> Path:
    obj = build_dir / "AdrenoPM4.o"
    if obj.exists():
        return obj
    build_dir.mkdir(parents=True, exist_ok=True)
    sdk = Path(env["PAD_METAL_SDK"])
    src = up.STAGE / "kits/AdrenoPM4/AdrenoPM4.c"
    cmd = [
        str(Path(env["PAD_METAL_BIN"]) / "clang"),
        "-target", "arm64e-apple-macos27.0",
        "-isysroot", str(sdk),
        "-O2", "-g", "-fstack-protector-strong",
        "-I", str(up.STAGE / "kits/AdrenoPM4"),
        "-c", str(src),
        "-o", str(obj),
    ]
    subprocess.run(cmd, env=env, check=True)
    return obj


def link_and_package(env: dict, metal_dst: Path, auth_archive: Path, auth_record: dict,
                     adreno_rev: str, metal_rev: str, m2v_rev: str) -> None:
    prev_meta = json.loads((PREV_OUT / "plugin-build.json").read_text())
    prev_bundle = PREV_OUT / "staging" / BUNDLE
    prev_turnip = prev_bundle / "Contents/MacOS/libvulkan_freedreno.dylib"
    if not prev_turnip.exists():
        raise SystemExit(f"Missing baseline Turnip dylib at {prev_turnip}")

    build = up.STAGE / "build/adreno-metal-plugin-macos27-linux"
    code = build / BUNDLE / "Contents/MacOS"
    code.mkdir(parents=True, exist_ok=True)
    pm4_obj = build_adreno_pm4(env, build)

    digest = hashlib.sha256()
    for p in sorted(metal_dst.rglob("*")):
        rel = p.relative_to(metal_dst)
        if p.is_file() and ".git" not in rel.parts and rel.parts[0] != "tools" and p.suffix in {".h", ".mm", ".cpp", ".rs", ".patch"}:
            digest.update(str(rel).encode())
            digest.update(p.read_bytes())
    source_id = digest.hexdigest()

    sdk = Path(env["PAD_METAL_SDK"])
    llvm = Path(env["PAD_METAL_LLVM"])
    cmd = [
        str(Path(env["PAD_METAL_BIN"]) / "clang++"),
        "-target", "arm64e-apple-macos27.0", "-isysroot", str(sdk),
        "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fstack-protector-strong",
        f'-DNATIVE_METAL_BUILD_ID="{source_id}"',
        "-std=c++17", "-fobjc-arc", "-Wno-deprecated-declarations", "-Wno-error=unused-but-set-global", "-bundle",
        "-I", str(up.STAGE / "drivers/Adreno740"),
        "-I", str(up.STAGE / "kits/AdrenoPM4"),
        "-I", str(up.STAGE / ".cache/mesa-work/include"),
        "-I", str(up.STAGE / "build/turnip-smoke"),
        str(metal_dst / "NativeAdrenoMetalPlugin.mm"),
        str(metal_dst / "NativeBridgeMetalFrontend.mm"),
        str(pm4_obj),
        str(auth_archive),
        f"-Wl,-map,{build / 'NativeAdrenoMetal.map'}", "-Wl,-dead_strip",
        "-lobjc", "-framework", "Foundation", "-framework", "Metal", "-framework", "IOSurface",
        "-F", str(sdk / "System/Library/PrivateFrameworks"), "-framework", "IOGPU", "-framework", "IOKit",
        "-o", str(code / "NativeAdrenoMetal"),
    ]
    subprocess.run(cmd, env=env, check=True)

    linkmap = (build / "NativeAdrenoMetal.map").read_text()
    if any(bad in linkmap for bad in ("RustPacBoundary.o", "_nmb_pac_call_x", "_nmb_pac_dlsym")) or auth_archive.name not in linkmap:
        raise ValueError("Linked plugin did not use libadreno_metal_authenticated.a exclusively")

    if OUT.exists():
        shutil.rmtree(OUT)
    bundle = OUT / "staging" / BUNDLE
    shutil.copytree(prev_bundle, bundle)
    contents = bundle / "Contents"
    binary = contents / "MacOS/NativeAdrenoMetal"
    turnip = contents / "MacOS/libvulkan_freedreno.dylib"
    shutil.copyfile(code / "NativeAdrenoMetal", binary)

    subprocess.run([str(llvm / "llvm-strip"), "-x", str(binary)], check=True, env=env)

    dylib_info = signed_gpu_binary(turnip, 6, "org.blu-sharky.turnip", {})
    uuid_text = subprocess.check_output([str(llvm / "llvm-dwarfdump"), "--uuid", str(turnip)], text=True, env=env)
    uuid = re.search(r"UUID:\s+([0-9A-Fa-f-]{36})", uuid_text)[1].replace("-", "").lower()

    metadata = contents / "Resources/gpu-build.json"
    manifest = json.loads(metadata.read_text())
    manifest.update(
        runtime=auth_record["identity"]["runtime"],
        bridge_component=metal_rev,
        component=metal_rev,
        metal_source_sha256=source_id,
        turnip_uuid=uuid,
        cache_build=f"{auth_record['identity']['runtime']}-{uuid}",
    )
    write_json(metadata, manifest)

    signer = str(WORK / "bin/ldid-metal")
    seal = seal_resources(contents)
    subprocess.run([
        signer, "-S", "-Hsha256", "-Iorg.blu-sharky.NativeAdrenoMetal",
        f"-E1:{contents / 'Info.plist'}", f"-E3:{seal}", str(binary),
    ], check=True, env=env)
    plugin_info = signed_plugin(binary, contents)

    record = dict(
        prev_meta,
        board_frontend_fixes=list(prev_meta["board_frontend_fixes"]) + [
            "patches/adreno-metal/opd2404-cikernel-compile-options.patch",
        ],
        bridge=auth_record,
        plugin=plugin_info,
        turnip=dylib_info,
        turnip_uuid=uuid,
        cache_build=manifest["cache_build"],
        abi_header_sha256=sha(up.STAGE / "drivers/Adreno740/NativeAdrenoABI.h"),
        frontend_sha256=sha(metal_dst / "NativeBridgeMetalFrontend.mm"),
    )
    write_json(OUT / "plugin-build.json", record)
    print(f"BUILT: {OUT}", flush=True)
    print(f"  NativeAdrenoMetal cdhash = {plugin_info['cdhash']} ({plugin_info['bytes']} B)", flush=True)
    print(f"  Turnip dylib      cdhash = {dylib_info['cdhash']} ({dylib_info['bytes']} B)", flush=True)
    print(f"  cache_build              = {manifest['cache_build']}", flush=True)


def main() -> None:
    adreno_rev = up.git_rev(up.UP / "Adreno740")
    metal_rev = up.git_rev(up.UP / "AdrenoMetal")
    m2v_rev = up.git_rev(up.UP / "metal2vulkan")
    if adreno_rev != up.EXPECTED_ADRENO or metal_rev != up.EXPECTED_METAL or m2v_rev != up.EXPECTED_M2V:
        raise SystemExit(f"Unexpected upstream revs: {adreno_rev}, {metal_rev}, {m2v_rev}")
    env = tool_environment()
    ensure_stage_deps()
    metal_dst = prepare_frontend_with_ci_patch()
    auth_archive, auth_record = up.build_rust_bridge(env, metal_dst, metal_rev, m2v_rev)
    link_and_package(env, metal_dst, auth_archive, auth_record, adreno_rev, metal_rev, m2v_rev)


if __name__ == "__main__":
    main()
