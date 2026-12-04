#!/usr/bin/env python3
"""Build Route 3 native Metal -> Adreno 750 (0x43051401) driver for OPD2404 macOS 27.3 (arm64e).

Architecture (zero metal2vulkan, zero Vulkan/Turnip runtime, zero libLLVM, zero RustPacBoundary):
  - objc/NativeAdrenoMetalV2 : arm64e Objective-C++ IOGPUMetalDevice plugin
  - cpp/air-to-nir           : Direct Apple AIR -> Mesa NIR -> Adreno 750 IR3 compiler + Format-v3 cache
  - rust/native-metal-v2-ffi : Checked C ABI bridge + metal-plan + backend-xnu-adreno
                               (PAC-authenticated via toolchain/pad_rust_arm64e.cpp)
  - cpp/pm4-a740             : Adreno 750 (a7xx_gen3) PM4 command-stream emitter (GMEM + UBWC4 + Sysmem)
  - Mesa 85fda3b36405        : Compiler-only static archives (libfreedreno_ir3.a + libnir.a + util; NO Vulkan ICD)
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_pad_guarded_metal import seal_resources, sha, signed_plugin, write_json
from build_pad_turnip_tiles import BUNDLE, ROOT, WORK, tool_environment
from pad_recorded_bridge import machine_authentication

DRV = ROOT / "drivers/PadNativeMetal"
MESA_SRC = WORK / "upstream-20261126-stage/.cache/mesa-work"
MESA_MAC = WORK / "r3-mesa-macos27"
STAGE = WORK / "native-metal-r3-build"
OUT = ROOT / "out/gpu-a750-inputs/linux-native-metal-r3"

INFO_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
\t<key>CFBundleExecutable</key>
\t<string>NativeAdrenoMetal</string>
\t<key>CFBundleIdentifier</key>
\t<string>org.blu-sharky.NativeAdrenoMetal</string>
\t<key>CFBundlePackageType</key>
\t<string>BNDL</string>
\t<key>CFBundleShortVersionString</key>
\t<string>3</string>
\t<key>CFBundleVersion</key>
\t<string>3</string>
\t<key>LSMinimumSystemVersion</key>
\t<string>27.0</string>
\t<key>NSPrincipalClass</key>
\t<string>NativeAdrenoMetalDevice</string>
</dict>
</plist>
"""

MESA_COMPILER_LIBS = [
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/freedreno/fdl/libfreedreno_layout.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
]


def compile_parallel(jobs: list[tuple[list[str], Path]], env: dict) -> None:
    def _run(job: tuple[list[str], Path]) -> None:
        cmd, out_obj = job
        out_obj.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(cmd, env=env, check=True)

    with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as pool:
        futs = [pool.submit(_run, j) for j in jobs]
        for f in futs:
            f.result()


def ensure_pac_tool(env: dict) -> Path:
    llvm = Path(env["PAD_METAL_LLVM"])
    headers = llvm.parent / "include"
    libs = llvm.parents[2] / "lib/x86_64-linux-gnu"
    work = STAGE / "arm64e-ir"
    work.mkdir(parents=True, exist_ok=True)
    source = ROOT / "toolchain/pad_rust_arm64e.cpp"
    compiler = work / "pad-rust-arm64e"
    if not compiler.exists() or compiler.stat().st_mtime < source.stat().st_mtime:
        subprocess.run(
            ["g++", "-std=c++17", "-O2", "-I", str(headers), str(source),
             "-L", str(libs), f"-Wl,-rpath-link,{libs}", "-l:libLLVM-24.so", "-o", str(compiler)],
            env=env, check=True,
        )
    return compiler


