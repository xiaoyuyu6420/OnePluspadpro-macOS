"""Compose the !!!!!!!! auxiliary disk into a private ShengUfs source view."""
import hashlib
import json
from pathlib import Path


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"Review the updated UFS integration at {old}")
    return text.replace(old, new)


def compose_provider(device: Path, view: Path, driver: str):
    receipts = device / "out/caihong-12g"
    layout = json.loads((receipts / "storage/gpt-layout.json").read_bytes())
    installed = json.loads((receipts / "storage/seed-install.json").read_bytes())
    root_image = json.loads((receipts / "root-image-build.json").read_bytes())
    root = next(row for row in layout["partitions"] if row["name"] == "unixnu-root")
    provision = installed["images"]["unixnu-root"]
    if (layout["serial"] != "!!!!!!!!" or installed["serial"] != layout["serial"] or
            root_image["adb_serial"] != layout["serial"] or not provision["readback_verified"] or
            root_image["image_sha256"] != provision["sha256"] or root_image["image_bytes"] != provision["bytes"] or
            layout["sector_bytes"] != 4096 or root_image["image_bytes"] % 4096 or
            (root["start"], root["end"], provision["bytes"] // 4096) != (35353344, 39809791, 4297728)):
        raise ValueError("The auxiliary disk requires the bound 12 GB root and GPT readbacks")
    constants = ["#pragma once", f"constexpr uint64_t kIscRootFirst = {root['start']}ULL;",
                 f"constexpr uint64_t kIscRootLast = {root['end']}ULL;",
                 f"constexpr uint64_t kIscImageBlocks = {provision['bytes'] // 4096}ULL;",
                 f"constexpr uint64_t kIscLunBlocks = {layout['disk_bytes'] // 4096}ULL;",
                 "constexpr uint64_t kIscDiskFirst = kIscRootFirst + kIscImageBlocks;"]
    for name, receipt in (("Primary", "primary"), ("Backup", "backup")):
        capture = (receipts / f"storage/gpt-{receipt}.after").read_bytes()
        digest = hashlib.sha256(capture).hexdigest()
        if digest != installed["gpt_sha256"][receipt] or len(capture) % 4096:
            raise ValueError(f"Bound {receipt} GPT bytes differ from readback")
        constants.append(f"constexpr unsigned kIsc{name}Blocks = {len(capture) // 4096};")
        constants.append(c_digest(f"kIsc{name}Digest", digest))
    with (device / root_image["image"]).open("rb") as image:
        header_digest = hashlib.sha256(image.read(4096)).hexdigest()
    if header_digest != root_image["manifest_sha256"]:
        raise ValueError("Bound root manifest differs from installed image")
    constants.append(c_digest("kIscRootDigest", header_digest))
    (view / "PadIscGeometry.h").write_text("\n".join(constants) + "\n")
    path = view / "RootCommands.h"
    commands = replace_once(path.read_text(), "static bool gStoreOpen =",
                            (device / "package/PadIscWriteWindow.inc").read_text() + "\nstatic bool gStoreOpen =")
    for guard in ("gStoreOpen", "gLogOpen"):
        anchor = f"if ({guard} || !blocks || first > 0xffffffffULL || blocks > 0xffffffffULL - first) return false;"
        commands = replace_once(commands, anchor, anchor + "\n  if (padIscReserved(first, blocks)) return false;")
    anchor = "static bool hostInWindow (uint64_t lba, uint32_t blocks)\n{"
    commands = replace_once(commands, anchor, anchor + "\n  if (padIscWritable(lba, blocks)) return true;")
    path.write_text(commands)
    for old, new in (
        ("  bool dataPartition = false;", "  bool iscPartition = false;\n"
         "  IOReturn iscIo(IOMemoryDescriptor *, UInt64, UInt64, IOStorageCompletion *);\n"
         "  bool dataPartition = false;"),
        ("  bool isDataPartition () const", "  bool configureIsc(uint64_t start, uint64_t length) {\n"
         "    iscPartition = true; return configure(\"OPD2404 iSC\", start, length);\n  }\n  bool isDataPartition () const"),
        ("return dataPartition || configureVerification ();", "return dataPartition || iscPartition || configureVerification ();"),
        ("*value = dataPartition ? 4096 : 512;", "*value = iscPartition ? gIscLogicalBlock : (dataPartition ? 4096 : 512);"),
        ("bytes / (dataPartition ? 4096 : 512)", "bytes / (iscPartition ? gIscLogicalBlock : (dataPartition ? 4096 : 512))"),
        ("*value = !dataPartition;", "*value = !dataPartition && !iscPartition;"),
        ("dataPartition ? hostSyncCache ()", "(dataPartition || iscPartition) ? hostSyncCache ()"),
        ('dataPartition ? "UFS LUN 0 unixnu-data partition"', 'iscPartition ? "UFS auxiliary GPT disk" : dataPartition ? "UFS LUN 0 unixnu-data partition"'),
        ("  if (dataPartition) return dataIo", "  if (iscPartition) return iscIo(buffer, block, count, completion);\n  if (dataPartition) return dataIo"),
    ):
        driver = replace_once(driver, old, new)
    return driver


def c_digest(name, digest):
    return f"constexpr uint8_t {name}[32] = {{" + ", ".join(f"0x{x:02x}" for x in bytes.fromhex(digest)) + "};"
