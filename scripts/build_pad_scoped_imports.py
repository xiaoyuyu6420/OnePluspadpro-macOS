#!/usr/bin/env python3
"""Build the matched sheng submission ABI, Turnip backend and OPD2404 Metal frontend."""
import argparse
import io
import json
from pathlib import Path
import shutil
import subprocess
import tarfile

from build_pad_turnip_tiles import (BASE, BUNDLE, CORE, GUARDED, PATCH, PATCH_SHA, ROOT, WORK,
                                    build_turnip, package, sha, tool_environment)

STAGE = WORK / "sheng-encode-arguments"
OUT = GUARDED.with_name("linux-metal-sheng-encode-arguments")
ARGUMENT_STORAGE = ROOT / "patches/adreno-metal/encode-batch-argument-storage.patch"
UPSTREAM_PATCHES = ROOT / "patches/adreno-metal/upstream"
BFLOAT = UPSTREAM_PATCHES / "0065-lower-bfloat-to-bool-with-flush-to-zero.patch"
PRIMING = (UPSTREAM_PATCHES / "compute-primer-bindings.patch", UPSTREAM_PATCHES / "macos-vfx-priming.patch")
MAP_RECOVERY = ROOT / "patches/adreno740/upstream-recovery-map-accounting.patch"
UPSTREAM = ROOT / "sources/UniXNU"
ADRENO = "9381b34598c8176580a3c0d7bcb7ef606b38e1be"
METAL = "6245fea78b8a000aaf4ad1a0a0dbc1415bd4dba3"
METAL_BASE = "8c7f9502de593c04a1003690f4a9441fe88551e8"
SCOPED = "patches/mesa/turnip-darwin-scoped-host-imports.patch"
SCOPED_SHA = "cf834e27b24464b3fd574038332d2c3f2bc54b8c0cd94bc3d886169127e7d532"
RECORDED = "patches/mesa/turnip-darwin-recorded-imports.patch"
RECORDED_SHA = "06fdbe9f3bbf58810ddf491ab059fd29a5b4a756eef8c41769ca2a3540900898"
HOOKS = ("tu_darwin_disable_recorded_imports", "tu_darwin_set_recorded_imports", "tu_darwin_set_host_import_permissions")


def component(name, revision):
    path = f"drivers/{name}"
    pin = subprocess.check_output(["git", "-C", UPSTREAM, "rev-parse", f"{CORE}:{path}"], text=True).strip()
    if pin != revision:
        raise ValueError(f"Unexpected upstream revision for {name}")
    return UPSTREAM / path


def prepare_scoped_adreno(target):
    repo = component("Adreno740", ADRENO)
    if target.is_symlink() or target.resolve().is_relative_to(UPSTREAM):
        raise ValueError("The board driver view must be separate from the upstream checkout")
    target.mkdir(parents=True, exist_ok=True)
    archive = subprocess.check_output(["git", "-C", repo, "archive", ADRENO])
    with tarfile.open(fileobj=io.BytesIO(archive)) as source:
        for member in source:
            path = Path(member.name)
            if member.isfile() and len(path.parts) == 1 and path.suffix in (".h", ".c", ".inc", ".cpp"):
                (target / path).write_bytes(source.extractfile(member).read())
    for patch in ("scoped-legacy-submit.patch", "scoped-maintenance-observation.patch", MAP_RECOVERY.name):
        subprocess.run(["git", "apply", ROOT / "patches/adreno740" / patch], cwd=target, check=True)


def prepare_frontend(drivers):
    repo = component("AdrenoMetal", METAL)
    frontend = drivers / "AdrenoMetal"
    shutil.copytree(BASE / "drivers/AdrenoMetal", frontend, dirs_exist_ok=True,
                    ignore=shutil.ignore_patterns(".git", "build", "out"))
    # Use the same wire declarations as the panel backend included in the tablet kernel.
    gop = component("GopFramebuffer", "e71166662503d647bc14d596fcacb907fe93f61f")
    (drivers / "GopFramebuffer").mkdir(exist_ok=True)
    for header in ("NativeGOPWire.h", "NativeHalfCodes.h"):
        data = subprocess.check_output(["git", "-C", gop, "show", f"e711666:{header}"])
        if data != (gop / header).read_bytes():
            raise ValueError(f"Panel driver header mismatch for {header}")
        (drivers / "GopFramebuffer" / header).write_bytes(data)
    filename = "NativeBridgeMetalFrontend.mm"
    patch = subprocess.check_output(["git", "-C", repo, "diff", METAL_BASE, METAL, "--", filename])
    subprocess.run(["git", "apply", "-"], input=patch, cwd=frontend, check=True)
    subprocess.run(["git", "apply", ROOT / "patches/adreno-metal/bridge-recorded-imports.patch"], cwd=frontend, check=True)
    path = frontend / filename
    original = path.read_text()
    needle = "if(!pointer || self->unscopedHostAccess)return;"
    if original.count(needle) != 1:
        raise ValueError("Cannot identify the recorded host address handler")
    # All callers have already identified an external surface or a wrapped buffer.
    # An unavailable CPU address leaves its ownership unknown for this command buffer.
    path.write_text(original.replace(needle, "if(!pointer){self->unscopedHostAccess=true;return;}\n if(self->unscopedHostAccess)return;"))

    subprocess.run(["git", "apply", ROOT / "patches/adreno-metal/frontend-recorded-imports.patch"], cwd=frontend, check=True)
    subprocess.run(["git", "apply", ARGUMENT_STORAGE], cwd=frontend, check=True)


