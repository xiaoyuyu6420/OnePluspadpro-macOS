#!/usr/bin/env python3
"""Install the board-owned platform and original inputs in its isolated UEFI tree."""

import os
from pathlib import Path
import shutil
import subprocess
import sys


ROOT = Path(os.environ.get("UNIXNU_DEVICE", Path(__file__).resolve().parents[1])).resolve()
REVISION = "fb4efb37b4ac289ce83ad94c7acb73defb87955c"


def main():
    from pad_12g_memory import verified_memory_and_cpu_count
    verified_memory_and_cpu_count()
    path = os.environ.get("UNIXNU_UEFI")
    if not path:
        raise SystemExit("Pass the isolated caihong firmware checkout through UNIXNU_UEFI")
    uefi = Path(path).resolve()
    revision = subprocess.check_output(["git", "-C", uefi, "rev-parse", "HEAD"], text=True).strip()
    if revision != REVISION:
        raise SystemExit("Firmware source differs from the reviewed Mu-Silicium revision")
    if uefi != ROOT / "sources/uefi-caihong":
        raise SystemExit("Use this board's isolated sources/uefi-caihong checkout")
    owned = ROOT / "firmware"
    for directory in ("Platforms", "Resources"):
        shutil.copytree(owned / directory, uefi / directory, dirs_exist_ok=True)
    loader = uefi / "BoardDarwinBoot"
    shutil.copytree(ROOT / "sources/UniXNU/drivers/DarwinBoot/DarwinBootPkg",
                    loader / "DarwinBootPkg", dirs_exist_ok=True)
    # Git for Windows may have checked out this submodule with CRLF. Apply the
    # board patches to LF sources in the disposable firmware build tree.
    for target in (loader / "DarwinBootPkg").rglob("*"):
        if target.is_file() and target.suffix in (".c", ".h", ".inf"):
            data = target.read_bytes()
            if b"\r\n" in data:
                target.write_bytes(data.replace(b"\r\n", b"\n"))
    for patch in ("darwinboot-dxe-console.patch", "darwinboot-opd2404-window.patch", "darwinboot-opd2404-log.patch",
                  "darwinboot-opd2404-handoff.patch", "darwinboot-opd2404-watchdog.patch",
                  "darwinboot-opd2404-ram-aperture.patch", "darwinboot-opd2404-display-watchdog.patch",
                  "darwinboot-opd2404-efi-memory-audit.patch"):
        subprocess.run(["patch", "--batch", "--forward", "-p1", "-i", str(owned / "patches" / patch)],
                       cwd=loader, check=True)
    shutil.copy2(owned / "Platforms/OnePlus/caihongPkg/Include/PadHandoffWatchdog.h",
                 loader / "DarwinBootPkg/Driver/PadHandoffWatchdog.h")
    sec = uefi / "Silicon/Silicium/SiliciumPkg/Sec/Sec.c"
    if "gSecEntryArg0" not in sec.read_text():
        # This Mu snapshot checks these files out with CRLF; the published
        # caihong integration patch uses LF. Normalize only its four inputs.
        for name in ("Sec/AArch64/ModuleEntryPoint.S", "Sec/Sec.c", "Sec/Sec.inf", "SiliciumPkg.dec"):
            target = uefi / "Silicon/Silicium/SiliciumPkg" / name
            data = target.read_bytes()
            if b"\r\n" in data:
                target.write_bytes(data.replace(b"\r\n", b"\n"))
        subprocess.run(["git", "apply", str(owned / "patches/mu-entry-fdt.patch")], cwd=uefi, check=True)
    shim = uefi / "BootShim/BootShim.S"
    if "FD_SIZE + (_Payload - _Head)" not in shim.read_text():
        subprocess.run(["git", "apply", str(owned / "patches/bootshim-image-size.patch")], cwd=uefi, check=True)
    subprocess.run([sys.executable, ROOT / "scripts/import_pad_firmware.py", "--uefi", uefi], check=True)
    subprocess.run([sys.executable, ROOT / "scripts/compose_pad_dtb.py"], check=True)
    print("caihong platform, stock firmware and shared initrd/FDT integration prepared.")


if __name__ == "__main__":
    main()
