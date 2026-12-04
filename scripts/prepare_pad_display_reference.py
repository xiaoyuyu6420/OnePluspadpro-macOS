#!/usr/bin/env python3
"""Fetch and qualify the same-release concrete original display ABI reference."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "sources/UniXNU/scripts"))
sys.path.insert(0, str(ROOT / "sources/UniXNU/kits/XnuPrelink"))
from unixnu import cli, ipsw
from unixnu.config import Context
from kc_image import Image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--report", type=Path, default=ROOT / "evidence/display-oracle-source.json")
    args = parser.parse_args()
    options = cli.parser().parse_args(["ipsw", "info", "-D", str(ROOT), "--os", "macos-27"])
    ctx = Context(options)
    source = ipsw.Ipsw(ctx)
    source.identity = next(item for item in source.manifest["BuildIdentities"]
                           if item["Info"]["DeviceClass"] == "vma2macosap" and
                           item["Info"].get("RestoreBehavior") == "Erase")
    source.cache /= "oracle-vma2"
    packed = source.extract("KernelCache")
    encoded = packed.read_bytes()
    digest = source.identity["Manifest"]["KernelCache"]["Digest"]
    if hashlib.sha384(encoded).digest() != digest:
        raise SystemExit("Concrete reference differs from the original BuildManifest digest")
    payload, raw = source.cache / "payload.lzfse", source.cache / "kernelcache.fat"
    payload.write_bytes(ipsw.im4p_payload(encoded))
    subprocess.run([ROOT / ".cache/pad-toolchain/bin/lzfse", "-decode", "-i", payload, "-o", raw], check=True)
    data = raw.read_bytes()
    if data[:4] == b"\xca\xfe\xba\xbe":
        slices = [struct.unpack_from(">5I", data, 8 + 20 * index)
                  for index in range(struct.unpack_from(">I", data, 4)[0])]
        arm64e = [value for value in slices if value[0] == 0x100000C and value[1] & 255 == 2]
        if len(arm64e) != 1:
            raise SystemExit("Need exactly one arm64e reference slice")
        _, _, offset, size, _ = arm64e[0]
        data = data[offset:offset + size]
    path = source.cache / "kernelcache.decompressed"
    path.write_bytes(data)
    payload.unlink()
    raw.unlink()
    oracle = Image(data)
    fixups = oracle.fixups()
    entry = Image(data, oracle.entries["com.apple.driver.AppleParavirtGPUIOGPUFamily"][1])
    table = next(address for address, names in entry.symbols().items()
                 if "__ZTV20AppleParavirtDisplay" in names) + 16
    family = Image(data, oracle.entries["com.apple.iokit.IOMobileGraphicsFamily"][1])
    family_table = next(address for address, names in family.symbols().items()
                        if "__ZTV25IOMobileFramebufferLegacy" in names) + 16
    target = Image((ROOT / "out/build/ipsw/26C5035r/kernelcache.decompressed").read_bytes())
    target_fixups = target.fixups()
    abi = json.loads((ROOT / "scripts/legacy-display-26C5035r.json").read_text())
    base = int(abi["vtable"], 16)
    if any(fixups[family_table + index * 8][1:] != target_fixups[base + index * 8][1:]
           for index in range(len(abi["slots"]))):
        raise SystemExit("Original abstract display family schemas differ between these collections")
    overrides = {}
    for index in (318, 320, 361, 362):
        value = fixups[table + index * 8]
        if value[1:] != (1, 0, int(abi["slots"][index][1], 16), 1):
            raise SystemExit("Concrete original display has another abstract-method schema")
        overrides[str(index)] = dict(target=hex(value[0]), diversity=value[3], auth=1, key=0, address_diversity=1)
    record = dict(parent_ipsw=source.spec, build="26C5035r", device_class="vma2macosap",
                  member=source.member("KernelCache"), component_digest_hex=digest.hex(),
                  packed_sha256=hashlib.sha256(encoded).hexdigest(), decompressed_sha256=hashlib.sha256(data).hexdigest(),
                  decompressed_path=str(path.relative_to(ROOT)), oracle_class="AppleParavirtDisplay",
                  original_family_schemas_match=True, pure_slot_overrides=overrides,
                  manifest_digest_verified=True, manifest_digest_scope="packed IM4P",
                  reference_only=True, physical_vm_declared=False)
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(record, indent=2) + "\n")
    print("Qualified the original concrete display API without changing the physical platform identity")


if __name__ == "__main__":
    main()
