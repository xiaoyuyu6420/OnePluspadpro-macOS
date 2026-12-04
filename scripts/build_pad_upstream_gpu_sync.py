#!/usr/bin/env python3
"""Build synced upstream GPU + metal2vulkan stack for OPD2404 macOS 27.3 (arm64e):
  - UniXNU/Adreno740     2962e289c9 (PR #30 diagnostics + null-VM map panic fix)
  - UniXNU/AdrenoMetal   0b7094bfdd (PR #72 zero-copy host-import textures, feedback loop,
                                     sub-page host buffers, atomic globalTraceObjectID, eager pipelines)
  - UniXNU/metal2vulkan  87a869f7fc (development fork: 0c9db49 + UniXNU runtime commits)
  - Mesa Turnip          85fda3b364 + all 26 upstream UniXNU patches (incl. runtime-capabilities
                                     and timeline-wait-many) + OPD2404 tile-scissor & queue-finish fixes
  - OPD2404 frontend     16-byte IOSurface alignment (CoreImage) + lock-free familyForCaller PC cache
  - PAC authentication   toolchain/pad_rust_arm64e.cpp (blraaz/retab, zero blr/xpaci)
"""
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_pad_guarded_metal import seal_resources, sha, signed_gpu_binary, signed_plugin, write_json
from build_pad_turnip_tiles import BASE, BUNDLE, CORE, GUARDED, PATCH, PATCH_SHA, ROOT, WORK, tool_environment
from build_pad_perf_metal_ci_fix import patch_frontend
from pad_recorded_bridge import build_authenticated_archive

UP = WORK / "upstream-20261126"
STAGE = WORK / "upstream-20261126-stage"
OUT = ROOT / "out/gpu-a750-inputs/linux-metal-upstream-20261126"

EXPECTED_ADRENO = "2962e289c9690aeb668072c170679e6fb28bf8de"
EXPECTED_METAL = "0b7094bfdd221c210fb68b8927c3625d610df671"
EXPECTED_M2V = "87a869f7fc4b73265d4812c40d8cccb6a83c7b17"


def git_rev(repo: Path) -> str:
    return subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()


def prepare_turnip(env: dict) -> Path:
    adreno_dst = STAGE / "drivers/Adreno740"
    if adreno_dst.exists():
        shutil.rmtree(adreno_dst)
    adreno_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(UP / "Adreno740", adreno_dst, ignore=shutil.ignore_patterns(".git", "build", "out", "tests"))

    cache = STAGE / ".cache"
    cache.mkdir(parents=True, exist_ok=True)
    for name in ("scripts", "patches"):
        shutil.copytree(BASE / name, STAGE / name, dirs_exist_ok=True, symlinks=True)
    for link, target in ((cache / "mesa-venv", BASE / ".cache/mesa-venv"),
                         (STAGE / "kits", BASE / "kits"),
                         (STAGE / "build/turnip-smoke", BASE / "build/turnip-smoke")):
        link.parent.mkdir(parents=True, exist_ok=True)
        if not link.exists():
            link.symlink_to(target, target_is_directory=True)

    mesa = cache / "mesa-work"
    if not mesa.exists():
        subprocess.run(["cp", "--reflink=auto", "-a", BASE / ".cache/mesa-work", mesa], check=True)

    inputs = STAGE / "scripts/data/adreno-compiler-inputs.json"
    pins = json.loads(inputs.read_text())
    base_count = len(pins["patches"])

    extra_patches = [
        ("patches/mesa/turnip-darwin-runtime-capabilities.patch", UP / "patches/mesa/turnip-darwin-runtime-capabilities.patch"),
        ("patches/mesa/turnip-darwin-timeline-wait-many.patch", UP / "patches/mesa/turnip-darwin-timeline-wait-many.patch"),
        (PATCH, None),
        ("patches/mesa/opd2404-queue-finish-barrier.patch", ROOT / "patches/mesa/opd2404-queue-finish-barrier.patch"),
        ("patches/mesa/opd2404-ro-host-import.patch", ROOT / "patches/mesa/opd2404-ro-host-import.patch"),
    ]
    for rel, local in extra_patches:
        data = local.read_bytes() if local else subprocess.check_output(
            ["git", "-C", str(ROOT / "sources/UniXNU"), "show", f"{CORE}:{rel}"]
        )
        if local is None and hashlib.sha256(data).hexdigest() != PATCH_SHA:
            raise ValueError(f"Unexpected upstream patch digest for {rel}")
        dst = STAGE / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        if rel not in pins["patches"]:
            pins["patches"].append(rel)

    verify = runpy.run_path(str(STAGE / "scripts/mesa_patch_identity.py"))["validate_recorded_patches"]
    applied_new = False
    for count in range(len(pins["patches"]), base_count - 1, -1):
        try:
            verify(STAGE, mesa, dict(pins, patches=pins["patches"][:count]))
        except (SystemExit, subprocess.CalledProcessError):
            if count == base_count:
                raise
        else:
            for rel in pins["patches"][count:]:
                print(f"Applying Mesa patch: {rel}", flush=True)
                subprocess.run(["git", "apply", str(STAGE / rel)], cwd=mesa, check=True)
                applied_new = True
            break
    write_json(inputs, pins)
    turnip_out = STAGE / "build/mesa-tu-macos27"
    if applied_new or not ((turnip_out / "src/freedreno/vulkan/libvulkan_freedreno.dylib").exists()
                           and (turnip_out / "builtin-build-profile.json").exists()):
        subprocess.run([sys.executable, str(STAGE / "scripts/build-turnip-darwin.py"), "--target", "macos27"],
                       check=True, env=env)
    return turnip_out