def link_frontend(env, archive, record, stage=STAGE, turnip_stage=STAGE):
    name = "adreno-metal-plugin-macos27-linux"
    previous = BASE / "build" / name
    build = stage / "build" / name
    (build / BUNDLE / "Contents/MacOS").mkdir(parents=True, exist_ok=True)
    for link, target in ((stage / "kits", BASE / "kits"),
                         (stage / "build/turnip-smoke", BASE / "build/turnip-smoke")):
        if not link.exists():
            link.symlink_to(target, target_is_directory=True)
        if link.resolve() != target.resolve():
            raise ValueError(f"Unexpected Metal build input at {link}")
    if record.get("arm64e_indirect_calls") != "authenticated" or sha(archive) != record["sha256"]:
        raise ValueError("Expected a native arm64e Rust archive with authenticated function pointers")
    shutil.copyfile(previous / "AdrenoPM4.o", build / "AdrenoPM4.o")
    driver = stage / "drivers/AdrenoMetal"
    code = build / BUNDLE / "Contents/MacOS"
    import hashlib
    digest = hashlib.sha256()
    for path in sorted(driver.rglob("*")):
        rel = path.relative_to(driver)
        if path.is_file() and ".git" not in rel.parts and rel.parts[0] != "tools" and path.suffix in {".h",".mm",".cpp",".rs",".patch"}:
            digest.update(str(rel).encode())
            digest.update(path.read_bytes())
    source_id = digest.hexdigest()
    sdk = Path(env["PAD_METAL_SDK"])
    llvm = Path(env["PAD_METAL_LLVM"])
    command = [Path(env["PAD_METAL_BIN"])/"clang++", "-target","arm64e-apple-macos27.0","-isysroot",sdk,
               "-O2","-g","-Wall","-Wextra","-Werror","-fstack-protector-strong",f'-DNATIVE_METAL_BUILD_ID="{source_id}"',
               "-std=c++17","-fobjc-arc","-Wno-deprecated-declarations","-Wno-error=unused-but-set-global","-bundle"]
    for include in (stage/"drivers/Adreno740",stage/"kits/AdrenoPM4",turnip_stage/".cache/mesa-work/include",stage/"build/turnip-smoke"):
        command += ["-I",include]
    command += [driver/"NativeAdrenoMetalPlugin.mm",driver/"NativeBridgeMetalFrontend.mm",build/"AdrenoPM4.o",archive,
                f"-Wl,-map,{build/'NativeAdrenoMetal.map'}","-Wl,-dead_strip","-lobjc","-framework","Foundation","-framework","Metal",
                "-framework","IOSurface","-F",sdk/"System/Library/PrivateFrameworks","-framework","IOGPU","-framework","IOKit",
                "-o",code/"NativeAdrenoMetal"]
    subprocess.run(command, env=env, check=True)
    linkmap = (build/"NativeAdrenoMetal.map").read_text()
    if any(name in linkmap for name in ("RustPacBoundary.o", "_nmb_pac_call_x", "_nmb_pac_dlsym")) or archive.name not in linkmap:
        raise ValueError("The linked plugin did not select the authenticated compiler output exclusively")
    subprocess.run([llvm/"llvm-strip","-x",code/"NativeAdrenoMetal"],env=env,check=True)
    shutil.copyfile(turnip_stage/"build/mesa-tu-macos27/src/freedreno/vulkan/libvulkan_freedreno.dylib", code/"libvulkan_freedreno.dylib")
    (build/"metal-build-id.txt").write_text(source_id+"\n")
    return build


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    variants = parser.add_mutually_exclusive_group()
    variants.add_argument("--upstream-shaders", action="store_true", help="Build the macOS shader fixes from AdrenoMetal PRs 68–70 in a separate directory")
    variants.add_argument("--upstream-runtime", type=Path, metavar="CHECKOUT",
                          help="Build the verified pre-removal metal2vulkan revision with the recorded-import Metal driver")
    variants.add_argument("--turnip-queue-finish", action="store_true",
                          help="Build the recorded-import Turnip backend with the macOS queue teardown fix")
    options = parser.parse_args()
    if options.turnip_queue_finish:
        stage = WORK / "caihong-turnip-queue-finish"
        drivers = stage / "drivers"
        prepare_scoped_adreno(drivers / "Adreno740")
        path = "patches/mesa/opd2404-queue-finish-barrier.patch"
        build_turnip(tool_environment(), stage, (
            (PATCH, PATCH_SHA), (SCOPED, SCOPED_SHA),
            (RECORDED, RECORDED_SHA, ROOT / RECORDED), (path, sha(ROOT / path), ROOT / path),
        ), drivers)
        return
    shaders = options.upstream_shaders or options.upstream_runtime is not None
    stage, out = STAGE, OUT
    if options.upstream_runtime:
        stage, out = WORK / "sheng-runtime-779eb522", GUARDED.with_name("linux-metal-sheng-runtime-779eb522")
    elif shaders:
        stage, out = WORK / "sheng-upstream-shaders", GUARDED.with_name("linux-metal-sheng-upstream-shaders")
    env = tool_environment()
    (stage / "build").mkdir(parents=True, exist_ok=True)
    drivers = stage / "drivers"
    prepare_scoped_adreno(drivers / "Adreno740")
    prepare_frontend(drivers)
    if shaders:
        for patch in PRIMING:
            subprocess.run(["git", "apply", "--exclude=README.md", patch], cwd=drivers / "AdrenoMetal", check=True)
    else:
        build_turnip(env, stage, ((PATCH, PATCH_SHA), (SCOPED, SCOPED_SHA), (RECORDED, RECORDED_SHA, ROOT / RECORDED)), drivers)
    from pad_recorded_bridge import prepare_runtime, build_authenticated_archive
    raw, record = prepare_runtime(stage, METAL, env, translator_patches=(BFLOAT,) if shaders else (),
                                  translator_checkout=options.upstream_runtime)
    archive, record = build_authenticated_archive(stage, env, raw, record)
    applied = {p.name: sha(p) for p in (BFLOAT, *PRIMING)} if shaders else {}
    finish(env, archive, record, applied, stage, out)


