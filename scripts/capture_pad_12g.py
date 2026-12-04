"""Read the local OPD2404 FDT and both GPTs. Emit only an offline partition proposal."""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import subprocess
import sys

from compose_pad_dtb import fdt_nodes
from pad_12g_memory import LIVE_FDT

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "sources/UniXNU/scripts/dual_sys"))
from gpt import read_gpt


# Measured on the unmodified 256 GB tablet with "fastboot getvar partition-size:userdata".
ORIGINAL_USERDATA_BYTES = 0x36DF10F000
FOX_BUILD_ID = "421ba5a3-ac7a-438a-b980-8b5728095b5a"
FOX_RECOVERY_SHA256 = "d899af60cd2c0b3ae660f200dc1e86c366aec9ad8da457ccffa9f0b4dedd96cf"


def check_userdata_size(gpt):
    userdata = [entry for entry in gpt.entries if entry["name"] == "userdata"]
    if len(userdata) != 1 or userdata[0]["index"] != 14:
        raise ValueError("Expected userdata in GPT entry 14")
    part = userdata[0]
    size = (part["end"] - part["start"] + 1) * gpt.sector
    if size != ORIGINAL_USERDATA_BYTES:
        raise ValueError(f"GPT userdata is {size} bytes; stock Fastboot reported {ORIGINAL_USERDATA_BYTES}")
    return size


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", required=True)
    parser.add_argument("--su", action="store_true", help="use an already-authorized Android su")
    args = parser.parse_args()
    binding = json.loads((ROOT / "device.json").read_text())
    if args.serial != binding["adb_serial"] or args.serial in binding["excluded_serials"]:
        parser.error("The selected serial differs from the bound tablet")

    def read(command, privileged=False, binary=False):
        if privileged and args.su:
            command = "su -c " + shlex.quote(command)
        # The recovery's legacy shell transport expands LF to CRLF on Windows.
        # Raw reads are checked by the FDT parser or by sector length and GPT CRCs.
        transport = ["exec-out"] if binary else ["shell", "-T"]
        proc = subprocess.run(["adb", "-s", args.serial, *transport, command],
                              stdout=subprocess.PIPE, check=True, timeout=30)
        return proc.stdout

    if read("getprop ro.boot.serialno").decode().strip().lower() != args.serial.lower():
        raise SystemExit("USB serial differs from the bootloader identity")
    if read("getprop ro.bootmode").strip() == b"recovery" and read("getprop ro.build.fox_id").strip():
        # The matched OrangeFox ramdisk carries the international OPD2403 product label.
        # Bind this path to the serial previously measured in stock Android/Fastboot.
        measurement = json.loads((LIVE_FDT.parent / "fastboot-readback.json").read_text())
        if (measurement["serial"].lower() != args.serial.lower()
                or read("getprop ro.build.fox_id").decode().strip() != FOX_BUILD_ID
                or read("sha256sum /system/bin/recovery").decode().split(maxsplit=1)[0] != FOX_RECOVERY_SHA256):
            raise SystemExit("OrangeFox build or tablet differs from the verified recovery/USB pairing")
    else:
        for prop, value in (("ro.product.model", "OPD2404"), ("ro.soc.model", "SM8650")):
            if read("getprop " + prop).decode().strip() != value:
                raise SystemExit("Unexpected tablet identity")
    if read("id -u", True).strip() != b"0":
        raise SystemExit("Raw FDT and GPT capture needs an already-authorized root shell")

    fdt = read("cat /sys/firmware/fdt", True, binary=True)
    fdt_nodes(fdt)
    if read("readlink -f /dev/block/by-name/userdata", True).strip() != b"/dev/block/sda14":
        raise SystemExit("Review the userdata device before reading the GPT")
    sector = int(read("cat /sys/class/block/sda/queue/logical_block_size", True))
    disk_bytes = int(read("cat /sys/class/block/sda/size", True)) * 512
    if sector != 4096 or disk_bytes % sector:
        raise SystemExit("Unsupported UFS geometry")

    def read_blocks(lba, count):
        data = read(f"dd if=/dev/block/sda bs={sector} skip={lba} count={count} 2>/dev/null", True, binary=True)
        if len(data) != count * sector:
            raise ValueError("Short UFS read")
        return data

    gpt = read_gpt(read_blocks, sector, disk_bytes // sector)
    userdata_bytes = check_userdata_size(gpt)
    folder = LIVE_FDT.parent
    folder.mkdir(parents=True, exist_ok=True)
    for filename, data in (("stock-fdt.dtb", fdt), ("gpt-primary.bin", gpt.primary), ("gpt-backup.bin", gpt.backup)):
        (folder / filename).write_bytes(data)
    if gpt.h["count"] < 17 or any(15 <= entry["index"] <= 17 or entry["name"].startswith("unixnu") for entry in gpt.entries):
        raise SystemExit("Review existing GPT entries before planning the three partitions")
    _, _, split = gpt.split(100 << 30, 14)
    start = split["unixnu_start"]
    proposed = []
    for name, gib in (("unixnu-boot", 1), ("unixnu-root", 17), ("unixnu-data", 82)):
        end = start + (gib << 30) // sector - 1
        proposed.append(dict(name=name, first_lba=start, last_lba=end))
        start = end + 1
    assert proposed[-1]["last_lba"] == split["unixnu_end"]
    result = dict(serial=args.serial, disk_bytes=disk_bytes, sector_bytes=sector, userdata_bytes=userdata_bytes,
                  fdt_sha256=hashlib.sha256(fdt).hexdigest(), original=gpt.entries,
                  proposed=proposed, proposed_userdata_end=split["userdata_end"],
                  filesystem_shrink_verified=False, device_writes=False)
    (folder / "storage-proposal.json").write_text(json.dumps(result, indent=2) + "\n")
    print(folder / "storage-proposal.json")


if __name__ == "__main__":
    main()
