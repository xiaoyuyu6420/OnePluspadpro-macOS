#!/usr/bin/env python3
"""Read the bound OPD2404 mapper and verify its planned F2FS target size."""

import json
from pathlib import Path
import re
import shlex
import struct
import subprocess


ROOT = Path(__file__).resolve().parents[1]
BLOCK = 4096
SUPERBLOCK_OFFSET = 1024
F2FS_MAGIC = 0xF2F52010


def superblock_geometry(data, start):
    # The on-disk superblock is packed, including its unaligned block_count.
    magic, _, _, log_sector, log_sectors_per_block, log_block, log_blocks_per_segment = struct.unpack_from(
        '<IHHIIII', data, start
    )
    if (magic != F2FS_MAGIC or log_block != 12 or not 9 <= log_sector <= log_block
            or log_sector + log_sectors_per_block != log_block or log_blocks_per_segment != 9):
        raise SystemExit('Unexpected F2FS superblock geometry on the decrypted mapper')
    block_count, = struct.unpack_from('<Q', data, start + 36)
    segments_per_section, = struct.unpack_from('<I', data, start + 24)
    main_segments, = struct.unpack_from('<I', data, start + 68)
    main_first, = struct.unpack_from('<I', data, start + 92)
    main_end = main_first + (main_segments << log_blocks_per_segment)
    if not 0 < main_first < main_end <= block_count:
        raise SystemExit('F2FS main area exceeds the recorded filesystem length')
    return dict(filesystem_bytes=block_count << log_block, filesystem_sector_bytes=1 << log_sector,
                filesystem_block_bytes=1 << log_block, main_first_block=main_first, main_end_block=main_end,
                segments_per_section=segments_per_section)


def main():
    binding = json.loads((ROOT / 'device.json').read_text())
    plan = json.loads((ROOT / 'evidence/ufs-100g-plan.json').read_text())
    userdata = plan['android_userdata']
    serial = binding['adb_serial']
    if plan['serial'] != serial or plan['device'] != binding['label'] or serial in binding['excluded_serials']:
        raise SystemExit('The partition plan does not belong to the bound tablet')
    adb = ['adb', '-s', serial]
    identity = subprocess.check_output(adb + ['shell', '-T', 'getprop ro.product.model; getprop ro.boot.serialno'],
                                       timeout=8, text=True).splitlines()
    if identity != [binding['label'], serial]:
        raise SystemExit('Android did not report the expected tablet identity')

    def root_read(command):
        return subprocess.check_output(adb + ['exec-out', 'su -c ' + shlex.quote('set -e; ' + command)], timeout=15)

    # Look up the unlocked mapper by name, or via /data on builds that omit
    # the mapper symlink. The kernel-assigned dm number may change on reboot.
    mount = root_read("awk '$2==\"/data\" && $3==\"f2fs\" { print $1, $4 }' /proc/mounts").decode().splitlines()
    if len(mount) > 1:
        raise SystemExit('More than one F2FS mount is visible at /data')
    path, options = mount[0].split() if mount else ('/dev/block/mapper/userdata', '')
    if not re.fullmatch(r'/dev/block/(dm-\d+|mapper/userdata)', path):
        raise SystemExit('The /data source is not an expected Android device mapper path')
    mapper = root_read(f'readlink -f {shlex.quote(path)}').decode().strip()
    if not re.fullmatch(r'/dev/block/dm-\d+', mapper):
        raise SystemExit('The Android userdata mapper is unavailable')
    sysfs = '/sys/class/block/' + Path(mapper).name
    if root_read(f'ls -1 {sysfs}/slaves').decode().splitlines() != ['sda14']:
        raise SystemExit('The mapper does not directly cover the planned userdata partition')

    logical, size = map(int, root_read(f'blockdev --getss {mapper}; blockdev --getsize64 {mapper}').split())
    if logical != plan['logical_block_bytes'] or logical != BLOCK:
        raise SystemExit('The actual mapper sector size differs from the reviewed UFS geometry')
    start_512, length_512 = map(int, root_read('cat /sys/class/block/sda14/start /sys/class/block/sda14/size').split())
    original_bytes = (userdata['current_last_lba'] - userdata['first_lba'] + 1) * logical
    new_bytes = (userdata['planned_last_lba'] - userdata['first_lba'] + 1) * logical
    if start_512 * 512 != userdata['first_lba'] * logical or length_512 * 512 != size:
        raise SystemExit('The actual userdata partition and its mapper differ in placement or size')
    if new_bytes != userdata['planned_userdata_bytes'] or size not in (original_bytes, new_bytes):
        raise SystemExit('The actual userdata size is outside the reviewed partition plan')
    tool_digest = root_read('sha256sum /system/bin/resize.f2fs').decode().split()[0]
    if tool_digest != userdata['stock_resize_binary_sha256']:
        raise SystemExit('The tablet resize.f2fs binary differs from the reviewed version')
    data = root_read(f'dd if={mapper} bs={BLOCK} count=2 status=none')
    if len(data) != 2 * BLOCK:
        raise SystemExit('Both F2FS superblock copies were not read')
    geometry = superblock_geometry(data, SUPERBLOCK_OFFSET)
    if geometry != superblock_geometry(data, BLOCK + SUPERBLOCK_OFFSET) or geometry['filesystem_bytes'] > size:
        raise SystemExit('The two F2FS superblocks disagree or exceed the decrypted mapper')
    if geometry['filesystem_sector_bytes'] != logical:
        raise SystemExit('The F2FS sector size differs from the mapper sector size used by resize.f2fs')
    # Match the project's recovery helper's superblock requirements. Reading
    # symbols supplies evidence about this Android kernel, not recovery.
    primary, secondary = data[SUPERBLOCK_OFFSET:BLOCK], data[BLOCK + SUPERBLOCK_OFFSET:]
    features, = struct.unpack_from('<I', primary, 2180)
    shrink_symbols = root_read(
        "if [ -r /proc/kallsyms ]; then "
        "awk '$3 ~ /^f2fs_(ioc_)?resize_fs([.$].*)?$/ { print $3 }' /proc/kallsyms 2>/dev/null || :; fi"
    ).decode().splitlines()
    online_shrink = dict(
        identical_superblocks=primary == secondary,
        single_segment_sections=geometry['segments_per_section'] == 1,
        single_non_zoned_device=not primary[2201] and not (features & 2),
        data_mounted_read_write='rw' in options.split(','),
        checkpoints_enabled=bool(mount) and all(not option.startswith('checkpoint=disable')
                                               for option in options.split(',')),
        running_kernel_symbols=shrink_symbols,
    )
    result = dict(device=binding['label'], serial=serial, mapper=mapper, mapper_bytes=size,
                  mapper_sector_bytes=logical, data_mount_visible=bool(mount), f2fs=geometry,
                  resize_f2fs_target_sectors=new_bytes // logical, target_bytes=new_bytes,
                  existing_filesystem_fits_target=geometry['filesystem_bytes'] <= new_bytes,
                  online_shrink_preconditions=online_shrink,
                  resize_f2fs_sha256=tool_digest, partition_write_performed=False,
                  offline_resize_verified=False)
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
