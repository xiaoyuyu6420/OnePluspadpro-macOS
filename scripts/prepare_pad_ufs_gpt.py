#!/usr/bin/env python3
"""Prepare complete before/after GPT regions for the OPD2404 recovery flow."""

import argparse
import hashlib
import json
from pathlib import Path
import struct
import shlex
import sys
from types import SimpleNamespace
from uuid import UUID


ROOT = Path(__file__).resolve().parents[1]
DUAL_SYS = ROOT / 'sources/UniXNU/scripts/dual_sys'
sys.path.insert(0, str(DUAL_SYS))
from gpt import GPT, require
from partition import ADB, identity, prepare, snapshot

ORANGEFOX_PROPERTIES = {
    'ro.bootmode': 'recovery',
    'ro.boot.slot_suffix': '_a',
    'init.svc.recovery': 'running',
    'ro.orangefox.boot': '1',
    'ro.build.fox_id': '421ba5a3-ac7a-438a-b980-8b5728095b5a',
    'ro.orangefox.release.version': 'R12.0',
    'twrp.all.users.decrypted': 'true',
}
RECOVERY_BINARY_SHA256 = 'd899af60cd2c0b3ae660f200dc1e86c366aec9ad8da457ccffa9f0b4dedd96cf'


def recovery_guard(*, decrypted=True):
    checks = [f'[ "$(getprop {name})" = {shlex.quote(value)} ]'
              for name, value in ORANGEFOX_PROPERTIES.items()
              if decrypted or name != 'twrp.all.users.decrypted']
    checks.append(f'[ "$(sha256sum /system/bin/recovery | cut -d " " -f 1)" = {RECOVERY_BINARY_SHA256} ]')
    return ' && '.join(checks)


def recovery_version(adb, *, decrypted=True):
    require(adb.run('get-state', capture_output=True, text=True).stdout.strip() == 'recovery',
            'selected tablet is not in ADB recovery')
    require(adb.shell(recovery_guard(decrypted=decrypted) + ' && printf ready') == 'ready',
            'wrong recovery build or required Android /data decryption is missing')
    if decrypted:
        require(adb.shell('grep -w f2fs_ioc_resize_fs /proc/kallsyms'),
                'recovery kernel does not expose the F2FS resize handler')
    return 'OrangeFox R12.0'


def board_recovery_script():
    text = (DUAL_SYS / 'twrp.sh').read_text()
    guard = '[ -n "$(getprop ro.twrp.version)" ] || stop \'TWRP required\''
    require(text.count(guard) == 1, 'review the changed project recovery identity guard')
    return text.replace(guard, recovery_guard() + " || stop 'pinned, decrypted OPD2404 recovery required'")


class BoundPadADB(ADB):
    def __init__(self, serial):
        self.executable = 'adb'
        self.serial = serial


class PadRecoveryADB(BoundPadADB):
    def __init__(self, expected_serial='????????'):
        binding = json.loads((ROOT / 'device.json').read_text())
        require(expected_serial in ('????????', '!!!!!!!!') and
                binding['adb_serial'] == binding['fastboot_serial'] == expected_serial and
                expected_serial not in binding['excluded_serials'], 'Recovery plan and target tablet differ')
        super().__init__(binding['adb_serial'])


class PadSplitPlan(GPT):
    def __init__(self, live, primary, backup, layout):
        super().__init__(live.primary, live.backup, live.sector, live.total)
        self.new_primary = primary
        self.new_backup = backup
        self.layout = layout

    def split(self, requested, userdata_index):
        require(requested == 100 << 30 and userdata_index == 14, 'unexpected size or userdata index')
        return self.new_primary, self.new_backup, self.layout


