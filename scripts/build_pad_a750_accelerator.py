#!/usr/bin/env python3
"""Stage the existing native accelerator class against the OPD2404 macOS ABI."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys


DEVICE = Path(os.environ["UNIXNU_DEVICE"]).resolve()
UPSTREAM = DEVICE / "sources/UniXNU"


def main():
    if len(sys.argv) != 2:
        raise SystemExit("Usage: build_pad_a750_accelerator.py <resolved kernel build tree>")
    tree = Path(sys.argv[1]).resolve(strict=True)
    sys.path.insert(0, str(tree / "scripts"))
    from kernel_target import ARCH, IOS_VERSION

    build = "26C5035r"
    if (ARCH, IOS_VERSION.split(".")[0], os.environ.get("UNIXNU_XNU_TARGET"),
            os.environ.get("UNIXNU_IPSW_BUILD")) != ("arm64e", "27", "macosx", build):
        raise SystemExit("The A750 accelerator bindings require the OPD2404 arm64e macOS profile")
    plan_path = UPSTREAM / f"scripts/data/ioaccelerator-base-abi-{build}.json"
    plan = json.loads(plan_path.read_text())
    cache_path = DEVICE / f"out/build/ipsw/{build}/kernelcache.decompressed"
    with cache_path.open("rb") as cache:
        digest = hashlib.file_digest(cache, "sha256").hexdigest()
    if digest != plan["kernelcache_sha256"] or plan["base_class"] != "IOAccelerator":
        raise SystemExit("The original IOAccelerator bindings do not match the selected macOS collection")

    output = tree / "build/adreno740-accelerator"
    output.mkdir(exist_ok=True)
    for name in ("Adreno740", "AdrenoMetal"):
        link = tree / "drivers" / name
        target = UPSTREAM / "drivers" / name
        if link.is_symlink() and link.resolve() == target.resolve():
            continue
        if link.exists() or link.is_symlink():
            raise SystemExit(f"Unexpected accelerator source directory: {link}")
        link.symlink_to(target, target_is_directory=True)

    recipe = UPSTREAM / "scripts/build-adreno740-accelerator.py"
    source = recipe.read_text()
    original = "llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'"
    if source.count(original) != 1:
        raise SystemExit("Review the updated native accelerator recipe before selecting Linux LLVM")
    llvm = shutil.which("llvm-objcopy")
    if not llvm:
        raise SystemExit("The Linux arm64e build requires LLVM objcopy")
    source = source.replace(original, "llvm = Path(linux_objcopy).parent")
    local_plan = tree / f"build/gpu-analysis/ioaccelerator-base-abi-{build}.json"
    local_plan.parent.mkdir(parents=True, exist_ok=True)
    if local_plan.exists() and local_plan.read_bytes() != plan_path.read_bytes():
        raise SystemExit("The resolved build tree contains different accelerator ABI inputs")
    local_plan.write_bytes(plan_path.read_bytes())
    # The checked native builder keeps this initializer deferred until the
    # original IOAccelerator metaclass has registered.
    namespace = {"__name__": "pad_a750_accelerator_recipe",
                 "__file__": str(tree / "scripts/build-adreno740-accelerator.py"),
                 "linux_objcopy": llvm}
    exec(compile(source, str(recipe), "exec"), namespace)


if __name__ == "__main__":
    main()
