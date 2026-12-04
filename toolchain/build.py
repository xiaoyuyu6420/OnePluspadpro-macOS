#!/usr/bin/env python3
"""Reproduce this board's isolated Linux kernel compiler; no test suites."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess


ROOT = Path(__file__).resolve().parents[1]
REVISION = "58c46bae21181fb4240cf964461bea738d96d50e"


def run(*args, **kwargs):
    subprocess.run([str(arg) for arg in args], check=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-toolchain", type=Path, default=Path("/opt/unixnu-linux"))
    parser.add_argument("--jobs", type=int, default=16)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    source = ROOT / "sources/llvm-pad"
    build = ROOT / ".cache/llvm-pad-build"
    prefix = ROOT / ".cache/pad-toolchain"
    base = args.base_toolchain.resolve()
    if not (base / "CommandLineTools/usr/bin/clang").is_file() or not (base / "CommandLineTools/SDKs/MacOSX.sdk").is_dir():
        parser.error("require the existing UniXNU Linux support tools in --base-toolchain")
    patch = ROOT / "toolchain/llvm-pad.patch"
    if not source.exists():
        run("git", "clone", "--filter=blob:none", "--no-checkout",
            "https://github.com/llvm/llvm-project.git", source)
        run("git", "-C", source, "checkout", "--detach", REVISION)
    head = subprocess.check_output(["git", "-C", str(source), "rev-parse", "HEAD"], text=True).strip()
    if head != REVISION:
        raise SystemExit("LLVM revision differs; use the pinned isolated checkout")
    # Reverse-check identifies this exact patch, including its added files.
    applied = subprocess.run(["git", "-C", str(source), "apply", "--reverse", "--check", str(patch)],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if applied.returncode:
        run("git", "-C", source, "apply", "--check", patch)
        run("git", "-C", source, "apply", patch)
    for item in base.iterdir():
        if item.name == "llvm":
            continue
        destination = prefix / item.name
        if item.is_dir():
            shutil.copytree(item, destination, dirs_exist_ok=True, symlinks=True)
        else:
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(item, destination, follow_symlinks=False)
    run("cmake", "-G", "Ninja", "-S", source / "llvm", "-B", build,
        "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_INSTALL_PREFIX={prefix / 'llvm'}",
        "-DCMAKE_C_COMPILER=/usr/bin/clang-21", "-DCMAKE_CXX_COMPILER=/usr/bin/clang++-21",
        "-DLLVM_ENABLE_PROJECTS=clang", "-DLLVM_TARGETS_TO_BUILD=AArch64", "-DLLVM_USE_LINKER=lld",
        "-DLLVM_PARALLEL_LINK_JOBS=1", "-DLLVM_INCLUDE_TESTS=OFF", "-DCLANG_INCLUDE_TESTS=OFF",
        "-DLLVM_INCLUDE_BENCHMARKS=OFF", "-DLLVM_INCLUDE_EXAMPLES=OFF")
    run("cmake", "--build", build, "--target", "install-clang", "install-clang-resource-headers",
        "install-llvm-objcopy", "install-llvm-nm",
        "--parallel", args.jobs)
    # Component recipes find these through the toolchain's bin directory.
    # Older host objcopy releases cannot globalize Mach-O constructors.
    for name in ("llvm-objcopy", "llvm-nm"):
        link = prefix / "bin" / name
        link.unlink(missing_ok=True)
        link.symlink_to(Path("..") / "llvm" / "bin" / name)
    wrapper = prefix / "CommandLineTools/usr/bin/clang"
    if wrapper.is_symlink():
        wrapper.unlink()
    shutil.copy2(ROOT / "toolchain/clang-pad-wrapper", wrapper)
    wrapper.chmod(0o755)
    (prefix / "pad-compiler.json").write_text(json.dumps(dict(
        llvm_revision=REVISION, patch_sha256=hashlib.sha256(patch.read_bytes()).hexdigest(),
        base_toolchain=str(base), tests_run=False), indent=2) + "\n")


if __name__ == "__main__":
    main()