def build_rust_authenticated(env: dict) -> tuple[Path, dict]:
    llvm = Path(env["PAD_METAL_LLVM"])
    rust_env = dict(
        env,
        PATH=f"{WORK}/bin:/root/.cargo/bin:{env['PATH']}",
        RUSTUP_HOME=str(WORK / "rustup"),
        CARGO_HOME=str(WORK / "cargo"),
        CARGO_NET_OFFLINE="true",
        SDKROOT=env["PAD_METAL_SDK"],
        CC_arm64e_apple_darwin=str(WORK / "bin/clang"),
        CXX_arm64e_apple_darwin=str(WORK / "bin/clang++"),
        AR_arm64e_apple_darwin=str(WORK / "bin/llvm-ar"),
        MACOSX_DEPLOYMENT_TARGET="27.0",
        RUSTC_BOOTSTRAP="1",
    )
    cargo = shutil.which("cargo", path=rust_env["PATH"]) or "/root/.cargo/bin/cargo"
    target_dir = STAGE / "rust-target"
    manifest = DRV / "rust/native-metal-v2-ffi/Cargo.toml"

    print("[1/5] Building Rust native-metal-v2-ffi (arm64e-apple-darwin, llvm-bc)...", flush=True)
    subprocess.run(
        [
            cargo, "+1.98.0", "-Z", "build-std=std,panic_unwind", "rustc", "--release",
            "--manifest-path", str(manifest),
            "--target", "arm64e-apple-darwin",
            "--target-dir", str(target_dir),
            "--lib", "--", "--emit=llvm-bc", "-Csave-temps",
        ],
        check=True,
        env=rust_env,
    )

    raw_archive = target_dir / "arm64e-apple-darwin/release/libnative_metal_v2_ffi.a"
    if not raw_archive.is_file():
        raise FileNotFoundError(f"Missing Rust staticlib: {raw_archive}")

    print("[2/5] Running pad-rust-arm64e LLVM IR PAC authentication...", flush=True)
    pac_tool = ensure_pac_tool(env)
    work = STAGE / "arm64e-ir"
    work.mkdir(parents=True, exist_ok=True)
    deps_dir = target_dir / "arm64e-apple-darwin/release/deps"
    members = subprocess.check_output([llvm / "llvm-ar", "t", str(raw_archive)], env=env, text=True).splitlines()
    if not members:
        raise ValueError("Empty Rust static archive")

    compiled = []
    rows = []
    for idx, member in enumerate(members):
        if Path(member).name != member:
            raise ValueError(f"Unsafe archive member name: {member}")
        stem = Path(member).stem
        bc_path = deps_dir / f"{stem}.bc"
        if bc_path.is_file():
            input_ir = bc_path
        else:
            raw_obj = work / f"member-{idx}.raw.o"
            with raw_obj.open("wb") as f:
                subprocess.run([llvm / "llvm-ar", "p", str(raw_archive), member], env=env, check=True, stdout=f)
            input_ir = work / f"member-{idx}.input.bc"
            subprocess.run(
                [llvm / "llvm-objcopy", "--dump-section", f"__LLVM,__bitcode={input_ir}",
                 str(raw_obj), str(work / f"member-{idx}.stripped.o")],
                check=True, env=env,
            )
            if not input_ir.is_file() or input_ir.stat().st_size == 0:
                raise ValueError(f"No embedded bitcode in archive member {member}")

        signed_bc = work / f"member-{idx}.auth.bc"
        out_obj = work / f"member-{idx}.o"
        inputs = dict(member=member, ir=sha(input_ir), compiler=sha(pac_tool), llc=sha(llvm / "llc"))
        receipt = work / f"member-{idx}-compile.json"
        cached = json.loads(receipt.read_bytes()) if receipt.is_file() else {}
        if cached.get("inputs") != inputs or not out_obj.is_file() or sha(out_obj) != cached.get("object_sha256"):
            counts = subprocess.check_output([str(pac_tool), str(input_ir), str(signed_bc)], env=env, text=True)
            m = re.fullmatch(r"Signed function addresses (\d+), authenticated indirect calls (\d+)\n", counts)
            if not m:
                raise ValueError(f"Unexpected pad-rust-arm64e output for {member}: {counts!r}")
            subprocess.run(
                [llvm / "llc", "-O=2", "-filetype=obj", "-relocation-model=pic", str(signed_bc), "-o", str(out_obj)],
                env=env, check=True,
            )
            cached = dict(
                member=member,
                inputs=inputs,
                signed_addresses=int(m[1]),
                authenticated_calls=int(m[2]),
                signed_ir_sha256=sha(signed_bc),
                object_sha256=sha(out_obj),
            )
            write_json(receipt, cached)
        insns = machine_authentication(llvm, out_obj, env)
        cached["machine_code"] = insns
        rows.append(cached)
        compiled.append(out_obj)

    if not any(r["machine_code"].get("blraaz", 0) > 0 and r["machine_code"].get("retab", 0) > 0 for r in rows):
        raise ValueError("Expected authenticated blraaz/retab instructions in Rust arm64e archive")

    final_archive = work / "libnative_metal_v2_ffi_authenticated.a"
    staged = work / "libnative_metal_v2_ffi_authenticated.new.a"
    staged.unlink(missing_ok=True)
    subprocess.run([llvm / "llvm-ar", "rcsD", str(staged), *[str(c) for c in compiled]], check=True, env=env)
    staged.replace(final_archive)
    return final_archive, dict(
        raw_archive_sha256=sha(raw_archive),
        authenticated_archive_sha256=sha(final_archive),
        modules=rows,
    )


