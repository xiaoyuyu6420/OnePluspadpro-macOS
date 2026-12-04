#!/usr/bin/env python3
"""Build NativeAdrenoMetal with CoreImage IOSurface alignment and RenderBox caller-cache fixes.

Starts from the verified caihong-perf-metal frontend tree and authenticated arm64e bridge,
applies two board-specific Metal frontend fixes:
  1. Report 16 for iosurfaceTextureAlignmentBytes / iosurfaceReadOnlyTextureAlignmentBytes
     (matching Apple Silicon and metal2vulkan's Buffer::new_texture_with_iosurface_plane),
     fixing CoreImage's nil metalTexture return on 16-byte-aligned RGBAh intermediates that
     caused MPSImageGaussianBlur SIGABRT in iconservicesagent.
  2. Cache dladdr() caller checks in familyForCaller() using a lock-free arm64e PC table,
     eliminating the #1 WindowServer userspace CPU hotspot (NListSymbolTable linear scans).
"""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / ".cache/pad-metal-linux"
BASE_SRC = WORK / "caihong-perf-metal-nopr"
SRC = WORK / "caihong-scoped-turnip-ci"
BRIDGE_AUTH = WORK / "sheng-upstream-shaders/build/arm64e-ir/libadreno_metal_authenticated.a"
BASE_OUT = ROOT / "out/gpu-a750-inputs/linux-metal-caihong-scoped-turnip"
OUT = ROOT / "out/gpu-a750-inputs/linux-metal-caihong-scoped-turnip-ci"
PATCH_PATH = ROOT / "patches/adreno-metal/caihong-iosurface-align-and-family-cache.patch"

EXPECTED_BASE_FRONTEND_SHA = "d5b46014c926f6179bdf0ec679fb20af6b6a8ad4061648865fb93f4fd1dbd2c4"
EXPECTED_BRIDGE_SHA = "89471a6bfc0b6112764528b0a3d018b2dad7f6739e9fabe0a839a6e55179be2e"