def continue_after_resize(folder):
    plan = json.loads((folder / 'plan.json').read_text())
    remote = plan['remote']
    prefix = '/tmp/unixnu-dual-'
    nonce = remote.removeprefix(prefix)
    require(remote.startswith(prefix) and len(nonce) == 32 and all(c in '0123456789abcdef' for c in nonce),
            'invalid recovery bundle path')
    adb = PadRecoveryADB(plan['identity']['hardware_serial'])
    info = identity(adb, recovery_version)
    require(info == plan['identity'] and info['hardware_serial'] == adb.serial,
            'wrong recovery device or kernel')
    live = snapshot(adb, info)
    require(live.primary == (folder / 'gpt-primary.before').read_bytes() and
            live.backup == (folder / 'gpt-backup.before').read_bytes(), 'the original GPT is no longer present')
    path = folder / 'resume-gpt.sh'
    app = board_recovery_script()
    prelude, case, rest = app.partition('case "${1:-check}" in\n')
    offline = './f2fs-shrink offline '
    require(case and rest.count(offline) == 1, 'review changed upstream apply sequence')
    program = prelude + '''[ -d /tmp/unixnu-dual.lock ] && [ -d started ] || stop 'no resize operation to resume'
[ "$(cat stage)" = 'F2FS resize verified; GPT still original' ] || stop 'unexpected recovery stage'
[ "$(getprop sys.usb.state)" = adb ] || stop 'disable recovery MTP before resuming'
compare_gpt before
if awk '$2 == "/data" {found=1} END {exit !found}' /proc/mounts; then
    stop '/data was remounted after the completed resize'
fi
if awk -v dev="$MAPPED" '$1 == dev && $2 == "/sdcard" {found=1} END {exit !found}' /proc/mounts; then
    umount /sdcard || stop 'cannot unmount the recovery storage bind; GPT unchanged'
fi
''' + offline + rest.split(offline, 1)[1]
    path.write_text(program)
    adb.push(path, remote + '/resume-gpt.sh')
    checksum = hashlib.sha256(path.read_bytes()).hexdigest()
    command = f'cd {shlex.quote(remote)} && printf "%s  resume-gpt.sh\\n" {checksum} | sha256sum -c -'
    adb.run('shell', command + f' && sh {shlex.quote(remote)}/resume-gpt.sh')
    current = snapshot(adb, info)
    require(current.primary == (folder / 'gpt-primary.after').read_bytes() and
            current.backup == (folder / 'gpt-backup.after').read_bytes(), 'unexpected GPT readback; keep recovery running')
    print('Both GPT copies match the reviewed partition table.')


