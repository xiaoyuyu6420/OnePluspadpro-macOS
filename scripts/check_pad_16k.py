#!/usr/bin/env python3
"""Compile XNU's OPD2404 granule constants on Linux; this is not a kernel build."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def run(argv, **kwargs):
    return subprocess.run([str(value) for value in argv], check=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="pristine selected XNU source")
    parser.add_argument("--core", type=Path, default=ROOT / "sources/UniXNU")
    parser.add_argument("--output", type=Path, default=ROOT / "out/native-16k-check")
    parser.add_argument("--clang", default="/opt/unixnu-linux/llvm/bin/clang")
    args = parser.parse_args()
    source, core, output = args.source.resolve(), args.core.resolve(), args.output.resolve()
    sys.path.insert(0, str(core / "scripts"))
    from unixnu.config import parse_config

    config = parse_config((ROOT / "configs/opd2404_macos_defconfig").read_text())
    flags = shlex.split(config["XNU_EXTRA_CFLAGS"])
    if "-DXNU_BOARD_OPD2404=1" not in flags or config.get("XNU_NATIVE_CS_HASH_CACHE") is not False:
        parser.error("the OPD2404 config must select its board and disable native-4K signature hashes")
    compiler = Path(args.clang)
    objcopy = shutil.which("llvm-objcopy")
    if not compiler.is_file() or not objcopy:
        parser.error("clang and llvm-objcopy are required")
    output.mkdir(parents=True, exist_ok=True)
    patches = [core / "patches/xnu-12377/bcm2837-machine-config.patch",
               ROOT / "patches/xnu/opd2404-native-16k.patch"]
    results = {}
    with tempfile.TemporaryDirectory(prefix="granules-", dir=output) as temporary:
        work = Path(temporary) / "xnu"
        # Work on a private copy; never alter the reference source or another port.
        shutil.copytree(source, work, ignore=shutil.ignore_patterns(".git"))
        for patch in patches:
            run(["git", "apply", "--check", patch], cwd=work)
            run(["git", "apply", patch], cwd=work)
        for mode, selected, shift, tg0, tg1 in (
            ("upstream-4k-control", [], 12, 0, 2),
            ("opd2404-16k", flags, 14, 2, 1),
        ):
            assembly = output / f"{mode}.S"
            assembly.write_text(
                '#include <pexpert/arm64/board_config.h>\n'
                '#include <arm64/proc_reg.h>\n'
                f'.if ARM_PGSHIFT != {shift}\n.error "wrong CPU page shift"\n.endif\n'
                f'.if ((TCR_EL1_BOOT >> 14) & 3) != {tg0}\n.error "wrong TTBR0 granule"\n.endif\n'
                f'.if ((TCR_EL1_BOOT >> 30) & 3) != {tg1}\n.error "wrong TTBR1 granule"\n.endif\n'
                '.data\n.quad TCR_EL1_BOOT\n.quad ARM_PGBYTES\n')
            obj = output / f"{mode}.o"
            command = [compiler, "--target=aarch64-none-elf", "-D__arm64__=1", "-DKERNEL_PRIVATE=1",
                       "-DASSEMBLER", "-D__ASSEMBLER__", "-DARM64_BOARD_CONFIG_BCM2837=1",
                       "-ffreestanding", "-Werror", *selected, "-c",
                       "-I", work / "osfmk", "-I", work / "pexpert", "-I", work / "EXTERNAL_HEADERS",
                       assembly, "-o", obj]
            run(command)
            binary = output / f"{mode}.bin"
            run([objcopy, "--dump-section", f".data={binary}", obj])
            tcr, page_bytes = struct.unpack("<QQ", binary.read_bytes())
            results[mode] = {"page_bytes": page_bytes, "tcr_el1_boot": hex(tcr),
                             "tg0": (tcr >> 14) & 3, "tg1": (tcr >> 30) & 3,
                             "command": shlex.join(map(str, command))}
            print(f"{mode}: {page_bytes} bytes, TG0={tg0}, TG1={tg1}")
    report = {"observed_at": datetime.now(timezone.utc).isoformat(),
              "scope": "Compile-time machine constants only; no kernel or device execution",
              "source": str(source),
              "compiler": subprocess.check_output([compiler, "--version"], text=True).splitlines()[0],
              "patches": {str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
                          for path in patches}, "results": results,
              "kernel_built": False, "device_boot_verified": False}
    (output / "granules.json").write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