def patch_ycbcr_and_ro_imports(text: str) -> str:
    # 1. Resolve Turnip's tu_darwin_set_host_import_permissions hook (mirrors caihong-perf-metal-nopr)
    old_loader = "static std::string gLoaderPath;   // the Turnip library the runtime loaded (its own handle is local to it)\n"
    new_loader = old_loader + (
        "static void (*resolveHostImportPermissions())(uint32_t) {\n"
        " static std::mutex lock;\n"
        " static void (*cached)(uint32_t);\n"
        " static std::atomic<bool> resolved{false};\n"
        " if(resolved.load(std::memory_order_acquire))return cached;\n"
        " std::lock_guard<std::mutex> guard(lock);\n"
        " if(resolved.load(std::memory_order_relaxed))return cached;\n"
        " if(gLoaderPath.empty())return nullptr;\n"
        " void *library=dlopen(gLoaderPath.c_str(),RTLD_NOW|RTLD_NOLOAD);\n"
        " if(!library)return nullptr;\n"
        " cached=(void (*)(uint32_t))dlsym(library,\"tu_darwin_set_host_import_permissions\");\n"
        " resolved.store(true,std::memory_order_release);\n"
        " return cached;\n"
        "}\n"
    )
    if text.count(old_loader) != 1:
        raise SystemExit("Expected exact gLoaderPath line")
    text = text.replace(old_loader, new_loader, 1)

    # 2. Track importPermissions on NBBuffer
    old_buf_prop = "@property(nonatomic) IOSurfaceRef importedSurface;\n@end\n"
    new_buf_prop = "@property(nonatomic) IOSurfaceRef importedSurface;\n@property(nonatomic) uint32_t importPermissions;\n@end\n"
    if text.count(old_buf_prop) != 1:
        raise SystemExit("Expected exact NBBuffer importedSurface property")
    text = text.replace(old_buf_prop, new_buf_prop, 1)

    # 3. Allow read-only IO-coherent IOSurface imports in WindowServer with automatic RO->RW upgrade
    old_sb = (
        "static NBBuffer *surfaceBuffer(IOSurfaceRef surface,void *base,size_t bytes) {\n"
        " struct Key {uint64_t identity,address,bytes;};\n"
        " const Key value={IOSurfaceGetID(surface),(uintptr_t)base,bytes};\n"
        " NSValue *key=value.identity?[NSValue valueWithBytes:&value objCType:@encode(Key)]:nil;\n"
        " watchImportPressure();\n"
        " std::vector<NBBuffer *> gone;   // declared before the lock: released after it\n"
        " std::lock_guard<std::mutex> lock(gSurfaceImportLock);\n"
        " if(!gSurfaceImports)gSurfaceImports=[NSMapTable strongToWeakObjectsMapTable];\n"
        " NBBuffer *buffer=key?[gSurfaceImports objectForKey:key]:nil;\n"
        " if(buffer){if(key)holdImport(value.identity,value.address,value.bytes,buffer,gone);return buffer;}\n"
        " // The surface keeps its CPU mapping (the imported pages) until the import is freed.\n"
        " NmbBuffer *handle=nmb_buffer_new_no_copy_releasing(gDevice,base,bytes,MTLResourceStorageModeShared,releaseSurface,(void *)CFRetain(surface));\n"
        " if(!handle){CFRelease(surface);NBLOG(@\"native-metal: surface import refused: %@\",lastError());return nil;}\n"
        " gSurfaceImportsMade++;buffer=[NBBuffer new];buffer.handle=handle;buffer.options=MTLResourceStorageModeShared;buffer.importedSurface=surface;\n"
    )
    new_sb = (
        "static bool rwImportsForced() {\n"
        " static const bool forced=[]{const char *v=getenv(\"NATIVE_METAL_RW_IMPORTS\");return v && !strcmp(v,\"1\");}();\n"
        " return forced;\n"
        "}\n"
        "static NBBuffer *surfaceBuffer(IOSurfaceRef surface,void *base,size_t bytes,bool writable) {\n"
        " struct Key {uint64_t identity,address,bytes;};\n"
        " const Key value={IOSurfaceGetID(surface),(uintptr_t)base,bytes};\n"
        " NSValue *key=value.identity?[NSValue valueWithBytes:&value objCType:@encode(Key)]:nil;\n"
        " watchImportPressure();\n"
        " std::vector<NBBuffer *> gone;   // declared before the lock: released after it\n"
        " std::unique_lock<std::mutex> lock(gSurfaceImportLock);\n"
        " if(!gSurfaceImports)gSurfaceImports=[NSMapTable strongToWeakObjectsMapTable];\n"
        " retry:\n"
        " NBBuffer *buffer=key?[gSurfaceImports objectForKey:key]:nil;\n"
        " if(buffer) {\n"
        "  if(!writable || buffer.importPermissions==3u) {\n"
        "   if(key)holdImport(value.identity,value.address,value.bytes,buffer,gone);\n"
        "   return buffer;\n"
        "  }\n"
        "  if(key) {\n"
        "   [gSurfaceImports removeObjectForKey:key];\n"
        "   const auto tupleKey=std::make_tuple(value.identity,value.address,value.bytes);\n"
        "   auto it=gHeldImports.find(tupleKey);\n"
        "   if(it!=gHeldImports.end()){gone.push_back(it->second.buffer);gHeldImports.erase(it);}\n"
        "  }\n"
        "  gone.push_back(buffer);\n"
        "  buffer=nil;\n"
        "  lock.unlock();\n"
        "  gone.clear();\n"
        "  lock.lock();\n"
        "  goto retry;\n"
        " }\n"
        " // The surface keeps its CPU mapping (the imported pages) until the import is freed.\n"
        " void (*setPerms)(uint32_t)=resolveHostImportPermissions();\n"
        " const bool useReadOnly=!writable && setPerms!=nullptr;\n"
        " if(useReadOnly)setPerms(1u);\n"
        " NmbBuffer *handle=nmb_buffer_new_no_copy_releasing(gDevice,base,bytes,MTLResourceStorageModeShared,releaseSurface,(void *)CFRetain(surface));\n"
        " if(useReadOnly)setPerms(3u);\n"
        " if(!handle){CFRelease(surface);NBLOG(@\"native-metal: surface import refused: %@\",lastError());return nil;}\n"
        " gSurfaceImportsMade++;buffer=[NBBuffer new];buffer.handle=handle;buffer.options=MTLResourceStorageModeShared;\n"
        " buffer.importedSurface=surface;buffer.importPermissions=useReadOnly?1u:3u;\n"
    )
    if text.count(old_sb) != 1:
        raise SystemExit("Expected exact surfaceBuffer implementation")
    text = text.replace(old_sb, new_sb, 1)

    old_call = " NBBuffer *buffer=surfaceBuffer(surface,base,bytes);if(!buffer){refuseSurface(4,surface,d,plane,start-(uintptr_t)base,row);return nil;}\n"
    new_call = (
        " const bool writable=rwImportsForced() || d.usage!=MTLTextureUsageShaderRead;\n"
        " NBBuffer *buffer=surfaceBuffer(surface,base,bytes,writable);if(!buffer){refuseSurface(4,surface,d,plane,start-(uintptr_t)base,row);return nil;}\n"
    )
    if text.count(old_call) != 1:
        raise SystemExit("Expected exact surfaceBuffer call site")
    text = text.replace(old_call, new_call, 1)

    # 4. Disable IOSurfaceGetSeed shortcut for YCbCr conversion: Iris33/VtHost writes decoded frames
    # directly into the recycled IOSurface mapping without bumping IOSurfaceGetSeed, so seed-based
    # skipping displayed stale frames during aerial wallpaper video playback.
    old_seed = "  seedContext ? surfaceSeed : nullptr, seedContext);\n"
    new_seed = "  ((void)surfaceSeed, (void)seedContext, (NmbSurfaceSeedFn)nullptr), nullptr);\n"
    if text.count(old_seed) != 1:
        raise SystemExit("Expected exact surfaceSeed argument in textureOnSurface")
    text = text.replace(old_seed, new_seed, 1)
    return text