def sha(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def write_json(path: Path, value) -> None:
    path.write_text(json.dumps(value, indent=2) + "\n")


def patch_frontend(text: str) -> str:
    # 1. Include <ptrauth.h> right after <dlfcn.h>
    old_inc = "#include <dlfcn.h>\n"
    new_inc = "#include <dlfcn.h>\n#include <ptrauth.h>\n"
    if text.count(old_inc) != 1:
        raise SystemExit("Expected exactly one #include <dlfcn.h>")
    text = text.replace(old_inc, new_inc, 1)

    # 2. Report 16 for iosurfaceReadOnlyTextureAlignmentBytes (matches Apple Silicon & metal2vulkan)
    old_ro = (
        "- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes {\n"
        " return ((NSUInteger (*)(id,SEL,NSUInteger))objc_msgSend)(self,sel_registerName(\"minimumLinearTextureAlignmentForPixelFormat:\"),MTLPixelFormatRGBA16Float);\n"
        "}\n"
    )
    new_ro = (
        "- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes {\n"
        " return 16;\n"
        "}\n"
    )
    if text.count(old_ro) != 1:
        raise SystemExit("Expected exact iosurfaceReadOnlyTextureAlignmentBytes method")
    text = text.replace(old_ro, new_ro, 1)

    # 3. Clamp iosurfaceTextureAlignmentBytes & iosurfaceReadOnlyTextureAlignmentBytes in installAnswers
    old_ans = (
        "   if(!strcmp(name,\"supportsExtendedXR10Formats\") && (!strstr(getprogname(),\"Poster\") || !strcmp(getprogname(),\"PosterBoard\")))value=0;\n"
        "   gAnswers[sel]=value;\n"
    )
    new_ans = (
        "   if(!strcmp(name,\"supportsExtendedXR10Formats\") && (!strstr(getprogname(),\"Poster\") || !strcmp(getprogname(),\"PosterBoard\")))value=0;\n"
        "   if((!strcmp(name,\"iosurfaceTextureAlignmentBytes\") || !strcmp(name,\"iosurfaceReadOnlyTextureAlignmentBytes\")) && value>16)value=16;\n"
        "   gAnswers[sel]=value;\n"
    )
    if text.count(old_ans) != 1:
        raise SystemExit("Expected exact installAnswers supportsExtendedXR10Formats line")
    text = text.replace(old_ans, new_ans, 1)

    # 4. Cache dladdr() caller checks in familyForCaller()
    old_fam = (
        "static BOOL (*gFamilyAnswer)(id,SEL,NSInteger);\n"
        "static BOOL familyForCaller(id self,SEL _cmd,NSInteger family) {\n"
        " if(family>=1003 && family<2000) {   // MTLGPUFamilyApple3 and up\n"
        "  Dl_info caller;\n"
        "  if(dladdr(__builtin_return_address(0),&caller) && caller.dli_fname && strstr(caller.dli_fname,\"/RenderBox.framework/\"))return NO;\n"
        " }\n"
        " return gFamilyAnswer(self,_cmd,family);\n"
        "}\n"
    )
    new_fam = (
        "static BOOL (*gFamilyAnswer)(id,SEL,NSInteger);\n"
        "static bool isRenderBoxCaller(void *rawReturnAddress) {\n"
        " const uintptr_t pc=(uintptr_t)ptrauth_strip(rawReturnAddress,ptrauth_key_return_address)&~(uintptr_t)3u;\n"
        " if(!pc)return false;\n"
        " static constexpr size_t kSlots=256;\n"
        " static std::atomic<uintptr_t> cache[kSlots];\n"
        " const size_t start=(size_t)(((pc>>2)*2654435761ull)&(kSlots-1));\n"
        " for(size_t probe=0;probe<8;probe++) {\n"
        "  const uintptr_t entry=cache[(start+probe)&(kSlots-1)].load(std::memory_order_relaxed);\n"
        "  if((entry&~(uintptr_t)3u)==pc)return (entry&3u)==2u;\n"
        "  if(entry==0)break;\n"
        " }\n"
        " Dl_info caller;\n"
        " const bool renderBox=dladdr((const void *)pc,&caller) && caller.dli_fname && strstr(caller.dli_fname,\"/RenderBox.framework/\")!=nullptr;\n"
        " const uintptr_t packed=pc|(renderBox?2u:1u);\n"
        " for(size_t probe=0;probe<8;probe++) {\n"
        "  auto &slot=cache[(start+probe)&(kSlots-1)];\n"
        "  uintptr_t expected=0;\n"
        "  if(slot.compare_exchange_strong(expected,packed,std::memory_order_relaxed,std::memory_order_relaxed) || (expected&~(uintptr_t)3u)==pc)return renderBox;\n"
        " }\n"
        " cache[start].store(packed,std::memory_order_relaxed);\n"
        " return renderBox;\n"
        "}\n"
        "static BOOL familyForCaller(id self,SEL _cmd,NSInteger family) {\n"
        " if(family>=1003 && family<2000 && isRenderBoxCaller(__builtin_return_address(0)))return NO;\n"
        " return gFamilyAnswer(self,_cmd,family);\n"
        "}\n"
    )
    if text.count(old_fam) != 1:
        raise SystemExit("Expected exact familyForCaller function")
    text = text.replace(old_fam, new_fam, 1)
    return text


def compute_metal_build_id(plugin_source: Path) -> str:
    digest = hashlib.sha256()
    for path in sorted(plugin_source.rglob("*")):
        relative = path.relative_to(plugin_source)
        if path.is_file() and ".git" not in relative.parts and relative.parts[0] != "tools" and path.suffix in (
            ".h", ".mm", ".cpp", ".rs", ".patch"
        ):
            digest.update(str(relative).encode())
            digest.update(path.read_bytes())
    return digest.hexdigest()


def main() -> None:
    base_mm = BASE_SRC / "drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm"
    if sha(base_mm) != EXPECTED_BASE_FRONTEND_SHA:
        raise SystemExit(f"Unexpected base frontend sha256: {sha(base_mm)}")
    if sha(BRIDGE_AUTH) != EXPECTED_BRIDGE_SHA:
        raise SystemExit(f"Unexpected authenticated bridge sha256: {sha(BRIDGE_AUTH)}")

    if SRC.exists():
        shutil.rmtree(SRC)
    shutil.copytree(BASE_SRC, SRC, symlinks=True)

    target_mm = SRC / "drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm"
    patched = patch_frontend(base_mm.read_text())
    target_mm.write_text(patched)

    PATCH_PATH.parent.mkdir(parents=True, exist_ok=True)
    diff = subprocess.run(
        ["diff", "-u", str(base_mm), str(target_mm)],
        capture_output=True, text=True, check=False,
    )
    if diff.returncode != 1:
        raise SystemExit(f"Unexpected diff exit code {diff.returncode}")
    PATCH_PATH.write_text(diff.stdout)
    patch_sha = sha(PATCH_PATH)

    plugin_source = SRC / "drivers/AdrenoMetal"
    plugin_build = SRC / "build/adreno-metal-plugin-macos27-linux"
    code_dir = plugin_build / "NativeAdrenoMetal.bundle/Contents/MacOS"
    code_dir.mkdir(parents=True, exist_ok=True)

    metal_build_id = compute_metal_build_id(plugin_source)
    (plugin_build / "metal-build-id.txt").write_text(metal_build_id + "\n")

    llvm = WORK / "llvm-apt/sysroot/usr"
    sdk = WORK / "sdk-extract/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk"
    bindir = WORK / "bin"
    mesa_include = WORK / "tree/.cache/mesa-work/include"
    env = dict(
        os.environ,
        PATH=f"{bindir}:{os.environ['PATH']}",
        PAD_METAL_SDK=str(sdk),
        PAD_METAL_BIN=str(bindir),
        PAD_METAL_LLVM=str(llvm / "lib/llvm-24/bin"),
        LD_LIBRARY_PATH=f"{llvm}/lib/x86_64-linux-gnu:{llvm}/lib/llvm-24/lib",
    )

    out_bin = code_dir / "NativeAdrenoMetal"
    compile_cmd = [
        str(bindir / "clang++"),
        "-target", "arm64e-apple-macos27.0",
        "-isysroot", str(sdk),
        "-O2", "-g", "-Wall", "-Wextra", "-Werror",
        "-fstack-protector-strong",
        f'-DNATIVE_METAL_BUILD_ID="{metal_build_id}"',
        "-std=c++17", "-fobjc-arc",
        "-Wno-deprecated-declarations",
        "-Wno-error=unused-but-set-global",
        "-bundle",
        "-I", str(SRC / "drivers/Adreno740"),
        "-I", str(SRC / "kits/AdrenoPM4"),
        "-I", str(mesa_include),
        "-I", str(SRC / "build/turnip-smoke"),
        "-x", "objective-c++",
        str(plugin_source / "NativeAdrenoMetalPlugin.mm"),
        str(target_mm),
        "-x", "none",
        str(plugin_build / "AdrenoPM4.o"),
        str(BRIDGE_AUTH),
        f"-Wl,-map,{plugin_build / 'NativeAdrenoMetal.map'}",
        "-Wl,-dead_strip",
        "-lobjc",
        "-framework", "Foundation",
        "-framework", "Metal",
        "-framework", "IOSurface",
        "-F", f"{sdk}/System/Library/PrivateFrameworks",
        "-framework", "IOGPU",
        "-framework", "IOKit",
        "-o", str(out_bin),
    ]
    print("Compiling NativeAdrenoMetal (arm64e)...")
    subprocess.run(compile_cmd, env=env, check=True)
    subprocess.run([str(llvm / "lib/llvm-24/bin/llvm-strip"), "-x", str(out_bin)], env=env, check=True)

    # Package into OUT mirroring BASE_OUT
    sys.path.insert(0, str(ROOT / "scripts"))
    from build_pad_guarded_metal import seal_resources, signed_plugin

    if OUT.exists():
        shutil.rmtree(OUT)
    OUT.mkdir(parents=True)
    bundle = Path("NativeAdrenoMetal.bundle")
    staged = OUT / "staging" / bundle
    shutil.copytree(BASE_OUT / "staging" / bundle, staged)
    contents = staged / "Contents"
    binary = contents / "MacOS/NativeAdrenoMetal"
    shutil.copy2(out_bin, binary)

    metadata = contents / "Resources/gpu-build.json"
    manifest = json.loads(metadata.read_text())
    manifest["metal_source_sha256"] = metal_build_id
    write_json(metadata, manifest)

    seal = seal_resources(contents)
    subprocess.run(
        [
            str(bindir / "ldid-metal"),
            "-S", "-Hsha256",
            "-Iorg.blu-sharky.NativeAdrenoMetal",
            f"-E1:{contents / 'Info.plist'}",
            f"-E3:{seal}",
            str(binary),
        ],
        env=env,
        check=True,
    )
    plugin = signed_plugin(binary, contents)

    core = ROOT / "sources/UniXNU/scripts"
    addon = OUT / "gpu-addon.bin"
    prefix = "GPUBundles/" + bundle.name
    subprocess.run(
        [sys.executable, str(core / "addon-add-dir.py"), str(BASE_OUT / "gpu-addon.bin"), str(addon), prefix, str(staged)],
        check=True,
    )

    read_addon = runpy.run_path(str(core / "addon-add-dir.py"))["read"]
    actual = {n: (m, b) for n, m, b in read_addon(addon)}
    previous = {n: (m, b) for n, m, b in read_addon(BASE_OUT / "gpu-addon.bin")}
    if actual.keys() != previous.keys():
        raise ValueError("GPU addon paths changed")
    changed = {n for n in actual if actual[n] != previous[n]}
    expected_changed = {
        prefix + "/Contents/MacOS/NativeAdrenoMetal",
        prefix + "/Contents/Resources/gpu-build.json",
        prefix + "/Contents/_CodeSignature/CodeResources",
    }
    if changed != expected_changed:
        raise ValueError(f"Unexpected changed entries in gpu-addon.bin: {changed}")

    trust = OUT / "owner-trust.bundle"
    subprocess.run(
        [sys.executable, str(core / "trust-append-module.py"), str(BASE_OUT / "owner-trust.bundle"), str(trust), plugin["cdhash"]],
        check=True,
    )

    base_meta = json.loads((BASE_OUT / "plugin-build.json").read_text())
    base_meta.update(
        plugin=plugin,
        resource_seal_sha256=sha(seal),
        frontend_sha256=sha(target_mm),
        ci_align_and_family_cache_patch=str(PATCH_PATH.relative_to(ROOT)),
        ci_align_and_family_cache_patch_sha256=patch_sha,
    )
    write_json(OUT / "plugin-build.json", base_meta)
    write_json(
        OUT / "build.json",
        dict(
            plugin_metadata=str((OUT / "plugin-build.json").relative_to(ROOT)),
            addon=dict(path=str(addon.relative_to(ROOT)), sha256=sha(addon)),
            owner_trust=dict(path=str(trust.relative_to(ROOT)), sha256=sha(trust)),
        ),
    )
    print(f"SUCCESS: NativeAdrenoMetal cdhash={plugin['cdhash']} sha256={plugin['sha256'][:16]}...")
    print(f"Patch saved to {PATCH_PATH} (sha256={patch_sha[:16]}...)")


if __name__ == "__main__":
    main()
