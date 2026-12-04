#!/usr/bin/env python3
"""Compile the portable WCN7850 stack and macOS serial front end for OPD2404."""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile
import urllib.request


ROOT = Path(__file__).resolve().parents[1]
SHENG = ROOT / "sources/UniXNU-sheng"
COMPONENT = SHENG / "drivers/QcaBluetooth"
ADDRESS_FILE = ROOT / "private/opd2404-bluetooth-address.bin"
ADDRESS_FIELD = re.compile(r"(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}")
FIRMWARE_PROPERTIES = {
    "hmtbtfw20.tlv": ("opd2404-bt-rampatch", 1),
    "hmtnv20.bin": ("opd2404-bt-nvm", 2),
}


def capture_address():
    serial = json.loads((ROOT / "device.json").read_bytes())["adb_serial"]
    if serial not in ("????????", "!!!!!!!!"):
        raise ValueError("Bluetooth capture requires the bound OPD2404")

    def query(command):
        return subprocess.check_output(["adb", "-s", serial, "shell", "su -c '" + command + "'"],
                                       text=True, timeout=15).strip()

    settings = query("settings get secure bluetooth_address")
    vendor = query("getprop persist.vendor.service.bdroid.bdaddr")
    adapter = query(r'sed -n "/^\[Adapter\]/,/^\[/ { /^Address[[:space:]]*=/p; }" /data/misc/bluedroid/bt_config.conf')
    field = re.fullmatch(r"Address\s*=\s*(" + ADDRESS_FIELD.pattern + r")", adapter)
    if not (ADDRESS_FIELD.fullmatch(settings) and ADDRESS_FIELD.fullmatch(vendor) and field):
        raise ValueError("Android did not report all three local adapter address fields")
    address = bytes.fromhex(settings.replace(":", ""))
    if (address == bytes(6) or address[0] & 3 or field[1].upper() != settings.upper()
            or bytes.fromhex(vendor.replace(":", ""))[::-1] != address):
        raise ValueError("The Android adapter records and vendor identity disagree")
    if ADDRESS_FILE.exists() and ADDRESS_FILE.read_bytes() != address:
        raise ValueError("Saved OPD2404 Bluetooth identity differs from the device")
    ADDRESS_FILE.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=ADDRESS_FILE.parent, delete=False) as f:
        f.write(address)
    os.replace(f.name, ADDRESS_FILE)
    print("Captured the bound controller address, SHA-256", hashlib.sha256(address).hexdigest())


def bluetooth_evidence():
    """Return the bound tablet's Bluetooth records (device overrides the reference capture)."""
    serial = json.loads((ROOT / "device.json").read_bytes())["adb_serial"]
    name = ("evidence/opd2404-bluetooth-inputs-!!!!!!!!.json" if serial == "!!!!!!!!"
            else "evidence/opd2404-bluetooth-inputs.json")
    return json.loads((ROOT / name).read_bytes())


def stock_address():
    address = ADDRESS_FILE.read_bytes()
    evidence = bluetooth_evidence()
    if len(address) != 6 or hashlib.sha256(address).hexdigest() != evidence["android"]["public_address"]["sha256"]:
        raise ValueError("Local Bluetooth identity differs from the board capture")
    return address


def validate_firmware(name, blob, expected):
    """Verify the pinned digest and the outer Qualcomm TLV envelope."""
    _, kind = FIRMWARE_PROPERTIES[name]
    header = int.from_bytes(blob[:4], "little")
    if len(blob) < 4 or (header & 0xff) != kind or (header >> 8) != len(blob) - 4:
        raise ValueError(f"Invalid Bluetooth TLV envelope: {name}")
    if len(blob) != expected["bytes"] or hashlib.sha256(blob).hexdigest() != expected["sha256"]:
        raise ValueError(f"The stock Bluetooth firmware changed: {name}")