def stage_recovery(output, *, local_12g=False):
    if local_12g:
        from plan_pad_12g_storage import plan

        folder = plan().parent
        helper = folder / 'f2fs-shrink'
        expected_serial = '!!!!!!!!'
        disk = '/dev/block/sda'
        digest_key = 'sha256'
    else:
        folder = ROOT / 'out/ufs-100g/split/reviewed'
        helper = ROOT / 'out/ufs-100g/recovery/f2fs-shrink'
        expected_serial = '????????'
        digest_key = 'partition_table_sha256'
    reviewed = json.loads((folder / 'gpt-layout.json').read_text())
    if not local_12g:
        disk = reviewed['disk']
    regions = {}
    for name, digest in reviewed[digest_key].items():
        data = (folder / name).read_bytes()
        require(hashlib.sha256(data).hexdigest() == digest, f'{name} has changed')
        regions[name] = data
    adb = PadRecoveryADB(expected_serial)
    info = identity(adb, recovery_version)
    require(info['hardware_serial'] == reviewed['serial'] == adb.serial
            and info['raw'] == '/dev/block/sda14' and info['disk'] == disk
            and info['sector'] == reviewed['sector_bytes'] and info['total_bytes'] == reviewed['disk_bytes'],
            'wrong recovery device or UFS geometry')
    live = snapshot(adb, info)
    require(live.primary == regions['gpt-primary.before'] and live.backup == regions['gpt-backup.before'],
            'the live GPT no longer matches the reviewed plan')
    updated = GPT(regions['gpt-primary.after'], regions['gpt-backup.after'], live.sector, live.total)
    old_user = next(entry for entry in live.entries if entry['index'] == 14)
    user = next(entry for entry in updated.entries if entry['index'] == 14)
    partitions = [entry for entry in updated.entries if entry['index'] in (15, 16, 17)]
    require([entry['name'] for entry in partitions] == ['unixnu-boot', 'unixnu-root', 'unixnu-data']
            and sum(entry['end'] - entry['start'] + 1 for entry in partitions) * live.sector == 100 << 30,
            'reviewed GPT lacks the three 100 GiB installation entries')
    start, end = user['start'], user['end']
    layout = dict(userdata_index=14, userdata_start=start, userdata_end=end,
                  old_userdata_bytes=(old_user['end'] - old_user['start'] + 1) * live.sector,
                  new_userdata_bytes=(end - start + 1) * live.sector,
                  unixnu_start=partitions[0]['start'], unixnu_end=partitions[-1]['end'],
                  unixnu_bytes=100 << 30,
                  tail_gap_bytes=(live.h['last'] - partitions[-1]['end']) * live.sector,
                  partitions=partitions)
    gpt = PadSplitPlan(live, regions['gpt-primary.after'], regions['gpt-backup.after'], layout)
    args = SimpleNamespace(command='plan', size_gib=100, output=output, helper=helper)
    prepare(adb, args, info, gpt, recovery_script=board_recovery_script())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    recovery = parser.add_mutually_exclusive_group()
    recovery.add_argument('--stage-recovery', type=Path, metavar='OUTPUT',
                          help='Stage the project workflow in recovery before applying it')
    recovery.add_argument('--stage-12g-recovery', type=Path, metavar='OUTPUT',
                          help="Check the 12 GB tablet against its saved GPT and stage its 100 GiB plan in recovery RAM")
    recovery.add_argument('--continue-after-resize', type=Path, metavar='PLAN_DIRECTORY',
                          help='Complete an already verified resize stopped by the OrangeFox /sdcard bind mount')
    args = parser.parse_args()
    if args.stage_12g_recovery:
        stage_recovery(args.stage_12g_recovery, local_12g=True)
        return
    if args.stage_recovery:
        stage_recovery(args.stage_recovery)
        return
    if args.continue_after_resize:
        continue_after_resize(args.continue_after_resize)
        return
    binding = json.loads((ROOT / 'device.json').read_text())
    plan = json.loads((ROOT / 'evidence/ufs-100g-plan.json').read_text())
    require(plan['serial'] == binding['adb_serial'] == '????????'
            and plan['device'] == binding['label'] == 'OPD2404', 'wrong tablet or partition plan')
    require(plan['device_node'] == '/dev/block/sda' and plan['logical_block_bytes'] == 4096
            and plan['lun'] == 0, 'wrong UFS geometry')
    sector = plan['logical_block_bytes']
    total = 123786240
    folder = ROOT / 'out/ufs-100g/split'
    primary = (folder / 'gpt-primary-full.live').read_bytes()
    backup = (folder / 'gpt-backup.live').read_bytes()
    old = GPT(primary, backup, sector, total)
    expected = {}
    for entry in plan['gpt_host_artifacts']:
        path = ROOT / entry['file']
        data = path.read_bytes()
        require(hashlib.sha256(data).hexdigest() == entry['sha256'], f'{path.name} changed')
        expected[path.name] = data
    require(primary[:3 * sector] == expected['original-gpt-primary.bin'], 'live primary GPT changed')
    require(backup[:sector] + backup[-sector:] == expected['original-gpt-secondary.bin'],
            'live backup GPT changed')
    new_primary = expected['planned-gpt-primary.bin'] + primary[3 * sector:]
    secondary = expected['planned-gpt-secondary.bin']
    new_backup = secondary[:sector] + backup[sector:-sector] + secondary[sector:]
    new = GPT(new_primary, new_backup, sector, total)
    require(primary[:sector] == new_primary[:sector] and old.h['guid'] == new.h['guid'],
            'planned GPT changes the disk identity')
    user = plan['android_userdata']
    require(next(item for item in old.entries if item['index'] == 14)['name'] == 'userdata',
            'partition 14 is not userdata')
    wanted = {part['gpt_partition_number']: part for part in plan['partitions']}
    require(set(wanted) == {15, 16, 17}, 'unexpected installation slots')
    require(sum(part['gib'] for part in wanted.values()) == 100, 'installation must use 100 GiB')
    for index in range(1, old.h['count'] + 1):
        start = (index - 1) * 128
        before = old.table[start:start + 128]
        after = new.table[start:start + 128]
        if index == 14:
            first, last = struct.unpack_from('<QQ', before, 32)
            require((first, last) == (user['first_lba'], user['current_last_lba']), 'userdata geometry changed')
            require(after == before[:40] + struct.pack('<Q', user['planned_last_lba']) + before[48:],
                    'unexpected userdata entry change')
        elif index in wanted:
            part = wanted[index]
            first, last, flags = struct.unpack_from('<QQQ', after, 32)
            name = after[56:].decode('utf-16-le').split('\0', 1)[0]
            require(before == bytes(128) and name == part['name'] and flags == 0
                    and after[:16] == UUID(part['gpt_type_guid']).bytes_le
                    and after[16:32] == UUID(part['gpt_partition_guid']).bytes_le
                    and (first, last) == (part['first_lba'], part['last_lba'])
                    and (last - first + 1) * sector == part['gib'] << 30,
                    f'unexpected installation entry {index}')
        else:
            require(after == before, f'unexpected change to partition entry {index}')

    output = folder / 'reviewed'
    output.mkdir(exist_ok=False, mode=0o700)
    checksums = {}
    for name, data in (('gpt-primary.before', primary), ('gpt-backup.before', backup),
                       ('gpt-primary.after', new_primary), ('gpt-backup.after', new_backup)):
        (output / name).write_bytes(data)
        checksums[name] = hashlib.sha256(data).hexdigest()
    report = dict(serial=binding['adb_serial'], disk=plan['device_node'], disk_bytes=total * sector,
                  sector_bytes=sector, primary_lba=0, primary_blocks=len(primary) // sector,
                  backup_lba=total - len(backup) // sector, backup_blocks=len(backup) // sector,
                  partition_table_sha256=checksums, resize_required=True, partition_write_performed=False)
    (output / 'gpt-layout.json').write_text(json.dumps(report, indent=2) + '\n')
    print(output / 'gpt-layout.json')


if __name__ == '__main__':
    main()
