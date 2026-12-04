#!/usr/bin/env python3
"""Materialize this tablet's original firmware sections for the caihong build."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re


ROOT = Path(os.environ.get("UNIXNU_DEVICE", Path(__file__).resolve().parents[1])).resolve()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--uefi", required=True, type=Path)
    args = parser.parse_args()
    uefi = args.uefi.resolve()
    sections = ROOT / ".cache/firmware/sections"
    document = json.loads((sections / "index.json").read_text())
    origin = json.loads((ROOT / "evidence/stock-firmware.json").read_text())
    if document["stock_image_sha256"] != origin["sha256"]:
        raise SystemExit("Firmware sections do not match the recorded tablet image")
    platform = ROOT / "firmware/Platforms/OnePlus/caihongPkg"
    required = set()
    for path in (platform / "Include").glob("*.inc"):
        for line in path.read_text().splitlines():
            if line.lstrip().startswith("#"):
                continue
            match = re.search(r"Binaries/caihong/([^\s]+)", line)
            if match:
                required.add(match[1])
    modules, raw = {}, {}
    for entry in document["modules"]:
        if entry["module_path"]:
            modules.setdefault(entry["module_path"], []).append(entry)
        if entry["ui"]:
            raw.setdefault(entry["ui"], []).append(entry)
    destination = ROOT / ".cache/firmware/Binaries/caihong"
    records = []

    def copy(section, target):
        source = (sections / section["file"]).resolve()
        if not source.is_relative_to(sections.resolve()):
            raise SystemExit("Firmware section escaped extraction directory")
        data = source.read_bytes()
        if hashlib.sha256(data).hexdigest() != section["sha256"]:
            raise SystemExit(f"Firmware section digest differs: {source}")
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        records.append({"path": str(target.relative_to(ROOT)), "sha256": section["sha256"], "bytes": len(data)})

    for reference in sorted(required):
        target = destination / reference
        if reference.startswith("RawFiles/"):
            candidates = raw.get(Path(reference).name, [])
            payloads = [(entry, part) for entry in candidates for part in entry["sections"] if part["type"] == "RAW"]
            if not payloads or len({part["sha256"] for _, part in payloads}) != 1:
                raise SystemExit(f"Missing or ambiguous original raw firmware: {reference}")
            copy(payloads[0][1], target)
        else:
            candidates = modules.get(reference, [])
            identities = {(entry["guid"], tuple((part["type"], part["sha256"]) for part in entry["sections"]))
                          for entry in candidates}
            if len(identities) != 1:
                raise SystemExit(f"Missing or ambiguous original firmware module: {reference}")
            entry = candidates[0]
            manifest = (sections / entry["directory"] / "module.inf").read_text()
            for section in entry["sections"]:
                if section["type"] != "UI":
                    filename = Path(section["file"]).name
                    module_filename = f"{target.stem}-{filename}"
                    # Several modules share a directory. Keep each INF bound
                    # to its own original sections even when their names match.
                    original = f'|{filename}|*'
                    if manifest.count(original) != 1:
                        raise SystemExit(f"Unexpected INF section reference: {reference} / {filename}")
                    manifest = manifest.replace(original, f'|{module_filename}|*', 1)
                    copy(section, target.parent / module_filename)
            target.write_text(manifest)
    binaries = uefi / "Binaries"
    binaries.mkdir(exist_ok=True)
    link = binaries / "caihong"
    if link.is_symlink():
        if link.resolve() != destination.resolve():
            raise SystemExit("caihong firmware link identifies a different source")
    elif link.exists():
        raise SystemExit("Refusing to replace an existing caihong firmware directory")
    else:
        link.symlink_to(destination.resolve(), target_is_directory=True)
    report = {"device": "OPD2404", "image_sha256": origin["sha256"],
              "firmware_build": document["firmware_build"], "references": len(required),
              "parser_revision": "fc2e9e3a1877cdcc7fe48d10a72a1a5845ce0850", "files": records}
    (ROOT / "evidence/firmware-inputs.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"Imported {len(required)} stock firmware references; original payload bytes preserved.")


if __name__ == "__main__":
    main()