def capture_firmware():
    """Read the bound Android firmware with a byte-safe, independently hashed transfer."""
    serial = json.loads((ROOT / "device.json").read_bytes())["adb_serial"]
    evidence = bluetooth_evidence()
    if serial not in ("????????", "!!!!!!!!") or evidence.get("serial", serial) != serial:
        raise ValueError("Bluetooth capture requires the bound OPD2404")

    def query(command):
        checked = (
            'set -eu; [ "$(getprop ro.boot.serialno)" = ' + shlex.quote(serial) +
            ' ]; [ "$(getprop ro.product.model)" = OPD2404 ]; '
            '[ "$(getprop sys.boot_completed)" = 1 ]; ' + command
        )
        return subprocess.check_output(["adb", "-s", serial, "shell", "-T", shlex.join(["su", "-c", checked])],
                                       timeout=30)

    captures = []
    for name in FIRMWARE_PROPERTIES:
        expected = evidence["android"]["selected_firmware"][name]
        stock = shlex.quote(expected["stock_path"])
        # Some Android root shells translate LF to CRLF even with no adb PTY.
        encoded = query(f"base64 {stock}").replace(b"\r", b"").replace(b"\n", b"")
        blob = base64.b64decode(encoded, validate=True)
        validate_firmware(name, blob, expected)
        device_digest = query(f"sha256sum {stock}").split()[0].decode("ascii")
        if device_digest != expected["sha256"]:
            raise ValueError(f"Device SHA-256 differs for {name}")
        captures.append((ROOT / expected["local_path"], blob))

    for path, blob in captures:
        path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as pending:
            pending.write(blob)
        os.replace(pending.name, path)
        print(f"Captured and verified {path.name} ({len(blob)} bytes)")


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, help="Prepared OPD2404 XNU build tree")
    parser.add_argument("--linux-tree", type=Path, help="Local checkout of the locked Linux sources")
    capture = parser.add_mutually_exclusive_group()
    capture.add_argument("--capture-address", action="store_true", help="Collect this tablet's public Bluetooth address from Android")
    capture.add_argument("--capture-firmware", action="store_true", help="Verify and collect stock Bluetooth firmware from Android")
    args = parser.parse_args()
    if args.capture_address:
        capture_address()
        return
    if args.capture_firmware:
        capture_firmware()
        return
    tree = args.tree
    if tree is None:
        build = json.loads((ROOT / "evidence/direct-ufs-kernel-build.json").read_bytes())
        tree = (ROOT / build["kernel"]).parent.parent / "tree"
    tree = tree.resolve()
    output = ROOT / "out/bluetooth-wcn7850"
    objects, linux = output / "objects", output / "linux"
    for folder in (objects, linux):
        folder.mkdir(parents=True, exist_ok=True)

    def git(repo, ref):
        return subprocess.check_output(["git", "-C", repo, "rev-parse", ref], text=True).strip()

    if os.environ.get("UNIXNU_SHENG_SNAPSHOT"):
        revision = os.environ.get("UNIXNU_SHENG_QCA_REVISION", "snapshot")
    else:
        revision = git(COMPONENT, "HEAD")
        if revision != git(SHENG, "HEAD:drivers/QcaBluetooth"):
            raise ValueError("QcaBluetooth differs from sheng's component revision")
    lock = json.loads((COMPONENT / "tools/source-lock.json").read_bytes())
    for source, expected in lock["files"].items():
        target = linux / Path(source).name
        if target.exists() and digest(target) == expected:
            continue
        if args.linux_tree:
            data = (args.linux_tree / source).read_bytes()
        else:
            url = lock["repository"].replace("github.com", "raw.githubusercontent.com")
            with urllib.request.urlopen(f'{url}/{lock["commit"]}/{source}', timeout=30) as response:
                data = response.read()
        if hashlib.sha256(data).hexdigest() != expected:
            raise ValueError(f"Linux source hash differs for {source}")
        target.write_bytes(data)

    # These sources use BSD-private tty and kernel allocation headers. Reuse
    # the actual BSD compilation command from this tablet's native kernel.
    command = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_exec.o.json"
    entry = json.loads("[" + command.read_text().strip().rstrip(",") + "]")[0]
    flags = entry["arguments"]
    if flags[flags.index("-arch") + 1] != "arm64e":
        raise ValueError("Expected an arm64e BSD command")
    tty_source = COMPONENT / "src/qbt_tty.c"
    tty_patch = ROOT / "patches/bluetooth/qbt_tty.patch"
    board_tty = objects / "qbt_tty.c"
    board_tty.write_bytes(subprocess.check_output(
        ["patch", "--silent", "--batch", "--fuzz=0", "--output=-", tty_source, tty_patch]))
    sources = [COMPONENT / "src" / name for name in ("qbt_core.c", "qbt_geni.c", "qbt_linux.c")]
    rows = []
    for source in [*sources, board_tty, linux / "btqca.c"]:
        obj = objects / (source.stem + ".o")
        cc = flags.copy()
        cc[cc.index("-xc") + 1] = str(source)
        cc[cc.index("-o") + 1] = str(obj)
        for option, path in (("-MF", obj.with_suffix(".d")), ("-MJ", obj.with_suffix(".compile.json"))):
            if option in cc:
                cc[cc.index(option) + 1] = str(path)
        cc.extend("-I" + str(path) for path in (COMPONENT / "include", COMPONENT / "src", COMPONENT / "shim", linux))
        cc.append("-Wno-sign-compare")
        (objects / (source.stem + ".command.json")).write_text(json.dumps(cc, indent=2) + "\n")
        with (objects / (source.stem + ".log")).open("w") as log:
            subprocess.run(cc, cwd=entry["directory"], stdout=log, stderr=subprocess.STDOUT, check=True)
        with obj.open("rb") as stream:
            header = stream.read(16)
        if (header[:4] != bytes.fromhex("cffaedfe") or int.from_bytes(header[4:8], "little") != 0x0100000c
                or int.from_bytes(header[8:12], "little") & 255 != 2 or int.from_bytes(header[12:16], "little") != 1):
            raise ValueError(f"Expected an arm64e Mach-O object for {source.name}")
        rows.append(dict(source=str(source.relative_to(ROOT)), source_sha256=digest(source),
                         object=str(obj.relative_to(ROOT)), object_sha256=digest(obj)))
    report = dict(device="OPD2404", qca_revision=revision, linux_revision=lock["commit"], toolchain=flags[0],
                  kernel_inputs=os.path.relpath(command, ROOT), frontend="/dev/cu.BLTH", target="arm64e",
                  objects=rows, tty_upstream_sha256=digest(tty_source), tty_patch_sha256=digest(tty_patch),
                  board_transport_linked=False, hardware_verified=False)
    (output / "portable-build.json").write_text(json.dumps(report, indent=2) + "\n")