def prepare_frontend() -> Path:
    metal_dst = STAGE / "drivers/AdrenoMetal"
    if metal_dst.exists():
        shutil.rmtree(metal_dst)
    shutil.copytree(UP / "AdrenoMetal", metal_dst, ignore=shutil.ignore_patterns(".git", "build", "out"))

    gop_dst = STAGE / "drivers/GopFramebuffer"
    gop_dst.mkdir(parents=True, exist_ok=True)
    for header in ("NativeGOPWire.h", "NativeHalfCodes.h"):
        shutil.copyfile(ROOT / "sources/UniXNU/drivers/GopFramebuffer" / header, gop_dst / header)

    for patch_rel in (
        "patches/adreno-metal/opd2404-video-surface-lifetime.patch",
        "patches/adreno-metal/opd2404-command-buffer-wait.patch",
    ):
        subprocess.run(["git", "apply", str(ROOT / patch_rel)], cwd=metal_dst, check=True)

    mm = metal_dst / "NativeBridgeMetalFrontend.mm"
    mm.write_text(patch_ycbcr_and_ro_imports(patch_frontend(mm.read_text())))
    return metal_dst


def build_rust_bridge(env: dict, metal_dst: Path, metal_rev: str, m2v_rev: str):
    m2v_src = UP / "metal2vulkan"
    m2v = STAGE / "metal2vulkan"
    if m2v.exists():
        shutil.rmtree(m2v)
    shutil.copytree(m2v_src, m2v, ignore=shutil.ignore_patterns(".git", "target"))
    m2v_patches = [
        "patches/metal2vulkan/opd2404-private-texture-readback.patch",
    ]
    for patch_rel in m2v_patches:
        subprocess.run(["git", "apply", str(ROOT / patch_rel)], cwd=m2v, check=True)
    out = STAGE / "build/adreno-metal-bridge"
    out.mkdir(parents=True, exist_ok=True)
    llvm_as = Path(env["PAD_METAL_LLVM"]) / "llvm-as"

    fixtures = {
        "runtime_examples": (m2v / "crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll", out / "runtime_examples.air"),
        "function_constant": (m2v / "crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll", out / "function_constant.air"),
        "scanout": (metal_dst / "shaders/scanout_convert.ll", out / "scanout_convert.air"),
        "ycbcr": (metal_dst / "shaders/ycbcr_convert.ll", out / "ycbcr_convert.air"),
    }
    for src, dst in fixtures.values():
        subprocess.run([str(llvm_as), "-o", str(dst), str(src)], check=True, env=env)

    manifest = out / "Cargo.toml"
    manifest.write_text("\n".join([
        "[package]", 'name = "adreno-metal-bridge"', 'version = "0.1.0"', 'edition = "2024"', 'rust-version = "1.98"', "[workspace]",
        "[lib]", 'crate-type = ["staticlib"]', "path = " + json.dumps(str(metal_dst / "bridge/NativeMetalBridge.rs")),
        "[dependencies]",
        'metal2vulkan = { path = ' + json.dumps(str(m2v / "crates/metal2vulkan")) + ', features = ["ash"] }',
        'metal2vulkan-runtime = { path = ' + json.dumps(str(m2v / "crates/metal2vulkan-runtime")) + ' }',
        'libc = "0.2"',
        'sha2 = { version = "0.10", features = ["asm"] }',
        "[profile.release]", 'panic = "unwind"', "debug = 1", 'lto = "fat"', "codegen-units = 1", "",
    ]))

    m2v_tree = subprocess.check_output(["git", "-C", str(m2v_src), "rev-parse", "HEAD^{tree}"], text=True).strip()
    patch_digests = {rel: sha(ROOT / rel) for rel in m2v_patches}
    runtime_id = hashlib.sha256(
        (f"{m2v_rev}\n{m2v_tree}\n" + "\n".join(f"{k}:{v}" for k, v in sorted(patch_digests.items()))).encode()
    ).hexdigest()[:32]
    identity = dict(
        target="macos27",
        translator=m2v_rev,
        source_tree=m2v_tree,
        m2v_patches=patch_digests,
        component=metal_rev,
        runtime=runtime_id,
        manifest=hashlib.sha256(manifest.read_text().encode()).hexdigest(),
        inputs={
            **{p.name: sha(p) for p in sorted((metal_dst / "bridge").glob("*.rs"))},
            **{k: sha(v[0]) for k, v in fixtures.items()},
        },
    )

    final_raw = out / "macos27/libadreno_metal_bridge.a"
    auth_archive = STAGE / "build/arm64e-ir/libadreno_metal_authenticated.a"
    auth_meta = auth_archive.with_suffix(".a.json")
    if (final_raw.exists() and final_raw.with_suffix(".a.json").exists()
            and auth_archive.exists() and auth_meta.exists()):
        cached_raw = json.loads(final_raw.with_suffix(".a.json").read_text())
        cached_auth = json.loads(auth_meta.read_text())
        if cached_raw.get("identity") == identity and cached_auth.get("identity") == identity:
            print("Reusing cached PAC-authenticated Rust bridge archive", flush=True)
            return auth_archive, cached_auth

    rust_env = dict(
        env,
        PATH=f"{WORK}/bin:/root/.cargo/bin:{env['PATH']}",
        RUSTUP_HOME=str(WORK / "rustup"),
        CARGO_HOME=str(WORK / "cargo"),
        SDKROOT=env["PAD_METAL_SDK"],
        CC_arm64e_apple_darwin=str(WORK / "bin/clang"),
        CXX_arm64e_apple_darwin=str(WORK / "bin/clang++"),
        AR_arm64e_apple_darwin=str(WORK / "bin/llvm-ar"),
        NMB_COMPONENT_ID=metal_rev,
        NMB_RUNTIME_ID=runtime_id,
        NMB_FIXTURE_AIR=str(fixtures["runtime_examples"][1]),
        NMB_FC_AIR=str(fixtures["function_constant"][1]),
        NMB_SCANOUT_AIR=str(fixtures["scanout"][1]),
        NMB_YCBCR_AIR=str(fixtures["ycbcr"][1]),
        MACOSX_DEPLOYMENT_TARGET="27.0",
        RUSTC_BOOTSTRAP="1",
    )
    cargo = shutil.which("cargo", path=rust_env["PATH"]) or "/root/.cargo/bin/cargo"
    # Try offline fetch first; if any new crate (e.g. sha1) is missing, fetch via HTTP proxy
    # (overriding ~/.cargo/config.toml's socks5h proxy via CARGO_HTTP_PROXY).
    offline_check = subprocess.run(
        [cargo, "+1.98.0", "fetch", "--offline", "--manifest-path", str(manifest)],
        env=dict(rust_env, CARGO_NET_OFFLINE="true"),
    )
    if offline_check.returncode != 0:
        fetch_env = dict(rust_env,
                         CARGO_HTTP_PROXY="http://127.0.0.1:10808",
                         HTTP_PROXY="http://127.0.0.1:10808",
                         HTTPS_PROXY="http://127.0.0.1:10808",
                         http_proxy="http://127.0.0.1:10808",
                         https_proxy="http://127.0.0.1:10808")
        fetch_env.pop("CARGO_NET_OFFLINE", None)
        subprocess.run([cargo, "+1.98.0", "fetch", "--manifest-path", str(manifest)], check=True, env=fetch_env)

    target_dir = STAGE / "build/m2v-target"
    build_env = dict(rust_env, CARGO_NET_OFFLINE="true")
    subprocess.run([
        cargo, "+1.98.0", "-Z", "build-std=std,panic_unwind", "rustc", "--release",
        "--manifest-path", str(manifest), "--target", "arm64e-apple-darwin",
        "--target-dir", str(target_dir), "--", "--emit=llvm-bc", "-Csave-temps",
    ], check=True, env=build_env)

    final_raw = out / "macos27/libadreno_metal_bridge.a"
    final_raw.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(target_dir / "arm64e-apple-darwin/release/libadreno_metal_bridge.a", final_raw)
    raw_record = dict(identity=identity, sha256=sha(final_raw))
    write_json(final_raw.with_suffix(".a.json"), raw_record)

    auth_archive, auth_record = build_authenticated_archive(STAGE, env, final_raw, raw_record)
    return auth_archive, auth_record


