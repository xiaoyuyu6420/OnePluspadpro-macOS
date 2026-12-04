#!/usr/bin/env python3
"""Extract OPD2404 touch facts and original firmware from its captured FDTs.

This reads host files only. It neither selects the touch driver nor accesses
hardware. Vendor firmware stays in the ignored private build cache.
"""
import hashlib
import json
from pathlib import Path
import struct
import subprocess


ROOT = Path(__file__).resolve().parents[1]


def digest(data):
    return hashlib.sha256(data).hexdigest()


def cells(data):
    if len(data) % 4:
        raise ValueError("FDT cell property is not word aligned")
    return list(struct.unpack(f">{len(data) // 4}I", data))


def strings(data):
    if not data.endswith(b"\0"):
        raise ValueError("FDT string is not terminated")
    return data[:-1].decode().split("\0")


def tree(data):
    magic, size, at, names, _, _, _, _, names_size, structure_size = struct.unpack_from(
        ">10I", data)
    if magic != 0xD00DFEED or size != len(data):
        raise ValueError("Unexpected FDT header")
    end, names_end = at + structure_size, names + names_size
    if max(end, names_end) > size:
        raise ValueError("FDT section exceeds captured image")
    nodes, stack = {}, []
    while at + 4 <= end:
        token, = struct.unpack_from(">I", data, at)
        at += 4
        if token == 1:
            stop = data.index(b"\0", at, end)
            stack.append(data[at:stop].decode())
            at = (stop + 4) & ~3
            path = "/".join(stack) or "/"
            if path in nodes:
                raise ValueError("Duplicate FDT node")
            nodes[path] = {}
        elif token == 2:
            stack.pop()
        elif token == 3:
            length, index = struct.unpack_from(">II", data, at)
            at += 8
            if at + length > end or index >= names_size or not stack:
                raise ValueError("FDT property exceeds captured image")
            stop = data.index(b"\0", names + index, names_end)
            name = data[names + index:stop].decode()
            nodes["/".join(stack) or "/"][name] = data[at:at + length]
            at = (at + length + 3) & ~3
        elif token == 4:
            continue
        elif token == 9 and not stack:
            return nodes
        else:
            raise ValueError("Invalid FDT structure")
    raise ValueError("FDT end token missing")


def selected_touch(nodes):
    matches = [path for path, props in nodes.items()
               if b"novatek,nf_nt36532" in props.get("compatible", b"").split(b"\0")
               and props.get("status", b"okay\0") in (b"ok\0", b"okay\0")]
    if len(matches) != 1:
        raise ValueError("Need one enabled NT36532 controller from this tablet")
    return matches[0]


def probe_firmware(source=None):
    source = source or ROOT / "out/root-diagnosis/stock-fdt.bin"
    nodes = tree(source.read_bytes())
    image = nodes[selected_touch(nodes)]["firmware-data-0"]
    if digest(image) != "fc6f5124d7f571f1090731b77fff0dcaf0abacbc2249b0dfa4891578919b1788":
        raise ValueError("Unexpected OPD2404 NT36532 probe firmware")
    return image


def describe(props):
    text = {"compatible", "status", "pins", "function", "pinctrl-names", "clock-names",
            "reg-names", "dma-names", "interconnect-names", "chip-name", "firmware_name",
            "qcom,touch-active", "qcom,iommu-dma", "platform_support_project_commandline",
            "platform_support_project_external_name"}
    result = {}
    for name, value in props.items():
        if not value:
            result[name] = True
        elif len(value) > 512:
            result[name] = {"bytes": len(value), "sha256": digest(value)}
        elif name in text:
            result[name] = strings(value)
        elif len(value) % 4 == 0:
            result[name] = cells(value)
        else:
            result[name] = {"hex": value.hex()}
    return result