def board_objects(tree, compiler):
    # The H4 and TTY objects come from the pinned device component and the
    # current target BSD compilation record. Bundle only the two stock blobs.
    import sys
    subprocess.run([sys.executable, __file__, "--tree", tree], check=True)
    build = json.loads((ROOT / "out/bluetooth-wcn7850/portable-build.json").read_bytes())
    objects = [ROOT / r["object"] for r in build["objects"] if Path(r["object"]).stem != "qbt_geni"]
    folder = compiler["OUT"]
    rows = []
    for name, (prop, blob) in firmware_properties().items():
        digest_bytes = ", ".join(f"0x{b:02x}" for b in hashlib.sha256(blob).digest())
        rows.append(f'{{"qca/{name}", "{prop}", {len(blob)}, {{{digest_bytes}}}}},')
    (folder / "PadBluetoothFirmware.inc").write_text("\n".join(rows) + "\n")
    obj = folder / "PadBluetooth.o"
    compiler["compile_cpp"](ROOT / "package/PadBluetooth.cpp", obj,
        ("-I", str(COMPONENT / "include"), "-I", str(COMPONENT / "src"), "-I", str(folder)))
    return [*objects, obj]


def firmware_properties():
    evidence = bluetooth_evidence()
    properties = {}
    for name, (prop, _) in FIRMWARE_PROPERTIES.items():
        expected = evidence["android"]["selected_firmware"][name]
        blob = (ROOT / expected["local_path"]).read_bytes()
        validate_firmware(name, blob, expected)
        properties[name] = (prop, blob)
    return properties





