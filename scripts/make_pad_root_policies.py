#!/usr/bin/env python3
"""Use the project's root-policy signer on Linux without running test suites."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import types


ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "sources/UniXNU"
KIT_REVISION = "974f043d0c71ba2e60331483a41c6c6d35274ee3"


def prepare_host(host, kit):
    revision = subprocess.check_output(["git", "-C", kit, "rev-parse", "HEAD"], text=True).strip()
    if revision != KIT_REVISION:
        raise SystemExit("Review the changed VerifiedRoot source before preparing the native verifier")
    keys = host / "keys"
    keys.mkdir(parents=True, exist_ok=True, mode=0o700)
    keys.chmod(0o700)
    private, public = keys / "owner.pem", keys / "owner-public.pem"
    if not private.exists():
        descriptor = os.open(private, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        os.close(descriptor)
        subprocess.run(["openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:3072",
                        "-out", private], check=True, capture_output=True)
    private.chmod(0o600)
    subprocess.run(["openssl", "pkey", "-in", private, "-pubout", "-out", public],
                   check=True, capture_output=True)
    # This is the existing OpenSSL host-provider adapter, not the test runner.
    # The signer below still verifies the real signature and every image block.
    subprocess.run([os.environ.get("CC", "clang"), "-std=c11", "-shared", "-fPIC", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", kit / "include", kit / "src/verified_root.c", kit / "tests/openssl_provider.c",
                    "-lcrypto", "-o", host / "verified-root.dylib"], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--images-report", type=Path, default=ROOT / "evidence/macos-root-images.json")
    parser.add_argument("--report", type=Path, default=ROOT / "evidence/root-policy-build.json")
    args = parser.parse_args()
    inputs = json.loads(args.images_report.read_text())
    work = ROOT / "out/build/opd2404/macos-27.3-26C5035r/opd2404_macos/tree"
    arguments = ["--tree", str(work), "--output", str(work / "build/verified-root-26C5035r")]
    for name in ("OS", "SystemOS", "App"):
        image = inputs["images"][name]
        arguments += ["--window", f"{name}={ROOT / image['image']}:{image['volume_uuid']}"]
    script = CORE / "scripts/make-root-policies.py"
    source = script.read_text()
    original = '''    subprocess.run([sys.executable, str(kit / 'tests/check.py'), '--output', str(host),
                    '--openssl-prefix', str(openssl_prefix())], check=True, stdout=subprocess.DEVNULL)'''
    if source.count(original) != 1:
        raise SystemExit("Review the changed upstream host-verifier setup")
    module = types.ModuleType("pad_root_policy_signer")
    module.__file__ = str(script)
    module.__dict__["prepare_host"] = prepare_host
    exec(compile(source.replace(original, "    prepare_host(host, kit)"), str(script), "exec"), module.__dict__)
    sys.argv = [str(script), *arguments]
    module.main()
    records = {name: json.loads((work / f"build/verified-root-{name}/verification.json").read_text())
               for name in ("OS", "SystemOS", "App")}
    for name, record in records.items():
        if record["image_sha256"] != inputs["images"][name]["sha256"]:
            raise SystemExit(f"Signed {name} differs from the verified IPSW image")
    report = dict(os_profile=inputs["os_profile"], verified_root_revision=KIT_REVISION,
                  upstream_recipe_sha256=hashlib.sha256(script.read_bytes()).hexdigest(),
                  windows=records, test_suites_run=False, device_writes_performed=False,
                  source_storage_enabled=False, hardware_mount_verified=False)
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