def finish(env, archive, record, upstream_shader_patches=None, stage=STAGE, out=OUT):
    drivers = stage / "drivers"
    turnip_stage = STAGE if upstream_shader_patches else stage
    build = link_frontend(env, archive, record, stage, turnip_stage)
    code = build / BUNDLE / "Contents/MacOS"
    exports = subprocess.check_output([Path(env["PAD_METAL_LLVM"]) / "llvm-objdump", "--macho", "--exports-trie",
                                       code / "libvulkan_freedreno.dylib"], env=env, text=True)
    symbols = {line.split()[-1] for line in exports.splitlines() if line.startswith("0x")}
    binary = (code / "NativeAdrenoMetal").read_bytes()
    for hook in HOOKS:
        if "_" + hook not in symbols or hook.encode() + b"\0" not in binary:
            raise ValueError(f"Missing paired host import hook {hook}")
    package(env, turnip_stage, out, build, dict(driver_revision=ADRENO, metal_revision=METAL,
            upstream_shader_patches=upstream_shader_patches or {},
            kernel_abi="scoped 160-entry submit, with 128-entry unscoped compatibility",
            scoped_patch=SCOPED, scoped_patch_sha256=SCOPED_SHA, recorded_patch_sha256=RECORDED_SHA,
            scope_owner="recorded Vulkan command buffers", bridge=record, arm64e_indirect_calls=record["arm64e_indirect_calls"],
            frontend_patch_sha256=sha(ROOT/"patches/adreno-metal/frontend-recorded-imports.patch"),
            argument_storage_patch_sha256=sha(ARGUMENT_STORAGE), exported_host_import_hooks=list(HOOKS),
            abi_header_sha256=sha(drivers / "Adreno740/NativeAdrenoABI.h"),
            frontend_sha256=sha(drivers / "AdrenoMetal/NativeBridgeMetalFrontend.mm"),
            compatibility_patch_sha256=sha(ROOT / "patches/adreno740/scoped-legacy-submit.patch")))
    if upstream_shader_patches:
        baseline = json.loads((OUT / "plugin-build.json").read_bytes())
        candidate = json.loads((out / "plugin-build.json").read_bytes())
        for field in ("turnip", "turnip_source_id", "turnip_uuid", "abi_header_sha256"):
            if candidate[field] != baseline[field]:
                raise ValueError(f"The shader update changed {field}")


if __name__ == "__main__":
    main()