def add_bluetooth_properties(data, *, encoding, use_stock_address=False):
    """Publish the boot-time radio identity and stock firmware before launchd."""
    if encoding not in (1, 3):
        raise ValueError("Unknown caihong Bluetooth transport encoding")
    nodes = {}

    def walk(start, parent):
        count, children = struct.unpack_from("<II", data, start)
        pos = start + 8
        properties = {}
        for _ in range(count):
            key, length = struct.unpack_from("<32sI", data, pos)
            length &= 0x7fffffff
            pos += 36
            if pos + length > len(data):
                raise ValueError("Truncated board ADT")
            properties[key.rstrip(b"\0").decode()] = (pos, length)
            pos += (length + 3) & ~3
        off, length = properties["name"]
        name = bytes(data[off:off + length]).rstrip(b"\0").decode()
        path = (*parent, name) if parent or name != "device-tree" else ()
        props_end = pos
        for _ in range(children):
            pos = walk(pos, path)
        if len(path) <= 3:
            nodes[path] = (start, props_end, pos, properties)
        return pos

    if walk(0, ()) != len(data):
        raise ValueError("Unexpected ADT structure")

    def select(suffix):
        matches = [n for path, n in nodes.items() if len(path) >= len(suffix) and path[-len(suffix):] == suffix]
        if len(matches) > 1:
            raise ValueError(f"Duplicate ADT path {suffix}")
        return matches[0] if matches else None

    chosen, bus, radio = select(("chosen",)), select(("arm-io",)), select(("arm-io", "bluetooth"))
    if not chosen or not bus:
        raise ValueError("Missing tablet ADT nodes")
    off, length = chosen[3]["unique-chip-id"]
    ident = bytes(data[off:off + length])
    if len(ident) < 8 or not any(ident):
        raise ValueError("Missing Bluetooth identity input")
    hash_value = 0xcbf29ce484222325
    for byte in b"unixnu-bluetooth" + ident:
        hash_value = ((hash_value ^ byte) * 0x100000001b3) & ((1 << 64) - 1)
    address = bytearray(hash_value.to_bytes(8, "little")[:6])
    address[0] = (address[0] & 0xfe) | 2
    legacy_address = bytes(address)
    if use_stock_address:
        address = stock_address()
    additions = dict(firmware_properties().values())
    additions["mac-address-bluetooth0"] = bytes(address)
    # The stock macOS 26C5035r transport selector returns 3 for UART.
    properties = {"name": b"bluetooth\0", "compatible": b"qcom,wcn7850-bt\0", "device_type": b"bluetooth\0",
                  "transport-encoding": struct.pack("<I", encoding), "transport-speed": struct.pack("<I", 3000000),
                  "local-mac-address": bytes(address)}
    inserts = []

    def pack(key, value):
        return struct.pack("<32sI", key.encode(), len(value)) + value + bytes(-len(value) % 4)

    def extend(node, values):
        start, end, _, present = node
        extra = []
        for key, blob in values.items():
            if key in present:
                off, size = present[key]
                if (use_stock_address and key in ("local-mac-address", "mac-address-bluetooth0")
                        and data[off:off + size] == legacy_address):
                    data[off:off + size] = address
                if data[off:off + size] != blob:
                    raise ValueError(f"Unexpected value of ADT property {key}")
            else:
                extra.append(pack(key, blob))
        struct.pack_into("<I", data, start, len(present) + len(extra))
        inserts.append((end, b"".join(extra)))
    extend(chosen, additions)
    if radio:
        # Existing caihong images may carry the sheng iPadOS encoding.
        compatible = radio[3].get("compatible")
        encoding_property = radio[3].get("transport-encoding")
        if compatible and encoding_property:
            off, size = compatible
            pos, length = encoding_property
            if (data[off:off + size] == properties["compatible"] and length == 4
                    and struct.unpack_from("<I", data, pos)[0] in (1, 3)):
                data[pos:pos + length] = properties["transport-encoding"]
        extend(radio, properties)
    else:
        children = struct.unpack_from("<I", data, bus[0] + 4)[0]
        struct.pack_into("<I", data, bus[0] + 4, children + 1)
        inserts.append((bus[2], struct.pack("<II", len(properties), 0) +
                        b"".join(pack(k, v) for k, v in properties.items())))
    for pos, addition in sorted(inserts, reverse=True):
        data[pos:pos] = addition


if __name__ == "__main__":
    main()
