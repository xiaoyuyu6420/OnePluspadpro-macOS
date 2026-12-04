"""Build the guarded Metal runtime with a recording-owned import callback."""
import json
from pathlib import Path
import shutil
import subprocess
import sys

from build_pad_turnip_tiles import BASE, ROOT, WORK, sha

RUNTIME_REVISION = "779eb522b45615ab7a2e96f823502715238e472b"
RUNTIME_SOURCE_TREE = "d7847be02609b6893000729b25e4ceaa8b02c727"
RUNTIME_PATCHED_TREE = "74c562abed80c116092834f8b656884e82d54122"


def prepare_runtime(stage, metal_revision, env, translator_patches=(), translator_checkout=None):
    scripts = stage / "scripts"
    scripts.mkdir(parents=True, exist_ok=True)
    shutil.copytree(BASE / "scripts/data", scripts / "data", dirs_exist_ok=True)
    metal = stage / "drivers/AdrenoMetal"
    upstream = metal / "bridge/patches"
    guard = upstream / "0064-copies-leave-unreachable-pages-alone.patch"
    if sha(guard) != "6396a317d7163c1ed7432ca4dd6bc88706568de66666598bccdd8bac12547b8c":
        raise ValueError("Unexpected upstream Metal buffer guard")
    patch = ROOT / "patches/adreno-metal/command-buffer-import-owner.patch"
    shutil.copyfile(patch, upstream / patch.name)
    for extra in translator_patches:
        shutil.copyfile(extra, upstream / extra.name)
    if translator_checkout is not None:
        head = subprocess.check_output(["git", "-C", translator_checkout, "rev-parse", "HEAD", "HEAD^{tree}"],
                                       text=True).splitlines()
        if head != [RUNTIME_REVISION, RUNTIME_SOURCE_TREE]:
            raise ValueError("The runtime checkout differs from the verified pre-removal revision")
        pins = scripts / "data/gpu-metal-vulkan-inputs.json"
        inputs = json.loads(pins.read_bytes())
        inputs["translator"]["commit"] = RUNTIME_REVISION
        inputs["translator"]["files"] = {name: sha(translator_checkout / name) for name in inputs["translator"]["files"]}
        pins.write_text(json.dumps(inputs, indent=2) + "\n")
        rebase = ROOT / "patches/adreno-metal/upstream/rebase-779eb522.patch"
        subprocess.run(["patch", "--batch", "--fuzz=0", "-p1", "-i", rebase], cwd=upstream, check=True)
    recipe = (BASE / "scripts/build-adreno-metal-bridge.py").read_text()
    old = "    '0064-copies-leave-unreachable-pages-alone.patch']]"
    component = "component_id = subprocess.check_output(['git', '-C', str(ROOT / 'drivers/AdrenoMetal'), 'rev-parse', 'HEAD'], text=True).strip()"
    bridge_input = "'bridge': ROOT / 'drivers/AdrenoMetal/bridge/NativeMetalBridge.rs',"
    for needle in (old, component, bridge_input):
        if recipe.count(needle) != 1:
            raise ValueError("Unexpected recorded bridge build recipe")
    additions = ",\n    ".join(repr(p.name) for p in (patch, *translator_patches))
    recipe = recipe.replace(old, old[:-2] + ",\n    " + additions + "]]")
    recipe = recipe.replace(component, "component_id = " + repr(metal_revision))
    recipe = recipe.replace(bridge_input, bridge_input + "\n                    'objects': ROOT / 'drivers/AdrenoMetal/bridge/NativeMetalObjects.rs',")
    # Save the optimized fat-LTO bitcode for the exact bridge member handed to the linker.
    call = "result = subprocess.run(cargo + ['build', '--release'"
    tail = "'--target-dir', target_dir], env=env"
    if recipe.count(call) != 1 or recipe.count(tail) != 1:
        raise ValueError("Unexpected Rust compiler command")
    recipe = recipe.replace(call, call.replace("'build'", "'rustc'"))
    recipe = recipe.replace(tail, "'--target-dir', target_dir, '--', '--emit=llvm-bc', '-Csave-temps'], env=env")
    builder = scripts / "build-caihong-recorded-bridge.py"
    builder.write_text(recipe)
    source = stage / "translator" if translator_patches else WORK / "scoped-recipes/translator"
    if not source.exists():
        source.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["cp", "--reflink=auto", "-a", translator_checkout or WORK / "metal2vulkan", source], check=True)
    build = stage / "build/adreno-metal-bridge"
    build.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(BASE / "build/adreno-metal-bridge/Cargo.lock", build / "Cargo.lock")
    rust = dict(env, PATH=f"{WORK}/bin:/root/.cargo/bin:{env['PATH']}", RUSTUP_HOME=str(WORK / "rustup"),
                CARGO_HOME=str(WORK / "cargo"), CARGO_NET_OFFLINE="true", SDKROOT=env["PAD_METAL_SDK"],
                CC_arm64e_apple_darwin=str(WORK / "bin/clang"), CXX_arm64e_apple_darwin=str(WORK / "bin/clang++"),
                AR_arm64e_apple_darwin=str(WORK / "bin/llvm-ar"))
    subprocess.run([sys.executable, builder, "--target", "macos27", "--source", source], check=True, env=rust)
    archive = build / "macos27/libadreno_metal_bridge.a"
    record = json.loads(archive.with_suffix(".a.json").read_bytes())
    if translator_checkout is not None and record["identity"]["source_tree"] != RUNTIME_PATCHED_TREE:
        raise ValueError("The compiled runtime differs from the cross-checked driver sources")
    if (sha(archive) != record["sha256"] or record["identity"]["inputs"]["objects"] != sha(metal / "bridge/NativeMetalObjects.rs")
            or record["identity"]["source_tree"] == "6ab46c8830323e1c40f12acb5e7e773fe99fa957"):
        raise ValueError("The recorded bridge, guarded runtime and native inputs differ")
    return archive, record


