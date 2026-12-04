#!/usr/bin/env python3
"""Inject the bound OPD2404 hardware serial into the ADT root node.

AppleARMPlatform / macOS 27.3 reads root-node ``serial-number`` as a
NUL-terminated ASCII C-string and publishes it as IOPlatformSerialNumber.
We derive that string strictly from the bound tablet's genuine hardware serial
in device.json ("OPD" + uppercase 8-char adb_serial -> "OPD????????"), never
fabricating an Apple factory serial.
"""
import json
import re
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def bound_board_serial(device_path=ROOT / "device.json"):
    info = json.loads(Path(device_path).read_bytes())
    raw = str(info["adb_serial"]).strip().upper()
    if not re.fullmatch(r"[0-9A-F]{8}", raw):
        raise ValueError(f"Unexpected bound hardware serial {raw!r}")
    return f"OPD{raw}"


def encode_iodt_serial_number(serial):
    if not re.fullmatch(r"[0-9A-Z]{8,16}", serial):
        raise ValueError(f"Unexpected board serial format {serial!r}")
    return serial.encode("ascii") + b"\x00"


def _walk_adt(data, start, path=(), nodes=None):
    count, children = struct.unpack_from("<II", data, start)
    pos = start + 8
    properties = {}
    for _ in range(count):
        key, length = struct.unpack_from("<32sI", data, pos)
        length &= 0x7FFFFFFF
        pos += 36
        if pos + length > len(data):
            raise ValueError("Truncated board ADT")
        properties[key.rstrip(b"\0").decode()] = (pos, length)
        pos += (length + 3) & ~3
    props_end = pos
    name_prop = properties.get("name")
    name = bytes(data[name_prop[0]:name_prop[0] + name_prop[1]]).rstrip(b"\0").decode() if name_prop else ""
    cur_path = (*path, name) if path or name != "device-tree" else ()
    for _ in range(children):
        pos = _walk_adt(data, pos, cur_path, nodes)[0]
    if nodes is not None and len(cur_path) <= 2:
        nodes[cur_path] = (start, count, props_end, properties)
    return pos, count, props_end, properties


def encode_empty_syscfg_v2():
    """Return a minimal valid 24-byte Apple SysCfg v2 header with zero entries.

    libMobileGestalt's copyDiagnosticDataSysCfg() reads IODeviceTree:/chosen
    property ``syscfg-v2-data`` first; when absent on non-VMM hardware, it
    synchronously blocks the caller's thread for 5 seconds waiting for an
    ``AppleDiagnosticDataAccessReadOnly`` IOKit service that does not exist on
    OPD2404. Providing a valid empty header (magic ``'SCfg'`` = 0x53436667,
    size 24, version 0x00020000, entry_count 0) preserves identical empty
    SysCfg semantics without fabricating Apple factory records and eliminates
    the 5-second main-thread stall on every app and Settings extension launch.
    """
    return struct.pack("<6I", 0x53436667, 24, 24, 0x00020000, 0, 0)


def add_board_syscfg_v2(data):
    """Ensure /chosen publishes a valid empty syscfg-v2-data header."""
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    blob = encode_empty_syscfg_v2()
    nodes = {}
    end = _walk_adt(data, 0, (), nodes)[0]
    if end != len(data):
        raise ValueError("Unexpected ADT length before syscfg-v2-data insertion")
    chosen = nodes.get(("chosen",))
    if chosen is None:
        raise ValueError("Missing /chosen node in board ADT")
    start, count, props_end, properties = chosen
    if "syscfg-v2-data" in properties:
        off, length = properties["syscfg-v2-data"]
        if bytes(data[off:off + length]) != blob:
            raise ValueError("Existing ADT syscfg-v2-data differs from expected empty header")
        return blob
    packed = struct.pack("<32sI", b"syscfg-v2-data", len(blob)) + blob + bytes(-len(blob) % 4)
    struct.pack_into("<I", data, start, count + 1)
    data[props_end:props_end] = packed
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError("Corrupted ADT after syscfg-v2-data insertion")
    return blob


def encode_iodt_soc_name(soc_name):
    if not soc_name or not all(32 <= ord(ch) < 127 for ch in soc_name) or len(soc_name) > 63:
        raise ValueError(f"Unexpected board SoC name {soc_name!r}")
    return soc_name.encode("ascii") + b"\x00"


def add_board_soc_name(data, *, soc_name="Qualcomm Snapdragon 8 Gen 3"):
    """Ensure /product publishes the genuine OPD2404 SM8650 SoC name.

    XNU bsd/dev/arm64/sysctl.c:sysctl_load_brand_string() reads
    IODeviceTree:/product property ``product-soc-name`` into
    ``machdep.cpu.brand_string``, which AppleSystemInfo / About This Mac /
    SPHardwareDataType report as the hardware Chip name instead of "Unknown".
    """
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    blob = encode_iodt_soc_name(soc_name)
    nodes = {}
    end = _walk_adt(data, 0, (), nodes)[0]
    if end != len(data):
        raise ValueError("Unexpected ADT length before product-soc-name insertion")
    product = nodes.get(("product",))
    if product is None:
        raise ValueError("Missing /product node in board ADT")
    start, count, props_end, properties = product
    if "product-soc-name" in properties:
        off, length = properties["product-soc-name"]
        if bytes(data[off:off + length]) != blob:
            raise ValueError("Existing ADT product-soc-name differs from board SoC name")
        return soc_name
    packed = struct.pack("<32sI", b"product-soc-name", len(blob)) + blob + bytes(-len(blob) % 4)
    struct.pack_into("<I", data, start, count + 1)
    data[props_end:props_end] = packed
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError("Corrupted ADT after product-soc-name insertion")
    return soc_name


def add_board_serial_number(data, *, serial=None):
    """Ensure the ADT root node publishes the bound OPD2404 serial-number."""
    if not isinstance(data, bytearray):
        raise TypeError("Expected mutable bytearray ADT")
    serial = bound_board_serial() if serial is None else serial
    blob = encode_iodt_serial_number(serial)
    end, count, props_end, properties = _walk_adt(data, 0)
    if end != len(data):
        raise ValueError("Unexpected ADT length before serial-number insertion")
    if "serial-number" in properties:
        off, length = properties["serial-number"]
        if bytes(data[off:off + length]) != blob:
            raise ValueError("Existing ADT serial-number differs from bound board serial")
        return serial
    packed = struct.pack("<32sI", b"serial-number", len(blob)) + blob + bytes(-len(blob) % 4)
    struct.pack_into("<I", data, 0, count + 1)
    data[props_end:props_end] = packed
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError("Corrupted ADT after serial-number insertion")
    return serial
