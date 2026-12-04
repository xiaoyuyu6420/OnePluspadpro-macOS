"""Build the 256 GB tablet's candidate GPT from its two saved copies, on the host."""
import hashlib
import json
from pathlib import Path
import struct
from uuid import UUID, uuid5
import zlib

from capture_pad_12g import ROOT, check_userdata_size
from gpt import GPT, require


PARTITIONS = (
    ("unixnu-boot", 1, "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"),
    ("unixnu-root", 17, "0fc63daf-8483-4772-8e79-3d69d8477de4"),
    ("unixnu-data", 82, "7c3457ef-0000-11aa-aa11-00306543ecac"),
)


def plan():
    binding = json.loads((ROOT / "device.json").read_text())
    local = json.loads((ROOT / "evidence/caihong-12g-layout.json").read_text())
    require(binding["adb_serial"] == local["serial"] == binding["fastboot_serial"]
            and local["serial"] not in binding["excluded_serials"], "local tablet binding differs")
    source = ROOT / "private/caihong-12g"
    before = {}
    for side in ("primary", "backup"):
        region = (source / f"gpt-{side}.bin").read_bytes()
        require(hashlib.sha256(region).hexdigest() == local[f"gpt_{side}_sha256"],
                f"saved {side} GPT differs from the local capture")
        before[side] = region
    sector = local["logical_sector_bytes"]
    total = local["disk_bytes"] // sector
    old = GPT(before["primary"], before["backup"], sector, total)
    check_userdata_size(old)
    require(sector == 4096 and old.h["count"] >= 17 and
            all(p["index"] < 15 for p in old.entries), "unexpected original OPD2404 GPT")
    primary, backup, layout = old.split(100 << 30, 14)
    require(layout["unixnu_index"] == 15, "installation requires unused GPT entries 15 through 17")
    after = {"primary": bytearray(primary), "backup": bytearray(backup)}
    table = bytearray(primary[2 * sector:2 * sector + len(old.table)])
    first = layout["unixnu_start"]
    disk_guid = UUID(bytes_le=old.h["guid"])
    for index, (name, size_gib, type_guid) in enumerate(PARTITIONS, 15):
        last = first + (size_gib << 30) // sector - 1
        guid = uuid5(disk_guid, name)
        struct.pack_into("<16s16sQQQ72s", table, (index - 1) * 128, UUID(type_guid).bytes_le,
                         guid.bytes_le, first, last, 0, name.encode("utf-16-le"))
        first = last + 1
    require(first == layout["unixnu_end"] + 1, "partitions do not fill the selected 100 GiB")
    for side, header, entries in (("primary", sector, 2 * sector), ("backup", len(backup) - sector, 0)):
        region = after[side]
        region[entries:entries + len(table)] = table
        struct.pack_into("<I", region, header + 88, zlib.crc32(table))
        struct.pack_into("<I", region, header + 16, 0)
        struct.pack_into("<I", region, header + 16, zlib.crc32(region[header:header + 92]))
    checked = GPT(bytes(after["primary"]), bytes(after["backup"]), sector, total)
    require(checked.entries[:13] == old.entries[:13] and
            checked.entries[13] == dict(old.entries[13], end=layout["userdata_end"]) and
            checked.h["guid"] == old.h["guid"], "unexpected Android partition or disk identity change")
    report = dict(serial=local["serial"], disk_bytes=local["disk_bytes"], sector_bytes=sector,
                  layout=layout, partitions=checked.entries[14:], filesystem_shrink_verified=False,
                  device_writes_performed=False, sha256={})
    output = ROOT / "out/caihong-12g/storage"
    output.mkdir(parents=True, exist_ok=True)
    for version, regions in (("before", before), ("after", after)):
        for side, contents in regions.items():
            name = f"gpt-{side}.{version}"
            (output / name).write_bytes(contents)
            report["sha256"][name] = hashlib.sha256(contents).hexdigest()
    path = output / "gpt-layout.json"
    path.write_text(json.dumps(report, indent=2) + "\n")
    return path


if __name__ == "__main__":
    print(plan())
