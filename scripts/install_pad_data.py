#!/usr/bin/env python3
"""Install an OPD2404 Data image from pad_data_ranges.py on the bound tablet.

The dedicated unixnu-data partition is zeroed, then each non-zero 1 MiB range of
the image is written in the OrangeFox recovery session, fsynced and read back by
SHA-256. Because the image's holes are zero, the partition ends up byte-identical
to the image; the full image hash is recorded with the range hashes. Every other
partition is left untouched.
"""
import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path
from uuid import uuid4

import install_pad_ufs
from prepare_pad_ufs_gpt import PadRecoveryADB, require

TARGET = "/dev/block/sda17"
SIZE = 88046829568
MIB = 1 << 20
ZERO_BLOCK = bytes(8 * MIB)


def hash_zeroes(digest, length):
    while length:
        count = min(length, len(ZERO_BLOCK))
        digest.update(ZERO_BLOCK[:count])
        length -= count


def checked_ranges(folder):
    """Verify the staged chunks and the synthesized image before any write."""
    record = json.loads((folder / "ranges.json").read_text())
    rows = record["ranges"]
    require(record["image_bytes"] == SIZE and record["block_bytes"] == MIB and rows and
            rows[0]["offset"] == 0, "unexpected Data image geometry")
    whole = hashlib.sha256()
    previous_end = total = 0
    pieces = []
    for index, row in enumerate(rows):
        offset, count, name = row["offset"], row["bytes"], row["chunk"]
        require(type(offset) is int and type(count) is int and row["index"] == index and
                previous_end <= offset < offset + count <= SIZE and offset % MIB == count % MIB == 0 and
                re.fullmatch(r"[0-9]+\.zst", name), f"invalid Data range {index}")
        chunk = folder / name
        require(chunk.is_file() and chunk.resolve().parent == folder.resolve() and
                chunk.stat().st_size == row["zstd_bytes"] > 0, f"invalid Data chunk {index}")
        hash_zeroes(whole, offset - previous_end)
        piece_hash = hashlib.sha256()
        with chunk.open("rb") as source:
            compressed_hash = hashlib.file_digest(source, "sha256").hexdigest()
            source.seek(0)
            with subprocess.Popen(["zstd", "-dc"], stdin=source, stdout=subprocess.PIPE) as decoder:
                remaining = count
                while remaining:
                    block = decoder.stdout.read(min(8 * MIB, remaining))
                    require(block, f"short Data chunk {index}")
                    if index == 0 and remaining == count:
                        require(block[32:36] == b"NXSB", "missing APFS container header")
                    whole.update(block)
                    piece_hash.update(block)
                    remaining -= len(block)
                require(not decoder.stdout.read(1) and decoder.wait() == 0, f"invalid compressed Data chunk {index}")
        require(piece_hash.hexdigest() == row["sha256"], f"Data chunk {index} does not match its manifest")
        pieces.append((row, chunk, compressed_hash))
        previous_end = offset + count
        total += count
    hash_zeroes(whole, SIZE - previous_end)
    require(total == record["data_bytes"] and whole.hexdigest() == record["image_sha256"],
            "staged ranges do not reproduce the Data image")
    return record, pieces


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ranges", type=Path, help="directory written by pad_data_ranges.py")
    parser.add_argument("--receipt", type=Path,
                        default=install_pad_ufs.LOCAL_STORAGE / "desktop-data-install.json")
    parser.add_argument("--zero-first", action="store_true",
                        help="zero the whole partition before writing the ranges")
    parser.add_argument("--skip-zero", action="store_true",
                        help="the partition is already zeroed; write the ranges only")
    opts = parser.parse_args()
    if opts.zero_first == opts.skip_zero:
        parser.error("select --zero-first or --skip-zero")

    record, pieces = checked_ranges(opts.ranges)
    plan_dir = install_pad_ufs.LOCAL_STORAGE / "plan-100g"
    plan, _ = install_pad_ufs.require_local_plan(plan_dir)
    adb = PadRecoveryADB("!!!!!!!!")
    require(adb.run("get-state", capture_output=True, text=True).stdout.strip() == "recovery",
            "the bound tablet is not in ADB recovery")
    require(adb.shell("getprop ro.boot.serialno") == adb.serial
            and adb.shell("readlink -f /dev/block/by-name/unixnu-data") == TARGET
            and int(adb.shell(f"blockdev --getsize64 {TARGET}")) == SIZE
            and adb.shell("getprop twrp.all.users.decrypted") == "true",
            "wrong tablet, Data partition or locked user area")
    lock = install_pad_ufs.LOCAL_STORAGE / "seed-install.lock"
    with lock.open("x") as handle:
        handle.write(adb.serial + "\n")
    try:
        install_pad_ufs.verify_device(adb, plan_dir, f2fs_geometry=False)
        boot_id = adb.shell("cat /proc/sys/kernel/random/boot_id")
        partition, = [part for part in plan["layout"]["partitions"] if part["index"] == 17]
        start = partition["start"] * plan["identity"]["sector"] // 512
        guard = install_pad_ufs.partition_guard(adb, "unixnu-data", TARGET, SIZE, start, boot_id, recovery=True)
        adb.shell(guard + 'printf ready')
        write_data(adb, guard, boot_id, opts, record, pieces)
    finally:
        lock.unlink()