def main():
    capture = json.loads((ROOT / "evidence/root-access.json").read_text())
    if capture["adb_serial"] != "????????" or capture["device"] != "OPD2404":
        raise SystemExit("Capture belongs to another device")
    source = capture["captures"]["stock-fdt"]
    live = (ROOT / source["file"]).read_bytes()
    if digest(live) != source["sha256"] or len(live) != source["bytes"]:
        raise SystemExit("Stock FDT differs from the bound root capture")
    composed = (ROOT / ".cache/firmware/caihong.dtb").read_bytes()
    firmware_record = json.loads((ROOT / "evidence/firmware-dtb.json").read_text())
    if digest(composed) != firmware_record["composed_sha256"]:
        raise SystemExit("Composed stock FDT differs from its recorded identity")
    nodes, other = tree(live), tree(composed)
    path, other_path = selected_touch(nodes), selected_touch(other)
    touch = nodes[path]
    firmware = touch["firmware-data-0"]
    if firmware != other[other_path]["firmware-data-0"]:
        raise SystemExit("Live and bootloader-selected touch firmware differ")
    engine = path.rsplit("/", 1)[0]
    wrapper = engine.rsplit("/", 1)[0]
    phandles = {cells(props["phandle"])[0]: path for path, props in nodes.items()
                if "phandle" in props}
    irq, reset, cs = (cells(touch[key]) for key in ("irq-gpio", "reset-gpio", "cs-gpio"))
    if not (irq[0] == reset[0] == cs[0]):
        raise SystemExit("Touch GPIOs use different controllers")
    tlmm_path = phandles[irq[0]]
    selected = {p: nodes[p] for p in (path, engine, wrapper, tlmm_path)}
    pin_roots = {}
    for p in (path, engine):
        for name, value in nodes[p].items():
            if name.startswith("pinctrl-") and name != "pinctrl-names":
                pin_roots[p + ":" + name] = [phandles[ref] for ref in cells(value)]
    for roots in pin_roots.values():
        for root in roots:
            selected.update({p: props for p, props in nodes.items()
                             if p == root or p.startswith(root + "/")})
    firmware_path = ROOT / ".cache/firmware/novatek/opd2404-stock-nt36532.bin"
    firmware_path.parent.mkdir(parents=True, exist_ok=True)
    firmware_path.write_bytes(firmware)
    protocol = ROOT / "sources/ShengNovatekTouch"
    commit = "3b44b1b7603eaadae942ea44ddc51bdcc48ad060"
    actual = subprocess.check_output(["git", "-C", protocol, "rev-parse", "HEAD"], text=True).strip()
    changes = subprocess.check_output(["git", "-C", protocol, "status", "--porcelain",
                                       "--untracked-files=no"], text=True)
    if actual != commit or changes:
        raise SystemExit("Touch protocol source must be the unchanged selected project revision")
    inspector = ROOT / ".cache/touch/firmware-inspector"
    inspector.parent.mkdir(parents=True, exist_ok=True)
    # Use the host ELF linker explicitly: the workspace PATH also has a Mach-O ld.
    clang = "/usr/bin/clang-21" if Path("/usr/bin/clang-21").is_file() else "/usr/bin/clang-18"
    lld = Path("/usr/lib/llvm-21/bin/ld.lld")
    if not lld.is_file():
        lld = Path("/usr/lib/llvm-18/bin/ld.lld")
    command = [clang, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
               f"--ld-path={lld}", "-I", str(protocol),
               str(ROOT / "tools/PadTouchFirmware.c"), str(protocol / "NvtProtocol.c"),
               "-o", str(inspector)]
    subprocess.run(command, check=True)
    parsed_firmware = json.loads(subprocess.check_output([inspector, firmware_path], text=True))
    facts = {
        "wrapper": cells(nodes[wrapper]["reg"]),
        "engine": cells(nodes[engine]["reg"]),
        "engine_interrupt": cells(nodes[engine]["interrupts"]),
        "wrapper_iommus": cells(nodes[wrapper]["iommus"]),
        "tlmm": cells(nodes[tlmm_path]["reg"]),
        "chip_select": cells(touch["reg"])[0],
        "irq_gpio": irq[1], "irq_flags": irq[2],
        "reset_gpio": reset[1], "reset_flags": reset[2],
        "cs_gpio": cs[1], "cs_flags": cs[2],
        "spi_max_hz": cells(touch["spi-max-frequency"])[0],
        "tx_rx": cells(touch["touchpanel,tx-rx-num"]),
        "panel_coords": cells(touch["touchpanel,panel-coords"]),
        "display_coords": cells(touch["touchpanel,display-coords"]),
        "max_contacts": cells(touch["touchpanel,max-num-support"])[0],
    }
    report = {
        "device": "OPD2404", "adb_serial": "????????", "source": source["file"],
        "source_sha256": digest(live), "composed_sha256": digest(composed),
        "touch_path": path, "facts": facts, "pin_states": pin_roots,
        "nodes": {p: describe(props) for p, props in selected.items()},
        "firmware": {"source_property": "firmware-data-0", "bytes": len(firmware),
                     "sha256": digest(firmware), "live_and_composed_identical": True,
                     "file": str(firmware_path.relative_to(ROOT)),
                     "project_parser": {"repository": "https://github.com/UniXNU/ShengNovatekTouch",
                                        "revision": commit,
                                        "source_sha256": digest((protocol / "NvtProtocol.c").read_bytes()),
                                        "command": command, "result": parsed_firmware,
                                        "scope": "Host file parsing only; no chip identification or firmware download"}},
        "runtime_enabled": False, "hardware_qualified": False,
        "gaps": [
            "GENI/GCC/TLMM ownership, mux selector indices and clock register offsets require SM8650 qualification.",
            "Sheng NvtTouchCore sensor centre tables and coordinate limits are board-specific and do not match OPD2404.",
            "The stock firmware frame/report format is not proven to be Sheng's raw THP format.",
            "Original macOS IOHIDDevice ABI composition and physical event delivery remain unqualified.",
        ],
    }
    (ROOT / "evidence/touch-inputs.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({"facts": facts, "firmware": report["firmware"],
                      "runtime_enabled": False}, indent=2))


if __name__ == "__main__":
    main()
