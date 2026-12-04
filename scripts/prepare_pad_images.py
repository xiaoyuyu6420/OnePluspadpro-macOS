#!/usr/bin/env python3
"""Prepare unchanged profile root images on Linux, pinned by plaintext SHA-256."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "sources/UniXNU/scripts"))
from unixnu import cli, ipsw
from unixnu.config import Context

IMAGES = {"OS": ("OS", "os"), "SystemOS": ("Cryptex1,SystemOS", "systemos"),
          "App": ("Cryptex1,AppOS", "app")}


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--report", type=Path, default=ROOT / "evidence/macos-root-images.json")
    parser.add_argument("images", nargs="*", choices=IMAGES, default=list(IMAGES))
    args = parser.parse_args()
    options = cli.parser().parse_args(["ipsw", "fetch", "-D", str(ROOT), "--os", "macos-27"])
    ctx = Context(options)
    source = ipsw.Ipsw(ctx)
    tool = ROOT / ".cache/runtime-tools/ipsw"
    tool_record = json.loads((ROOT / "evidence/linux-image-tools.json").read_text())
    if sha(tool) != tool_record["binary_sha256"]:
        raise SystemExit("Linux AEA executable differs from its recorded release input")
    records = {}
    for name in args.images:
        component, key = IMAGES[name]
        expected = ctx.board["root"][key + "_image_sha256"]
        original = source.extract(component)
        if original.suffix == ".aea":
            plain = original.with_suffix("")
            captured = ROOT / ".cache/runtime-images" / name.lower() / plain.name
            if not plain.exists() and captured.is_file() and sha(captured) == expected:
                captured.replace(plain)
            if not plain.exists():
                with tempfile.TemporaryDirectory(dir=source.cache, prefix=".decrypt-") as directory:
                    work = Path(directory)
                    log = work / "decrypt.log"
                    with open(log, "x", opener=lambda p, flags: os.open(p, flags, 0o600)) as output:
                        subprocess.run([tool, "fw", "aea", original, "--output", work], check=True,
                                       stdout=output, stderr=subprocess.STDOUT)
                    candidate = work / plain.name
                    if not candidate.is_file() or sha(candidate) != expected:
                        raise SystemExit(f"{name}: decrypted image differs from the profile's plaintext SHA-256")
                    candidate.replace(plain)
            if sha(plain) != expected:
                raise SystemExit(f"{plain}: existing plaintext does not match the selected profile")
            provenance = json.loads(original.with_suffix(original.suffix + ".json").read_text())
            plain.with_suffix(plain.suffix + ".json").write_text(json.dumps(dict(
                member=provenance["member"], aea_sha256=provenance["sha256"],
                sha256=expected, size=plain.stat().st_size,
                decrypt_tool_version=tool_record["version"]), indent=2) + "\n")
        else:
            plain = original
            if sha(plain) != expected:
                raise SystemExit(f"{name}: original image differs from the selected profile")
        with plain.open("rb") as stream:
            header = stream.read(4096)
        if header[32:36] != b"NXSB":
            raise SystemExit(f"{name}: expected the profile's raw APFS container")
        records[name] = dict(component=component, image=str(plain.relative_to(ROOT)),
                             image_bytes=plain.stat().st_size, sha256=expected,
                             volume_uuid=ctx.board["root"][key + "_volume_uuid"],
                             content_modified=False, hardware_mount_verified=False)
        print(f"{name}: original APFS image matches profile SHA-256", flush=True)
    report = args.report
    report.parent.mkdir(parents=True, exist_ok=True)
    previous = json.loads(report.read_text()) if report.exists() else {}
    previous.update(os_profile="macos-27.3-26C5035r", images={**previous.get("images", {}), **records},
                    device_writes_performed=False, desktop_verified=False)
    report.write_text(json.dumps(previous, indent=2) + "\n")


if __name__ == "__main__":
    main()
