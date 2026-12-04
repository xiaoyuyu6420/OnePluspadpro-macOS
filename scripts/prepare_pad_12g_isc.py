"""Inspect a separately provisioned iSC disk for the 12 GB OPD2404.

This host-only tool reads the source disk. Its optional output describes the
disk to the board driver. It does not format volumes or install the disk.
"""

import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import struct
from uuid import UUID

from prepare_pad_ufs_gpt import ROOT
from gpt import GPT, read_gpt, require
from pad_isc_volumes import inspect_container


SERIAL = "!!!!!!!!"
STORE = ROOT / "out/caihong-12g/storage"
ISC = UUID("69646961-6700-11aa-aa11-00306543ecac")
ROLES = {0x100: "xart", 0x10: "preboot", 0x140: "hardware"}


def load_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def tail_geometry():
    plan = load_json(STORE / "plan-100g/plan.json")
    layout = load_json(STORE / "installed-layout.json")
    seed = load_json(STORE / "seed-install.json")
    root = load_json(ROOT / "out/caihong-12g/root-image-build.json")
    binding = load_json(ROOT / "device.json")
    require(all(s == SERIAL for s in (binding["adb_serial"], binding["fastboot_serial"],
            layout["serial"], seed["serial"], root["adb_serial"], plan["identity"]["hardware_serial"])),
            "storage inputs belong to a different device")
    require(layout["verified_against_device"] and layout["gpt_sha256"] == seed["gpt_sha256"],
            "missing matching installed GPT receipts")
    sector = plan["identity"]["sector"]
    require(sector == 4096, "unexpected UFS logical sector size")
    copies = []
    for side in ("primary", "backup"):
        data = (STORE / "plan-100g" / f"gpt-{side}.after").read_bytes()
        require(hashlib.sha256(data).hexdigest() == layout["gpt_sha256"][side],
                "saved GPT differs from the physical readback")
        copies.append(data)
    gpt = GPT(*copies, sector, plan["identity"]["total_bytes"] // sector)
    part, = [p for p in gpt.entries if p["index"] == 16 and p["name"] == "unixnu-root"]
    installed = seed["images"]["unixnu-root"]
    size = root["image_bytes"]
    require(installed["readback_verified"] and installed["target"] == "/dev/block/sda16"
            and size == installed["bytes"] and size % sector == 0
            and installed["sha256"] == root["image_sha256"]
            and (root["first_lba"], root["last_lba"]) == (part["start"], part["end"])
            and all(0 <= e["offset"] < e["offset"] + e["size"] <= size
                    for e in root["windows"] + root["objects"]),
            "root image receipt or installed range differs")
    first = part["start"] + size // sector
    require(first < part["end"], "no tail available for an auxiliary disk")
    return first, part["end"], sector


def region_hash(stream, offset, size):
    stream.seek(offset)
    digest = hashlib.sha256()
    while size:
        data = stream.read(min(size, 1 << 20))
        require(data, "short read while hashing the disk")
        digest.update(data)
        size -= len(data)
    return digest.digest()


def diskutil_roles(raw, container):
    """Cross-check a source-system diskutil apfs list -plist observation."""
    report = plistlib.loads(raw)
    matches = [c for c in report["Containers"] if UUID(c["APFSContainerUUID"]) == UUID(container["uuid"])]
    require(len(matches) == 1, "container missing or duplicated in the source role record")
    volumes = matches[0]["Volumes"]
    require(len(volumes) == len(container["volumes"]), "volume count differs from the source observation")
    by_id = {UUID(v["APFSVolumeUUID"]): v for v in volumes}
    require(len(by_id) == len(volumes), "duplicate volume UUID in the source observation")
    for v in container["volumes"]:
        original = by_id.get(UUID(v["uuid"]))
        require(original is not None, "on-disk volume UUID differs from the source observation")
        role = ROLES.get(v["role"])
        if role:
            require([r.casefold() for r in original["Roles"]] == [role],
                    "source and on-disk APFS roles differ")


def inspect_disk(stream, size):
    first, marker, sector = tail_geometry()
    require(0 < size <= (marker - first) * sector and size % sector == 0,
            "disk exceeds the available root tail or overlaps the descriptor")
    stream.seek(0)
    first_sectors = stream.read(8192)
    sizes = [n for n in (512, 4096) if first_sectors[n:n+8] == b"EFI PART"]
    require(len(sizes) == 1, "expected a whole disk with one unambiguous GPT sector size")
    logical = sizes[0]

    def read(lba, count):
        stream.seek(lba * logical)
        return stream.read(count * logical)

    gpt = read_gpt(read, logical, size // logical)
    require(gpt.h["count"] <= 128 and len(gpt.entries) == 1,
            "expected a single iBoot System Container partition in a board-supported GPT")
    part, = gpt.entries
    entry = (part["index"] - 1) * 128
    require(gpt.table[entry:entry + 16] == ISC.bytes_le, "partition type is not Apple_APFS_ISC")
    start = part["start"] * logical
    end = (part["end"] + 1) * logical
    require(0 < start <= 4 << 20 and 0 < size - end <= 4 << 20
            and start % sector == end % sector == 0, "unsupported iSC partition layout")
    stream.seek(start + 40)
    require(int.from_bytes(stream.read(8), "little") * sector == end - start,
            "APFS block count does not fill the iSC partition")
    container = inspect_container(stream, start, end - start)
    found = [v["role"] for v in container["volumes"]]
    require(all(found.count(role) == 1 for role in ROLES), "missing or duplicated required APFS volume role")
    return (first, marker, logical, start, end), container


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("disk", type=Path, nargs="?", help="whole GPT image of the provisioned auxiliary disk")
    parser.add_argument("--source", type=Path, help="external device-specific provisioning receipt")
    parser.add_argument("--roles", type=Path, help="diskutil apfs list -plist from the source system")
    parser.add_argument("--manifest", type=Path, help="new local descriptor file")
    opts = parser.parse_args()
    inputs = (opts.source, opts.roles, opts.manifest)
    if any(inputs) and (not all(inputs) or not opts.disk):
        parser.error("descriptor generation requires a disk, --source, --roles and --manifest")
    if not opts.disk:
        first, marker, sector = tail_geometry()
        print(json.dumps(dict(serial=SERIAL, first_lba=first, descriptor_lba=marker,
                              max_disk_bytes=(marker - first) * sector), indent=2))
        return
    with opts.disk.open("rb") as stream:
        size = stream.seek(0, 2)
        (first, marker, logical, start, end), container = inspect_disk(stream, size)
        print(json.dumps(dict(disk_bytes=size, first_lba=first, descriptor_lba=marker,
                              partition_offset=start, partition_bytes=end-start, container=container), indent=2))
        if not opts.manifest:
            return
        role_record = opts.roles.read_bytes()
        diskutil_roles(role_record, container)
        source_raw = opts.source.read_bytes()
        source = json.loads(source_raw)
        seed = region_hash(stream, 0, size)
        observed = hashlib.sha256(role_record).digest()
        require(source["serial"] == SERIAL and UUID(source["container_uuid"]) == UUID(container["uuid"])
                and source["image_sha256"] == seed.hex() and source["role_record_sha256"] == observed.hex(),
                "disk or source observation does not match the separate provisioning receipt")
        head = region_hash(stream, 0, start)
        tail = region_hash(stream, end, size-end)
        descriptor = bytearray(4096)
        struct.pack_into("<8sIIQQQQ8s16s32s32s32s32s32s", descriptor, 0, b"OPDISC01", 1, logical,
                         first, size, start, end-start, SERIAL.encode("ascii"), UUID(container["uuid"]).bytes,
                         seed, head, tail, hashlib.sha256(source_raw).digest(), observed)
        with opts.manifest.open("xb") as out:
            out.write(descriptor)
        print(f"Descriptor SHA-256 {hashlib.sha256(descriptor).hexdigest()}")


if __name__ == "__main__":
    main()
