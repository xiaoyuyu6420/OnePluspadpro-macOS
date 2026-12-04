#!/usr/bin/env python3
"""Prepare the macOS profile trust bundle for native APFS boot on Linux."""
import argparse
import json
from pathlib import Path
import subprocess
import shutil
import sys
import tempfile


def build_profile_trust(tree, out, trust_modules, existing=None):
    out.mkdir(parents=True, exist_ok=True)
    trust = out / "profile-trust.bundle"
    with tempfile.TemporaryDirectory(dir=out) as directory:
        staged = Path(directory) / trust.name
        if existing:
            shutil.copyfile(existing, staged)
        else:
            subprocess.run([sys.executable, tree / "scripts/bundle-ipsw-trust.py", staged,
                            *trust_modules], check=True)
        staged.replace(trust)
    return trust


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--request", type=Path, required=True)
    request = json.loads(parser.parse_args().request.read_text())
    if request["target"] != "macos27" or request["build"] != "26C5035r" or request.get("gpu_addon_enabled"):
        raise SystemExit("This Linux recipe requires the selected macOS profile with GPU addon disabled")
    if any(request.get(name) for name in ("wifi_tool", "bluetooth_tool", "appsync", "audio_tool")):
        raise SystemExit("Integrate the selected peripheral's Linux runtime recipe before building it")
    if request.get("boot_shims"):
        raise SystemExit("Regenerate the request from the board's native APFS profile")
    tree, out = Path(request["tree"]), Path(request["output"])
    seed = Path(request["data_ramdisk"]) if request.get("data_ramdisk") else None
    if request.get("init_data") or (not request.get("direct_ufs") and (seed is None or not seed.is_file())):
        raise SystemExit("Pass the preserved prepared Data seed; this recipe does not regenerate installation state")
    if request.get("direct_ufs") and seed is not None:
        raise SystemExit("The direct UFS runtime uses the separate APFS partition")
    trust = build_profile_trust(tree, out, request.get("trust_modules", []), request.get("trust_cache"))
    result = dict(gpu_addon=None, trust_cache=str(trust))
    if seed is not None:
        result["data_ramdisk"] = str(seed)
    (out / "generated.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
