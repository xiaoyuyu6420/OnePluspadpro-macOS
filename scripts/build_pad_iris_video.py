#!/usr/bin/env python3
"""Build OPD2404 SM8650 IRIS33 QcomIris + VideoToolbox paravirtualized decoder objects."""
import hashlib
import json
import shutil
import subprocess
from pathlib import Path


DEVICE = Path(__file__).resolve().parent.parent
SHENG_IRIS = DEVICE / "sources/UniXNU-sheng/drivers/QcomIris"
LINUX_CACHE = DEVICE / ".cache/pad-qcom-iris-linux"
ARM_SMMU = DEVICE / "sources/UniXNU/kits/ArmSmmu4K"


def _ensure_linux_sources():
    lock = json.loads((SHENG_IRIS / "tools/source-lock.json").read_text())["linux"]
    for rel, digest in lock["files"].items():
        target = LINUX_CACHE / rel
        if not target.is_file() or hashlib.sha256(target.read_bytes()).hexdigest() != digest:
            raise SystemExit(f"Missing or mismatched pinned Linux iris file: {target}")


def board_objects(tree, namespace):
    _ensure_linux_sources()
    iris_dir = tree / "build/opd2404-iris33"
    if not (iris_dir / "PadIrisInputs.h").is_file():
        raise SystemExit("Missing PadIrisInputs.h; run build_pad_source_storage.py with UNIXNU_PAD_IRIS33=1 first")

    stage = iris_dir / "qcom-iris-src"
    if stage.exists():
        shutil.rmtree(stage)
    for sub in ("include", "src", "kernel", "shim"):
        shutil.copytree(SHENG_IRIS / sub, stage / sub)
    for patch_name in ("caihong-hfi-queues.patch", "caihong-vpu33.patch"):
        subprocess.run(
            ["patch", "--batch", "--fuzz=0", "-p1", "-i", DEVICE / "patches/iris33" / patch_name],
            cwd=stage,
            check=True,
        )

    out = iris_dir / "obj"
    out.mkdir(parents=True, exist_ok=True)
    linux_iris = LINUX_CACHE / "drivers/media/platform/qcom/iris"
    shared_pkg = DEVICE / "sources/UniXNU-sheng/package"
    c_includes = (
        "-I", str(stage / "include"),
        "-I", str(stage / "src"),
        "-I", str(stage / "shim"),
        "-I", str(linux_iris),
        "-I", str(ARM_SMMU),
        "-I", str(tree / ".cache/xnu-work/osfmk"),
    )
    cpp_includes = (
        "-I", str(stage / "include"),
        "-I", str(stage / "kernel"),
        "-I", str(stage / "shim"),
        "-I", str(linux_iris),
        "-I", str(DEVICE / "package"),
        "-I", str(DEVICE / "package/iris33"),
        "-I", str(shared_pkg),
        "-I", str(iris_dir),
        "-I", str(ARM_SMMU),
        "-Os",
    )

    # Compile QcomIris C sources with osfmk flags (exact recipe as sheng's build-qcom-iris.py)
    recipe = json.loads(
        (tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json")
        .read_text()
        .strip()
        .rstrip(",")
    )
    objects = []
    c_sources = sorted((stage / "src").glob("*.c")) + [linux_iris / "iris_vpu_buffer.c"]
    for src in c_sources:
        obj = out / (src.stem + ".o")
        cmd, args, i = [], recipe["arguments"], 0
        while i < len(args):
            value = args[i]
            if value == recipe["file"]:
                cmd.append(str(src))
            elif value in ("-o", "-MF", "-MT", "-MJ"):
                if value == "-o":
                    cmd += ["-o", str(obj)]
                i += 1
            elif value == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
                i += 1
            elif not value.startswith("-W"):
                cmd.append(value)
            i += 1
        cmd += ["-Os", "-Wall", "-Wextra", "-Wno-unused-parameter", "-mgeneral-regs-only", *c_includes]
        result = subprocess.run(cmd, cwd=recipe["directory"], text=True, capture_output=True)
        if result.returncode:
            raise SystemExit(f"{src}:\n{result.stderr[-4000:]}")
        objects.append(obj)

    # Compile C++ board glue + IrisMedia + VtHost + VtParavirt
    cpp_sources = (
        DEVICE / "package/PadIrisVideoProbe.cpp",
        stage / "kernel/IrisMedia.cpp",
        stage / "kernel/VtHost.cpp",
        stage / "kernel/VtParavirt.cpp",
    )
    for src in cpp_sources:
        obj = out / (src.stem + ".o")
        namespace["compile_cpp"](src, obj, cpp_includes)
        if src.name == "VtParavirt.cpp":
            late = out / "VtParavirt.late.o"
            subprocess.run(
                [
                    "llvm-objcopy",
                    "--remove-section=__DATA,__mod_init_func",
                    "--globalize-symbol=__GLOBAL__sub_I_VtParavirt.cpp",
                    obj,
                    late,
                ],
                check=True,
            )
            objects.append(late)
        else:
            objects.append(obj)
    return objects