def build_cpp_libs(env: dict) -> tuple[Path, Path]:
    cxx = str(Path(env["PAD_METAL_BIN"]) / "clang++")
    ar = str(Path(env["PAD_METAL_LLVM"]) / "llvm-ar")
    sdk = env["PAD_METAL_SDK"]

    base_flags = [
        cxx,
        "-target", "arm64e-apple-macos27.0",
        "-isysroot", sdk,
        "-std=c++20", "-O2", "-g", "-DNDEBUG=1",
        "-fstack-protector-strong",
        "-Wall", "-Wextra",
        "-Wno-unused-parameter", "-Wno-missing-field-initializers",
    ]

    print("[3/5] Compiling pm4-a740 and air-to-nir (arm64e-apple-macos27.0)...", flush=True)
    pm4_dir = DRV / "cpp/pm4-a740"
    pm4_objs = []
    jobs = []
    for name in (
        "descriptors_a740.cpp",
        "emitter.cpp",
        "gmem_a740.cpp",
        "ib_writer.cpp",
        "sysmem_3d.cpp",
        "ubwc_a740.cpp",
    ):
        obj = STAGE / "obj/pm4" / f"{Path(name).stem}.o"
        pm4_objs.append(obj)
        cmd = base_flags + [
            "-I", str(DRV / "schema/include"),
            "-I", str(pm4_dir / "include"),
            "-isystem", str(pm4_dir / "third_party/mesa-registers/generated"),
            "-c", str(pm4_dir / "src" / name),
            "-o", str(obj),
        ]
        jobs.append((cmd, obj))

    air_dir = DRV / "cpp/air-to-nir"
    air_objs = []
    air_mesa_flags = [
        "-DNM_AIR_HAS_MESA=1",
        "-DHAVE_FUNC_ATTRIBUTE_PACKED=1",
        "-DUTIL_ARCH_LITTLE_ENDIAN=1",
        "-DUTIL_ARCH_BIG_ENDIAN=0",
        "-DHAVE_PTHREAD=1",
        "-DHAVE_TIMESPEC_GET=1",
        "-DHAVE_STRUCT_TIMESPEC=1",
        "-Wno-deprecated-declarations",
        "-Wno-c99-designator",
        "-Wno-nested-anon-types",
        "-Wno-gnu-anonymous-struct",
        "-I", str(air_dir / "include"),
        "-I", str(air_dir / "src"),
        "-isystem", str(MESA_SRC / "include"),
        "-isystem", str(MESA_SRC / "src"),
        "-isystem", str(MESA_SRC / "src/compiler"),
        "-isystem", str(MESA_SRC / "src/compiler/nir"),
        "-isystem", str(MESA_SRC / "src/freedreno"),
        "-isystem", str(MESA_SRC / "src/freedreno/common"),
        "-isystem", str(MESA_SRC / "src/freedreno/ir3"),
        "-isystem", str(MESA_MAC / "src"),
        "-isystem", str(MESA_MAC / "src/compiler"),
        "-isystem", str(MESA_MAC / "src/compiler/nir"),
        "-isystem", str(MESA_MAC / "src/freedreno/ir3"),
        "-isystem", str(MESA_MAC / "src/freedreno/isa"),
    ]
    for name in (
        "mtlb_parser.cpp",
        "bitcode_reader.cpp",
        "air_metadata.cpp",
        "air_to_nir.cpp",
        "ir3_pipeline.cpp",
        "air_to_nir_cabi.cpp",
        "air_cache.cpp",
    ):
        obj = STAGE / "obj/air" / f"{Path(name).stem}.o"
        air_objs.append(obj)
        cmd = base_flags + air_mesa_flags + [
            "-c", str(air_dir / "src" / name),
            "-o", str(obj),
        ]
        jobs.append((cmd, obj))

    compile_parallel(jobs, env)

    pm4_lib = STAGE / "libpm4_a740.a"
    air_lib = STAGE / "libair_to_nir.a"
    pm4_lib.unlink(missing_ok=True)
    air_lib.unlink(missing_ok=True)
    subprocess.run([ar, "rcsD", str(pm4_lib), *[str(o) for o in pm4_objs]], env=env, check=True)
    subprocess.run([ar, "rcsD", str(air_lib), *[str(o) for o in air_objs]], env=env, check=True)
    return pm4_lib, air_lib


