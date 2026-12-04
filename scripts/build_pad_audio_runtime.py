#!/usr/bin/env python3
"""Add the signed OPD2404 CoreAudio HAL to a Direct UFS Metal runtime."""
import argparse
import hashlib
import json
import plistlib
import runpy
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from build_pad_audio_hal import BUNDLE_ID, BUNDLE_REL, ROOT, verify_and_cdhash

AUDIO_SERVER_PLUGIN_TYPE = "443ABAB8-E7B3-491A-B985-BEB9187030DB"


def artifact_record(path):
    with path.open("rb") as source:
        digest = hashlib.file_digest(source, "sha256").hexdigest()
    return {"path": str(path), "sha256": digest, "bytes": path.stat().st_size}


def trust_modules(path):
    data = path.read_bytes()
    count, = struct.unpack_from("<I", data)
    starts = [*struct.unpack_from(f"<{count}I", data, 4), len(data)]
    if not count or starts[0] != 4 * (count + 1) or any(a >= b for a, b in zip(starts, starts[1:])):
        raise ValueError(f"Invalid trust bundle layout in {path}")
    return [data[a:b] for a, b in zip(starts, starts[1:])]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-runtime", type=Path, default=ROOT / "out/wifi-wcn7850/runtime/build.json")
    parser.add_argument("--hal-report", type=Path, required=True, help="Receipt from build_pad_audio_hal.py")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    runtime = json.loads(args.base_runtime.read_bytes())
    report = json.loads(args.hal_report.read_bytes())
    output = args.output.resolve()
    device = json.loads((ROOT / "device.json").read_bytes())
    if runtime.get("board") != device["adb_serial"] or runtime.get("profile") != "macos-27.3-26C5035r":
        raise ValueError("Expected a Metal runtime for this OPD2404 macOS profile")
    base_addon = (ROOT / runtime["addon"]["path"]).resolve()
    base_trust = (ROOT / runtime["owner_trust"]["path"]).resolve()
    for name, path in (("addon", base_addon), ("owner_trust", base_trust)):
        if artifact_record(path)["sha256"] != runtime[name]["sha256"]:
            raise ValueError(f"The base {name} differs from its receipt")

    hal = args.hal_report.resolve().parent
    executable = f"{BUNDLE_REL}/Contents/MacOS/OPD2404Audio"
    info_path = f"{BUNDLE_REL}/Contents/Info.plist"
    signature = verify_and_cdhash(hal / executable, BUNDLE_ID)
    plist = (hal / info_path).read_bytes()
    files = {executable: signature["sha256"], info_path: hashlib.sha256(plist).hexdigest()}
    info = plistlib.loads(plist)
    factories = info["CFPlugInFactories"]
    audio_factories = info["CFPlugInTypes"][AUDIO_SERVER_PLUGIN_TYPE]
    if (report.get("bundle") != BUNDLE_REL or report.get("target") != "macos27" or
            report.get("files") != files or signature["cdhash"] != report.get("cdhash") or
            info["CFBundleIdentifier"] != BUNDLE_ID or info["CFBundleExecutable"] != "OPD2404Audio" or
            info["CFBundleSupportedPlatforms"] != ["MacOSX"] or
            not any(factories.get(factory) == "ShengAudio_Create" for factory in audio_factories)):
        raise ValueError("The signed HAL or its CoreAudio bundle metadata differs from the receipt")

    helpers = ROOT / "sources/UniXNU/scripts"
    codec = runpy.run_path(str(helpers / "addon-add-dir.py"))
    entries = codec["read"](base_addon)
    names = {name for name, _, _ in entries}
    if len(names) != len(entries) or any(name.startswith(BUNDLE_REL + "/") for name in names):
        raise ValueError("The base addon has duplicate paths or already contains this HAL")
    entries.extend([(executable, 0o755, (hal / executable).read_bytes()), (info_path, 0o644, plist)])

    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as work:
        work = Path(work)
        addon = work / "addon.bin"
        trust = work / "owner-trust.bundle"
        codec["write"](addon, entries)
        if codec["read"](addon) != entries:
            raise ValueError("The combined addon differs from its inputs")
        subprocess.run([sys.executable, helpers / "trust-append-module.py", base_trust, trust,
                        signature["cdhash"]], check=True)
        modules = trust_modules(trust)
        version, _, count = struct.unpack_from("<I16sI", modules[-1])
        trusted_entry = bytes.fromhex(signature["cdhash"]) + b"\x02\x00\x00\x00"
        if modules[:-1] != trust_modules(base_trust) or (version, count, modules[-1][24:]) != (2, 1, trusted_entry):
            raise ValueError("The trust bundle does not preserve the base trust and add the HAL CDHash")

        for name, path in (("addon", addon), ("owner_trust", trust)):
            record = artifact_record(path)
            final = output / f"{path.stem}-{record['sha256']}{path.suffix}"
            path.replace(final)
            record["path"] = str(final)
            runtime[name] = record
        runtime["audio_hal"] = {"bundle": BUNDLE_REL, **signature, "files": files}
        runtime["hardware_tested"] = False
        receipt = work / "build.json"
        receipt.write_text(json.dumps(runtime, indent=2) + "\n")
        receipt.replace(output / receipt.name)
    print(f"{output / 'build.json'}: added {BUNDLE_REL}, CDHash {signature['cdhash']}")


if __name__ == "__main__":
    main()