def write_data(adb, guard, boot_id, opts, record, pieces):
    done = {}
    state = dict(serial=adb.serial, target=TARGET, image_bytes=record["image_bytes"],
                 image_sha256=record["image_sha256"], block_bytes=record["block_bytes"],
                 write_mode="zero-then-nonzero-ranges" if opts.zero_first else "nonzero-ranges",
                 boot_id=boot_id, ranges_total=len(pieces), ranges_done=done,
                 readback_verified=False, data_bytes=record["data_bytes"],
                 hardware_anti_replay_verified=False)
    temporary = opts.receipt.with_suffix(".pending")
    remote = f"/tmp/desktop-data-range-{uuid4().hex}.zst"
    installation_path = install_pad_ufs.LOCAL_STORAGE / "seed-install.json"
    installation = install_pad_ufs.read_json(installation_path)
    require(installation["serial"] == adb.serial and
            installation["images"]["unixnu-data"]["target"] == TARGET,
            "the Data installation receipt belongs to another device or partition")
    data = installation["images"]["unixnu-data"]
    require(opts.receipt.resolve() != installation_path.resolve() and
            temporary.resolve() != installation_path.with_suffix(".pending").resolve(),
            "the range receipt path overlaps the installation receipt")

    def save():
        temporary.write_text(json.dumps(state, indent=2) + "\n")
        temporary.replace(opts.receipt)

    def save_installation():
        pending = installation_path.with_suffix(".pending")
        pending.write_text(json.dumps(installation, indent=2) + "\n")
        pending.replace(installation_path)

    save()
    data["readback_verified"] = False
    installation["all_three_volumes_verified"] = False
    save_installation()
    if opts.zero_first:
        print("zeroing the Data partition", flush=True)
        adb.shell(guard + f"dd if=/dev/zero of={TARGET} bs=4M count={SIZE // (4 * MIB)} conv=notrunc,fsync")
    try:
        for index, (row, chunk, compressed_hash) in enumerate(pieces):
            adb.run("push", "-Z", str(chunk), remote, capture_output=True)
            position, count = row["offset"] // MIB, row["bytes"] // MIB
            command = guard + (f'[ "$(sha256sum {remote} | cut -d " " -f 1)" = {compressed_hash} ]; '
                               f"zstd -dc {remote} | dd of={TARGET} bs=1M seek={position} count={count} "
                               "iflag=fullblock conv=notrunc,fsync")
            adb.shell(command)
            digest = adb.shell(guard + f"dd if={TARGET} bs=1M skip={position} count={count} status=none | sha256sum")
            require(digest.split()[:1] == [row["sha256"]], f"readback mismatch for range {index}")
            done[str(index)] = row["sha256"]
            save()
            print(f"range {index + 1}/{len(pieces)} {row['offset']:#x} {row['bytes']} bytes verified", flush=True)
        state["readback_sha256"] = adb.shell(guard + f"sha256sum {TARGET}").split()[0]
        require(state["readback_sha256"] == record["image_sha256"], "Data partition does not match the complete staged image")
        state["readback_verified"] = True
        save()
        data.update(sha256=state["readback_sha256"], bytes=SIZE, written_bytes=SIZE, recovery_boot_id=boot_id,
                    readback_verified=True)
        installation["all_three_volumes_verified"] = all(
            installation["images"].get(name, {}).get("readback_verified")
            for name in ("unixnu-boot", "unixnu-root", "unixnu-data"))
        save_installation()
    finally:
        subprocess.run([adb.executable, "-s", adb.serial, "shell", f"rm -f {remote}"], capture_output=True, timeout=10)
    print(f"full Data readback verified; image {record['image_sha256']}")


if __name__ == "__main__":
    main()