def link_and_audit(env: dict, rust_lib: Path, pm4_lib: Path, air_lib: Path, rust_rec: dict,
                   seed_cache: Path | None = None) -> None:
    cxx = str(Path(env["PAD_METAL_BIN"]) / "clang++")
    sdk = Path(env["PAD_METAL_SDK"])
    llvm = Path(env["PAD_METAL_LLVM"])
    signer = str(WORK / "bin/ldid-metal")

    for rel in MESA_COMPILER_LIBS:
        p = MESA_MAC / rel
        if not p.is_file():
            raise FileNotFoundError(f"Missing Mesa compiler static lib: {p}")

    print("[4/5] Compiling NativeAdrenoMetalV2.mm and linking zero-Vulkan arm64e bundle...", flush=True)
    objc_obj = STAGE / "obj/NativeAdrenoMetalV2.o"
    objc_obj.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            cxx,
            "-target", "arm64e-apple-macos27.0",
            "-isysroot", str(sdk),
            "-std=c++20", "-O2", "-g", "-DNDEBUG=1",
            "-fno-exceptions", "-fno-objc-exceptions",
            "-fobjc-arc", "-fstack-protector-strong",
            "-DNM_V2_HAS_AIR_COMPILER=1",
            "-DNM_V2_HAS_AIR_CACHE=1",
            "-Wno-deprecated-declarations",
            "-Wno-unused-parameter",
            "-Wno-missing-field-initializers",
            "-I", str(DRV / "schema/include"),
            "-I", str(DRV / "cpp/pm4-a740/include"),
            "-I", str(DRV / "cpp/air-to-nir/include"),
            "-I", str(DRV / "objc/NativeAdrenoMetalV2"),
            "-c", str(DRV / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"),
            "-o", str(objc_obj),
        ],
        env=env, check=True,
    )

    out_bin_raw = STAGE / "NativeAdrenoMetal.raw"
    linkmap_path = STAGE / "NativeAdrenoMetal.map"
    link_cmd = [
        cxx,
        "-target", "arm64e-apple-macos27.0",
        "-isysroot", str(sdk),
        "-bundle",
        "-Wl,-dead_strip",
        f"-Wl,-map,{linkmap_path}",
        str(objc_obj),
        str(rust_lib),
        str(pm4_lib),
        str(air_lib),
        *[str(MESA_MAC / rel) for rel in MESA_COMPILER_LIBS],
        "-lobjc", "-lc++", "-lz", "-lm",
        "-framework", "Foundation",
        "-framework", "CoreFoundation",
        "-framework", "Metal",
        "-framework", "IOSurface",
        "-framework", "IOKit",
        "-F", str(sdk / "System/Library/PrivateFrameworks"),
        "-framework", "IOGPU",
        "-o", str(out_bin_raw),
    ]
    subprocess.run(link_cmd, env=env, check=True)

    print("[5/5] Auditing PAC, zero-Vulkan, zero-m2v, and signing bundle...", flush=True)
    linkmap = linkmap_path.read_text(errors="replace")
    forbidden_map = (
        "libvulkan_freedreno", "metal2vulkan", "RustPacBoundary", "_nmb_pac_call_x",
        "vkCreateDevice", "vkCreateInstance", "tu_device", "tu_cmd_buffer",
    )
    for bad in forbidden_map:
        if bad in linkmap:
            raise ValueError(f"Forbidden legacy/Vulkan/unauthenticated symbol in linkmap: {bad}")

    nm_out = subprocess.check_output([llvm / "llvm-nm", "-u", str(out_bin_raw)], env=env, text=True)
    for bad_sym in ("_vkCreate", "_vkGetInstanceProcAddr", "_metal2vulkan", "_nmb_pac_call"):
        if bad_sym in nm_out:
            raise ValueError(f"Forbidden undefined symbol in final binary: {bad_sym}")

    pac_counts = machine_authentication(llvm, out_bin_raw, env)
    print(f"  Final binary PAC audit OK: {pac_counts}", flush=True)

    if OUT.exists():
        shutil.rmtree(OUT)
    bundle = OUT / "staging" / BUNDLE
    contents = bundle / "Contents"
    macos_dir = contents / "MacOS"
    res_dir = contents / "Resources"
    macos_dir.mkdir(parents=True, exist_ok=True)
    res_dir.mkdir(parents=True, exist_ok=True)

    binary = macos_dir / "NativeAdrenoMetal"
    shutil.copyfile(out_bin_raw, binary)
    subprocess.run([str(llvm / "llvm-strip"), "-x", str(binary)], check=True, env=env)
    binary.chmod(0o755)

    (contents / "Info.plist").write_text(INFO_PLIST)
    uuid_text = subprocess.check_output([str(llvm / "llvm-dwarfdump"), "--uuid", str(binary)], text=True, env=env)
    bin_uuid = re.search(r"UUID:\s+([0-9A-Fa-f-]{36})", uuid_text)[1].replace("-", "").lower()

    seed_count = 0
    if seed_cache and seed_cache.is_dir():
        dst_seed = res_dir / "air-cache"
        shutil.copytree(seed_cache, dst_seed)
        seed_count = sum(1 for p in dst_seed.rglob("*") if p.is_file())

    build_meta = dict(
        architecture="Route 3 NativeMetal (Zero m2v, Zero Vulkan/Turnip)",
        target="macos27",
        chip_id="0x43051401",
        board="opd2404",
        compiler="air-to-nir-v9-a750+mesa-85fda3b36405",
        mesa_revision="85fda3b36405bcaea8bffc64aa4f2651dc90770d",
        native_metal_upstream="ed1ac63",
        binary_uuid=bin_uuid,
        cache_build=f"r3-a750-{bin_uuid[:16]}",
        precompiled_seed_entries=seed_count,
    )
    write_json(res_dir / "gpu-build.json", build_meta)

    code_sig = contents / "_CodeSignature"
    code_sig.mkdir(parents=True, exist_ok=True)
    files_v1 = {}
    files_v2 = {}
    for res_file in sorted(res_dir.rglob("*")):
        if res_file.is_file():
            rel = res_file.relative_to(contents).as_posix()
            body = res_file.read_bytes()
            h1 = hashlib.sha1(body).digest()
            h2 = hashlib.sha256(body).digest()
            files_v1[rel] = h1
            files_v2[rel] = {"hash": h1, "hash2": h2}
    code_resources = {
        "files": files_v1,
        "files2": files_v2,
        "rules": {
            "^Resources/": True,
            "^Resources/.*\\.lproj/": {"optional": True, "weight": 1000.0},
            "^Resources/.*\\.lproj/locversion.plist$": {"omit": True, "weight": 1100.0},
            "^Resources/Base\\.lproj/": {"weight": 1010.0},
            "^version.plist$": True,
        },
        "rules2": {
            ".*\\.dSYM($|/)": {"weight": 11.0},
            "^(.*/)?\\.DS_Store$": {"omit": True, "weight": 2000.0},
            "^(Frameworks|SharedFrameworks|PlugIns|Plug-ins|XPCServices|Helpers|MacOS|Library/(Automator|Spotlight|LoginItems))/": {
                "nested": True,
                "weight": 10.0,
            },
            "^.*": True,
            "^Info\\.plist$": {"omit": True, "weight": 20.0},
            "^PkgInfo$": {"omit": True, "weight": 20.0},
            "^Resources/": {"weight": 20.0},
            "^Resources/.*\\.lproj/": {"optional": True, "weight": 1000.0},
            "^Resources/.*\\.lproj/locversion.plist$": {"omit": True, "weight": 1100.0},
            "^Resources/Base\\.lproj/": {"weight": 1010.0},
            "^_CodeSignature/": {"omit": True, "weight": 2000.0},
        },
    }
    seal = code_sig / "CodeResources"
    seal.write_bytes(plistlib.dumps(code_resources))
    subprocess.run(
        [signer, "-S", "-Hsha256", "-Iorg.blu-sharky.NativeAdrenoMetal",
         f"-E1:{contents / 'Info.plist'}", f"-E3:{seal}", str(binary)],
        check=True, env=env,
    )
    plugin_info = signed_plugin(binary, contents)

    record = dict(
        architecture="route3-native-metal-a750",
        zero_vulkan=True,
        zero_m2v=True,
        chip_id="0x43051401",
        pac_counts=pac_counts,
        rust_authenticated=rust_rec,
        plugin=plugin_info,
        turnip=None,
        cache_build=build_meta["cache_build"],
    )
    write_json(OUT / "plugin-build.json", record)
    print(f"SUCCESS: Route 3 NativeAdrenoMetal built at {OUT}", flush=True)
    print(f"  NativeAdrenoMetal cdhash = {plugin_info['cdhash']} ({plugin_info['bytes']} bytes)", flush=True)
    print(f"  Zero Vulkan / Zero m2v / Zero blr / Zero xpaci verified!", flush=True)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed-cache", type=Path, default=None,
                    help="Optional precompiled A750 Format-v3 air-cache directory to embed in Resources/air-cache")
    args = ap.parse_args()
    env = tool_environment()
    STAGE.mkdir(parents=True, exist_ok=True)
    rust_lib, rust_rec = build_rust_authenticated(env)
    pm4_lib, air_lib = build_cpp_libs(env)
    link_and_audit(env, rust_lib, pm4_lib, air_lib, rust_rec, seed_cache=args.seed_cache)


if __name__ == "__main__":
    main()