def machine_authentication(llvm, obj, env):
    # LLVM lowers its own switch tables using register branches. Indirect Rust calls
    # have been annotated in IR and must never be emitted as plain BLR.
    from collections import Counter
    counts = Counter()
    with subprocess.Popen([llvm/"llvm-objdump","-d","--no-show-raw-insn","--no-leading-addr",obj],
                          env=env, text=True, stdout=subprocess.PIPE) as process:
        for line in process.stdout:
            fields = line.split(None, 1)
            if fields and fields[0] in {"blraaz","blraa","braaz","braa","retab","retaa","blr","xpaci"}:
                counts[fields[0]] += 1
        if process.wait():
            raise ValueError("Cannot read the arm64e machine code")
    if counts["blr"] or counts["xpaci"]:
        raise ValueError("Unauthenticated indirect call or stripped code pointer in backend output")
    return dict(counts)


def build_authenticated_archive(stage, env, archive, rust):
    """Recompile the exact Rust archive's optimized LLVM modules with authenticated indirect calls."""
    import re
    from build_pad_turnip_tiles import write_json

    llvm = Path(env["PAD_METAL_LLVM"])
    headers = llvm.parent / "include"
    libs = llvm.parents[2] / "lib/x86_64-linux-gnu"
    work = stage / "build/arm64e-ir"
    work.mkdir(parents=True, exist_ok=True)
    source = ROOT / "toolchain/pad_rust_arm64e.cpp"
    compiler = work / "pad-rust-arm64e"
    subprocess.run(["g++", "-std=c++17", "-O2", "-I", headers, source, "-L", libs,
                    f"-Wl,-rpath-link,{libs}", "-l:libLLVM-24.so", "-o", compiler], env=env, check=True)
    if sha(archive) != rust["sha256"]:
        raise ValueError("Unsigned compiler inputs differ from the recorded Rust sources")
    objects = subprocess.check_output([llvm/"llvm-ar", "t", archive], env=env, text=True).splitlines()
    if (len(objects) != 2 or not objects[0].startswith("adreno_metal_bridge-")
            or not objects[1].startswith("compiler_builtins-") or any(Path(s).name != s for s in objects)):
        raise ValueError("Unexpected archive member list for the arm64e build")
    dependencies = stage / "build/m2v-target/arm64e-apple-darwin/release/deps"
    bitcode = (dependencies / objects[0]).with_suffix(".bc")
    builtin = work / "builtins.raw.o"
    with builtin.open("wb") as stream:
        subprocess.run([llvm/"llvm-ar", "p", archive, objects[1]], env=env, check=True, stdout=stream)
    if sha(builtin) != sha(dependencies / objects[1]):
        raise ValueError("Compiler-builtins do not match the Rust archive")
    builtin_ir = work / "builtins.input.bc"
    subprocess.run([llvm/"llvm-objcopy", "--dump-section", f"__LLVM,__bitcode={builtin_ir}",
                    builtin, work/"builtins.sections.o"], check=True, env=env)
    compiled = []
    rows = []
    for module, input_ir in (("bridge", bitcode), ("builtins", builtin_ir)):
        signed = work / (module+".auth.bc")
        obj = work / (module+".o")
        inputs = dict(ir=sha(input_ir), compiler=sha(compiler), llc=sha(llvm/"llc"))
        receipt = work / (module+"-compile.json")
        valid = json.loads(receipt.read_bytes()) if receipt.is_file() else {}
        if valid.get("inputs") != inputs or not obj.is_file() or sha(obj) != valid.get("object_sha256"):
            counts = subprocess.check_output([compiler, input_ir, signed], env=env, text=True)
            m = re.fullmatch(r"Signed function addresses (\d+), authenticated indirect calls (\d+)\n", counts)
            if not m or (module == "bridge" and min(map(int, m.groups())) < 1):
                raise ValueError("Missing authentication at Rust function pointer boundaries")
            subprocess.run([llvm/"llc","-O=2","-filetype=obj","-relocation-model=pic",signed,"-o",obj],
                           env=env, check=True)
            valid = dict(module=module, inputs=inputs, signed_addresses=int(m[1]), authenticated_calls=int(m[2]),
                         signed_ir_sha256=sha(signed), object_sha256=sha(obj))
            write_json(receipt, valid)
        instructions = machine_authentication(llvm, obj, env)
        if module == "bridge" and (not instructions.get("blraaz") or not instructions.get("retab")):
            raise ValueError("Expected native, authenticated calls and returns in the Mach-O object")
        valid["machine_code"] = instructions
        rows.append(valid)
        compiled.append(obj)
    final = work / "libadreno_metal_authenticated.a"
    staged = work / "libadreno_metal_authenticated.new.a"
    staged.unlink(missing_ok=True)
    subprocess.run([llvm/"llvm-ar","rcsD",staged,*compiled],check=True,env=env)
    staged.replace(final)
    record = dict(identity=rust["identity"], original_archive_sha256=rust["sha256"], sha256=sha(final),
                  arm64e_indirect_calls="authenticated", compiler_source_sha256=sha(source), modules=rows)
    write_json(final.with_suffix(".a.json"), record)
    return final, record