def link_and_package(env: dict, metal_dst: Path, turnip_build: Path, auth_archive: Path, auth_record: dict,
                     adreno_rev: str, metal_rev: str, m2v_rev: str) -> None:
    build = STAGE / "build/adreno-metal-plugin-macos27-linux"
    code = build / BUNDLE / "Contents/MacOS"
    code.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(BASE / "build/adreno-metal-plugin-macos27-linux/AdrenoPM4.o", build / "AdrenoPM4.o")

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
        "-I", str(STAGE / "drivers/Adreno740"),
        "-I", str(STAGE / "kits/AdrenoPM4"),
        "-I", str(STAGE / ".cache/mesa-work/include"),
        "-I", str(STAGE / "build/turnip-smoke"),
        str(metal_dst / "NativeAdrenoMetalPlugin.mm"),
        str(metal_dst / "NativeBridgeMetalFrontend.mm"),
        str(build / "AdrenoPM4.o"),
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
    shutil.copytree(GUARDED / "staging" / BUNDLE, bundle)
    contents = bundle / "Contents"
    binary = contents / "MacOS/NativeAdrenoMetal"
    turnip = contents / "MacOS/libvulkan_freedreno.dylib"
    shutil.copyfile(code / "NativeAdrenoMetal", binary)
    shutil.copyfile(turnip_build / "src/freedreno/vulkan/libvulkan_freedreno.dylib", turnip)

    subprocess.run([str(llvm / "llvm-strip"), "-x", str(binary)], check=True, env=env)
    subprocess.run([str(llvm / "llvm-strip"), "-x", str(turnip)], check=True, env=env)
    subprocess.run([sys.executable, str(BASE / "scripts/macho-self-bind-weak-imports.py"), str(turnip)], check=True, env=env)

    signer = str(WORK / "bin/ldid-metal")
    subprocess.run([signer, "-S", "-Hsha256", "-Iorg.blu-sharky.turnip", str(turnip)], check=True, env=env)
    dylib_info = signed_gpu_binary(turnip, 6, "org.blu-sharky.turnip", {})
    uuid_text = subprocess.check_output([str(llvm / "llvm-dwarfdump"), "--uuid", str(turnip)], text=True, env=env)
    uuid = re.search(r"UUID:\s+([0-9A-Fa-f-]{36})", uuid_text)[1].replace("-", "").lower()

    profile = json.loads((turnip_build / "builtin-build-profile.json").read_text())
    metadata = contents / "Resources/gpu-build.json"
    manifest = json.loads(metadata.read_text())
    manifest.update(
        runtime=auth_record["identity"]["runtime"],
        bridge_component=metal_rev,
        component=metal_rev,
        metal_source_sha256=source_id,
        turnip=profile,
        turnip_uuid=uuid,
        cache_build=f"{auth_record['identity']['runtime']}-{uuid}",
    )
    write_json(metadata, manifest)

    seal = seal_resources(contents)
    subprocess.run([signer, "-S", "-Hsha256", "-Iorg.blu-sharky.NativeAdrenoMetal",
                    f"-E1:{contents / 'Info.plist'}", f"-E3:{seal}", str(binary)], check=True, env=env)
    plugin_info = signed_plugin(binary, contents)

    record = dict(
        adreno740_revision=adreno_rev,
        adreno_metal_revision=metal_rev,
        metal2vulkan_revision=m2v_rev,
        kernel_abi="upstream v2 128-entry submit (3104 bytes) + runtime-capabilities + timeline-wait-many",
        board_frontend_fixes=[
            "patches/adreno-metal/opd2404-video-surface-lifetime.patch",
            "patches/adreno-metal/opd2404-command-buffer-wait.patch",
            "16-byte IOSurface alignment (CoreImage)",
            "lock-free arm64e familyForCaller PC cache",
            "disable YCbCr IOSurfaceGetSeed skip for Iris33/VtHost direct writes",
            "read-only IO-coherent WindowServer IOSurface imports via tu_darwin_set_host_import_permissions",
        ],
        board_turnip_patches=[
            PATCH,
            "patches/mesa/opd2404-queue-finish-barrier.patch",
            "patches/mesa/opd2404-ro-host-import.patch",
        ],
        bridge=auth_record,
        plugin=plugin_info,
        turnip=dylib_info,
        turnip_source_id=profile["source_id"],
        turnip_uuid=uuid,
        cache_build=manifest["cache_build"],
        abi_header_sha256=sha(STAGE / "drivers/Adreno740/NativeAdrenoABI.h"),
        frontend_sha256=sha(metal_dst / "NativeBridgeMetalFrontend.mm"),
    )
    write_json(OUT / "plugin-build.json", record)
    print(f"BUILT: {OUT}")
    print(f"  NativeAdrenoMetal cdhash = {plugin_info['cdhash']} ({plugin_info['bytes']} B)")
    print(f"  Turnip dylib      cdhash = {dylib_info['cdhash']} ({dylib_info['bytes']} B)")
    print(f"  cache_build              = {manifest['cache_build']}")


def main() -> None:
    adreno_rev = git_rev(UP / "Adreno740")
    metal_rev = git_rev(UP / "AdrenoMetal")
    m2v_rev = git_rev(UP / "metal2vulkan")
    if adreno_rev != EXPECTED_ADRENO or metal_rev != EXPECTED_METAL or m2v_rev != EXPECTED_M2V:
        raise SystemExit(f"Unexpected upstream revs: {adreno_rev}, {metal_rev}, {m2v_rev}")
    env = tool_environment()
    STAGE.mkdir(parents=True, exist_ok=True)
    turnip_build = prepare_turnip(env)
    metal_dst = prepare_frontend()
    auth_archive, auth_record = build_rust_bridge(env, metal_dst, metal_rev, m2v_rev)
    link_and_package(env, metal_dst, turnip_build, auth_archive, auth_record, adreno_rev, metal_rev, m2v_rev)


if __name__ == "__main__":
    main()
