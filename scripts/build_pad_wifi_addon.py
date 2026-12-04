#!/usr/bin/env python3
"""Stage WCN7850 firmware with the board's signed Metal runtime."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PREFIX = "firmware/ath12k/WCN7850/hw2.0"
PUBLIC = {
    "amss.bin": "43aadfd3df887f27de74020273aee484bac6a31dd53068f91baf2a9b094d6a68",
    "m3.bin": "0e72f44df7defc269fe92dcea25d4d409046c04b77d41c510c52879b3dfc1055",
    "Notice.txt": "515bf4c9d620a87458e4447fe01a0e9bc384d1c3e0037cc4c3d2037b1ff25525",
}
STOCK = {
    # OPD2404_16.0.5.1201(CN01) modem.img /image/kiwi, read from the bound tablet's OTA.
    # The reference unit's pinned copies differ; these are this build's stock files.
    "board.bin": ("bdwlan.elf", "49bd37bc478fc6c1bf10c218687ceab4d49b3cdf83625a0d7fa540e20d36cd33"),
    "regdb.bin": ("regdb.bin", "2bc1e8f253b44f956508f1bff37373d92a836578ff442470a976e7d4a463e8bd"),
}

def station_service(out, owner_trust):
    module = ROOT / "sources/UniXNU-sheng/drivers/Ath12kWifi"
    work = ROOT / ".cache/pad-metal-linux"
    llvm = work / "llvm-apt/sysroot/usr"
    env = dict(os.environ, PATH=f"{work}/bin:{os.environ['PATH']}", PAD_METAL_BIN=str(work / "bin"),
               PAD_METAL_LLVM=str(llvm / "lib/llvm-24/bin"),
               PAD_METAL_SDK=str(work / "sdk-extract/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk"),
               LD_LIBRARY_PATH=f"{llvm}/lib/x86_64-linux-gnu:{llvm}/lib/llvm-24/lib")
    subprocess.run([sys.executable, module / "tools/build-supplicant.py", "--target", "macos"], env=env, check=True)
    binary = out / "unixnu-wpa_supplicant"
    shutil.copy2(module / "out/wpa-macos/bin/wpa_supplicant", binary)
    identifier = "org.unixnu.wifi.supplicant"
    entitlements = out / "supplicant-entitlements.plist"
    entitlements.write_bytes(plistlib.dumps({}))
    subprocess.run([ROOT / ".cache/runtime-tools/ldid16k", f"-S{entitlements}", "-Hsha256",
                    f"-I{identifier}", binary], check=True)
    sys.path.insert(0, str(ROOT / "toolchain"))
    from macho_signature import inspect
    signature = inspect(binary, identifier, subtypes=(0x80000002, 0x81000002))
    prior = ROOT / owner_trust["path"]
    if hashlib.sha256(prior.read_bytes()).hexdigest() != owner_trust["sha256"]:
        raise ValueError("The signed GPU runtime trust bundle differs from the recorded input")
    trust = out / "owner-trust.bundle"
    subprocess.run([sys.executable, ROOT / "sources/UniXNU/scripts/trust-append-module.py", prior, trust,
                    signature["cdhash"]], check=True)
    # The macOS addon installs Library entries on Data before launchd starts.
    job = dict(Label=identifier, ProgramArguments=["/private/var/ngpu/bin/unixnu-wpa_supplicant", "-Dsheng",
               "-ien0", "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf", "-q", "-s"],
               RunAtLoad=True, KeepAlive=True, ThrottleInterval=3, UserName="root", Umask=0o77,
               ProcessType="Interactive")
    entries = [("bin/unixnu-wpa_supplicant", 0o755, binary.read_bytes()),
               ("etc/wifi/wpa_supplicant.conf", 0o644, b"ap_scan=1\n"),
               (f"Library/LaunchDaemons/{identifier}.plist", 0o644, plistlib.dumps(job))]
    return entries, signature, {"path": str(trust.relative_to(ROOT)), "sha256": hashlib.sha256(trust.read_bytes()).hexdigest()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock", type=Path, required=True, help="Directory with the bound tablet's ODM files")
    parser.add_argument("--linux-firmware", type=Path, default=Path("/lib/firmware/ath12k/WCN7850/hw2.0"))
    parser.add_argument("--metal", type=Path, default=ROOT / "out/gpu-a750-inputs/linux-metal-guarded/build.json")
    parser.add_argument("--stock-amss", action="store_true", help="Use the bound tablet's selected kiwi/amss20.bin")
    parser.add_argument("--output", type=Path, default=ROOT / "out/wifi-wcn7850/runtime")
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    runtime = json.loads(args.metal.read_text())
    base = ROOT / runtime["addon"]["path"]
    if hashlib.sha256(base.read_bytes()).hexdigest() != runtime["addon"]["sha256"]:
        raise ValueError("The source addon differs from its build record")
    codec = runpy.run_path(str(ROOT / "sources/UniXNU/scripts/addon-add-dir.py"))
    existing = codec["read"](base)
    names = {name for name, _, _ in existing}
    entries = existing.copy()
    assets = {}
    stock = dict(STOCK)
    if args.stock_amss:
        stock["amss.bin"] = ("amss20.bin", "4d8b34c21ceef08924989b07227a73e345befcae871f876e492a5676481ecdbf")
    for name, checksum in {**PUBLIC, **{k: v[1] for k, v in stock.items()}}.items():
        body = ((args.stock / stock[name][0]).read_bytes() if name in stock else
                subprocess.check_output(["zstd", "-dc", args.linux_firmware / (name + ".zst")]))
        target = PREFIX + "/" + name
        if hashlib.sha256(body).hexdigest() != checksum or target in names:
            raise ValueError(f"Unexpected WCN7850 firmware input or duplicate addon path: {name}")
        entries.append((target, 0o644, body))
        assets[name] = {"sha256": checksum, "bytes": len(body)}
    service, signature, trust = station_service(out, runtime["owner_trust"])
    # Replace any previous disposable association on persistent Data.
    entries.append((PREFIX + "/join.txt", 0o600, b"\n\n"))
    if any(name in names for name, _, _ in service):
        raise ValueError("Duplicate station service entry in the source addon")
    entries.extend(service)
    addon = out / "addon.bin"
    codec["write"](addon, entries)
    if codec["read"](addon) != entries:
        raise ValueError("Wireless addon readback differs")
    runtime.update(firmware=assets, supplicant=signature, owner_trust=trust, addon={"path": str(addon.relative_to(ROOT)),
                                         "sha256": hashlib.sha256(addon.read_bytes()).hexdigest()})
    (out / "build.json").write_text(json.dumps(runtime, indent=2) + "\n")


if __name__ == "__main__":
    main()
