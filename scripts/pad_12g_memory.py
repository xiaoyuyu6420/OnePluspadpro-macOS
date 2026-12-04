"""Validate the 12 GB target's live FDT before reusing the board's static RAM map."""

import json
from pathlib import Path
import struct

from compose_pad_dtb import fdt_nodes


ROOT = Path(__file__).resolve().parents[1]
LIVE_FDT = ROOT / "private/caihong-12g/stock-fdt.dtb"
HANDOFF_BASE = 0x980000000


def cells(raw):
    return [cell for cell, in struct.iter_unpack(">I", raw)]


def check_layout(data, reference):
    nodes = fdt_nodes(data)
    reserved_offset = struct.unpack_from(">I", data, 16)[0]
    if struct.unpack_from(">QQ", data, reserved_offset) != (0, 0):
        raise ValueError("Inspect additional FDT header reservations before using the static map")
    for node in ("/", "/reserved-memory"):
        if any(cells(nodes[node][key]) != [2] for key in ("#address-cells", "#size-cells")):
            raise ValueError(f"Unexpected cell geometry at {node}")
    banks = []
    for props in nodes.values():
        if props.get("device_type") == b"memory\0":
            banks.extend(struct.iter_unpack(">QQ", props["reg"]))
    # The bootloader emits a zero-length placeholder on this SKU.
    banks = [(base, size) for base, size in banks if size]
    local = json.loads((ROOT / "evidence/caihong-12g-layout.json").read_text())
    expected = [(int(row["base"], 0), int(row["size"], 0)) for row in local["memory_banks"]]
    if sorted(banks) != sorted(expected):
        raise ValueError("Live memory banks differ from the captured 12 GB layout")

    reserved = {path.split("/")[-1]: props for path, props in nodes.items()
                if path.startswith("/reserved-memory/") and path.count("/") == 2}
    if set(reserved) != {row["name"] for row in reference["reserved_memory"]}:
        raise ValueError("Reserved-memory nodes differ from the reference board")
    for row in reference["reserved_memory"]:
        props = reserved[row["name"]]
        status = props.get("status", b"").rstrip(b"\0").decode().split()
        if (cells(props.get("reg", b"")) != row["reg"] or cells(props.get("size", b"")) != row["size"]
                or ("no-map" in props) != row["no_map"] or status != row["status"]):
            raise ValueError(f"Review changed reservation: {row['name']}")
    cpu_ids = sorted(cells(props["reg"]) for props in nodes.values() if props.get("device_type") == b"cpu\0")
    if cpu_ids != sorted(cpu["reg"] for cpu in reference["cpus"]):
        raise ValueError("CPU register identities differ from the board configuration")
    return sorted(banks), len(cpu_ids)


def verified_memory_and_cpu_count():
    if not LIVE_FDT.is_file():
        raise SystemExit(f"12 GB memory verification requires the running tablet's FDT: {LIVE_FDT}")
    reference = json.loads((ROOT / "evidence/hardware.json").read_text())
    return check_layout(LIVE_FDT.read_bytes(), reference)


if __name__ == "__main__":
    banks, _ = verified_memory_and_cpu_count()
    for base, size in banks:
        print(f"{base:#013x} .. {base + size:#013x} (exclusive)")
