#!/usr/bin/env python3
"""Write and verify the three OPD2404 macOS images in the reviewed UFS layout."""

import argparse
import base64
import binascii
import hashlib
import json
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile
import uuid

from prepare_pad_ufs_gpt import GPT, ROOT, PadRecoveryADB, identity, recovery_version, require, snapshot


LOCAL_SERIAL = '!!!!!!!!'
LOCAL_STORAGE = ROOT / 'out/caihong-12g/storage'
BOOT_TARGET = '/dev/block/sda15'
BOOT_BYTES = 1 << 30
TRACE_BYTES = 1 << 20


def read_json(path):
    return json.loads(path.read_text())


def add_boot_candidate_options(parser):
    parser.add_argument('--boot-build', type=Path,
                        help='Use boot.fat, payload-build.json and kernel-build.json from an archived build')
    parser.add_argument('--boot-image', type=Path, help='Use this Boot FAT together with both supplied manifests')
    parser.add_argument('--boot-manifest', type=Path, help='Payload manifest for --boot-image')
    parser.add_argument('--kernel-manifest', type=Path, help='Kernel manifest for --boot-image')


def selected_boot_paths(parser, args):
    paths = (args.boot_image, args.boot_manifest, args.kernel_manifest)
    if any(paths) and (not all(paths) or args.boot_build):
        parser.error('--boot-image, --boot-manifest and --kernel-manifest must be supplied together, without --boot-build')
    if args.boot_build:
        return tuple(args.boot_build / name for name in ('boot.fat', 'payload-build.json', 'kernel-build.json'))
    return paths if all(paths) else None


def boot_candidate(paths, *, graphics=True):
    if paths:
        image, payload, kernel = paths
        return image, read_json(payload), read_json(kernel)
    return local_boot_candidate(graphics)


def partition_guard(adb, name, target, size, start_sector, boot_id, *, recovery):
    sysfs = f'/sys/class/block/{Path(target).name}'
    mode_check = ('[ "$(getprop ro.orangefox.boot)" = 1 ]' if recovery else
                  '[ "$(getprop ro.product.model)" = OPD2404 ] && [ "$(getprop sys.boot_completed)" = 1 ]')
    return (f'set -e; set -o pipefail; {mode_check} || exit 1; '
            f'[ "$(getprop ro.boot.serialno)" = {shlex.quote(adb.serial)} ]; '
            f'[ "$(cat /proc/sys/kernel/random/boot_id)" = {shlex.quote(boot_id)} ]; '
            f'[ "$(readlink -f /dev/block/by-name/{name})" = {target} ]; '
            f'[ "$(blockdev --getsize64 {target})" = {size} ]; '
            f'[ "$(cat {sysfs}/start)" = {start_sector} ]; '
            f'holders=$(ls {sysfs}/holders); [ -z "$holders" ]; '
            f'dev=$(cat {sysfs}/dev); '
            'mounted=$(awk -v dev="$dev" \'$3 == dev { print }\' /proc/self/mountinfo); [ -z "$mounted" ]; ')


def boot_content_identity(image, payload):
    trace = payload.get('boot_trace')
    if not trace:
        return BOOT_BYTES // 4096, None, payload['payload']['payload_sha256']
    prefix = BOOT_BYTES - TRACE_BYTES
    token = int(trace['token'], 16)
    require(trace['offset_bytes'] == prefix and trace['bytes'] == TRACE_BYTES and 0 < token < 1 << 64,
            'invalid reserved Boot trace geometry')
    header = struct.pack('<8sQ', b'PADBTINI', token)
    digest = hashlib.sha256()
    with image.open('rb') as source:
        for _ in range(prefix // TRACE_BYTES):
            block = source.read(TRACE_BYTES)
            require(len(block) == TRACE_BYTES, 'short Boot image while hashing the immutable FAT')
            digest.update(block)
        require(source.read(len(header)) == header, 'Boot image trace token differs from its manifest')
    return prefix // 4096, header, digest.hexdigest()


def live_boot_matches(adb, guard, content, *, recovery):
    blocks, header, expected = content
    wrap = (lambda command: command) if recovery else root_command
    digest = adb.shell(wrap(guard + f'dd if={BOOT_TARGET} bs=4096 count={blocks} status=none | sha256sum'))
    if digest.split()[:1] != [expected]:
        return False
    if header is None:
        return True
    # The root shell can translate LF even when adb does not allocate a PTY.
    command = guard + f'dd if={BOOT_TARGET} bs=4096 skip={blocks} count=1 status=none | base64'
    encoded = adb.shell(wrap(command))
    try:
        result = base64.b64decode(''.join(encoded.split()), validate=True)
    except (binascii.Error, ValueError):
        return False
    return len(result) == 4096 and result.startswith(header)


def native_boot_digest():
    record = read_json(ROOT / 'evidence/opd2404-native-apfs.json')
    digest = record['standard_install']['boot_sha256']
    require(isinstance(digest, str) and re.fullmatch(r'[0-9a-f]{64}', digest),
            'No OPD2404 Boot image is paired with a personalized, sealed native System.')
    return digest


def verify_device(adb, folder, f2fs_geometry=True):
    plan = read_json(folder / 'plan.json')
    saved = plan['identity']
    info = identity(adb, recovery_version)
    require(info['hardware_serial'] == adb.serial and
            all(info[key] == saved[key] for key in ('hardware_serial', 'raw', 'disk', 'sector', 'total_bytes', 'kernel')),
            'recovery device or kernel differs from the prepared plan')
    current = snapshot(adb, info)
    require(current.primary == (folder / 'gpt-primary.after').read_bytes() and
            current.backup == (folder / 'gpt-backup.after').read_bytes(), 'live GPT bodies differ from the completed split')
    layout = plan['layout']
    user = dict(index=14, name='userdata', start=layout['userdata_start'], end=layout['userdata_end'])
    partitions = [user, *layout['partitions']]
    require([(p['index'], p['name']) for p in partitions] ==
            [(14, 'userdata'), (15, 'unixnu-boot'), (16, 'unixnu-root'), (17, 'unixnu-data')],
            'unexpected OPD2404 partition layout')
    sizes = {}
    for part in partitions:
        name = part['name']
        node = f"sda{part['index']}"
        path = '/dev/block/' + node
        sysfs = '/sys/class/block/' + node
        size = (part['end'] - part['start'] + 1) * info['sector']
        require(adb.shell(f'readlink -f /dev/block/by-name/{name}') == path
                and int(adb.shell(f'cat {sysfs}/start')) * 512 == part['start'] * info['sector']
                and int(adb.shell(f'blockdev --getsize64 {path}')) == size,
                f'kernel partition view differs from GPT for {name}')
        if part['index'] != 14:
            require(not adb.shell(f'ls -1 {sysfs}/holders; grep -F "{path} " /proc/mounts || :'),
                    f'{name} is in use by recovery')
            sizes[name] = path, size
    helper = '/tmp/pad-f2fs-verify-' + uuid.uuid4().hex
    adb.push(folder / 'f2fs-shrink', helper)
    adb.shell(f'chmod 700 {helper}')
    f2fs = json.loads(adb.shell(f'{helper} probe {info["raw"]}'))
    if f2fs_geometry:
        require(f2fs['partition_bytes'] == layout['new_userdata_bytes'] and
                f2fs['blocks'] == plan['expected_blocks'] and f2fs['blocks'] <= plan['limit_blocks'],
                'mounted Android F2FS does not match the reviewed resized geometry')
    else:
        require(f2fs['partition_bytes'] == layout['new_userdata_bytes'] and 0 < f2fs['blocks'] <= plan['limit_blocks'],
                'Android F2FS exceeds the installed userdata partition')
    print(f"Verified both GPT copies, all partition ranges and Android F2FS ({f2fs['blocks']} blocks).", flush=True)
    return sizes, f2fs


def write_image(adb, image, target, size):
    command = (f'set -e; set -o pipefail; '
               f'[ "$(getprop ro.serialno)" = {shlex.quote(adb.serial)} ]; '
               f'[ "$(blockdev --getsize64 {target})" = {size} ]; '
               f'zstd -dc | dd of={target} bs=4M conv=notrunc,fsync')
    with subprocess.Popen(['zstd', '-1', '-T4', '-qc', str(image)], stdout=subprocess.PIPE) as encoder:
        try:
            adb.run('shell', '-T', command, stdin=encoder.stdout)
        finally:
            encoder.stdout.close()
        require(encoder.wait() == 0, f'compressing {image.name} failed')


def write_recovery_chunks(adb, path, name, record, size, start_sector, save):
    """Transfer independently compressed blocks with adb sync and record completed offsets."""
    target = record['target']
    length = record['bytes']
    chunk_size = (1024 if name == 'unixnu-data' else 256) << 20
    offset = record['written_bytes']
    require(0 <= offset <= length and (offset == length or offset % chunk_size == 0),
            'unexpected saved transfer offset')
    remote = '/tmp/caihong-seed-' + uuid.uuid4().hex
    adb.shell(f'mkdir -m 700 {remote}')
    try:
        with tempfile.TemporaryDirectory() as temporary, path.open('rb') as source:
            source.seek(offset)
            compressed = Path(temporary) / 'chunk.zst'
            while offset < length:
                count = min(chunk_size, length - offset)
                with compressed.open('wb') as output, subprocess.Popen(
                        ['zstd', '-1', '-T2', '-qc', f'--stream-size={count}'],
                        stdin=subprocess.PIPE, stdout=output) as encoder:
                    remaining = count
                    while remaining:
                        block = source.read(min(4 << 20, remaining))
                        require(block, 'short read from the host image')
                        encoder.stdin.write(block)
                        remaining -= len(block)
                    encoder.stdin.close()
                    require(encoder.wait() == 0, 'chunk compression failed')
                require(compressed.stat().st_size <= 270 << 20, 'compressed chunk exceeds recovery staging size')
                adb.run('push', '-Z', str(compressed), remote + '/chunk.zst', capture_output=True)
                command = (partition_guard(adb, name, target, size, start_sector, record['recovery_boot_id'],
                                           recovery=True) +
                           f'zstd -dc {remote}/chunk.zst | dd of={target} bs=1M '
                           f'seek={offset >> 20} conv=notrunc,fsync')
                adb.run('shell', command, capture_output=True)
                offset += count
                record['written_bytes'] = offset
                save()
                if offset == length or offset % (2 << 30) == 0:
                    print(f'{name}: {offset / (1 << 30):.2f} / {length / (1 << 30):.2f} GiB', flush=True)
    finally:
        # The directory has a unique name and contains only the transfer file.
        subprocess.run([adb.executable, '-s', adb.serial, 'shell',
                        f'rm -f {remote}/chunk.zst; rmdir {remote}'], capture_output=True, timeout=10)


def local_boot_candidate(graphics):
    local = ROOT / 'out/caihong-12g'
    if graphics:
        source = local / 'graphics'
        image = source / 'unixnu-boot.fat'
        kernel = read_json(source / 'kernel-build.json')
    else:
        source = local
        image = ROOT / 'out/ufs-100g/unixnu-boot.fat'
        kernel = read_json(source / 'direct-ufs-kernel-build.json')
    payload = read_json(source / 'direct-ufs-graphics-console-trace-build.json')
    require(payload['serial'] == LOCAL_SERIAL and kernel['gop_display_enabled'] and
            payload['cpu_count'] == payload['configured_cpu_count'] == 8,
            'boot payload does not match this tablet and its display')
    if graphics:
        require(kernel['a750_graphics_enabled'] and kernel['a750_gmu_firmware_enabled']
                and kernel['a750_client_vm_enabled'] and payload['payload']['gpu_addon_sha256']
                and payload['payload']['trust_cache_sha256'], 'Boot image lacks the recorded signed GPU runtime')
    return image, payload, kernel


def require_local_plan(folder, *, storage=LOCAL_STORAGE, serial=LOCAL_SERIAL):
    plan = read_json(folder / 'plan.json')
    split = read_json(storage / 'installed-layout.json')
    info = plan['identity']
    require(split['serial'] == info['hardware_serial'] == serial and split['verified_against_device'] and
            (info['disk'], info['sector'], info['total_bytes']) == ('/dev/block/sda', 4096, 251108786176),
            'the local split has no successful device readback')
    copies = [(folder / f'gpt-{side}.after').read_bytes() for side in ('primary', 'backup')]
    require(all(hashlib.sha256(copy).hexdigest() == split['gpt_sha256'][side]
                for side, copy in zip(('primary', 'backup'), copies)),
            'installation plan differs from the installed GPT')
    gpt = GPT(*copies, info['sector'], info['total_bytes'] // info['sector'])
    require(plan['layout']['partitions'] == [p for p in gpt.entries if p['index'] in (15, 16, 17)],
            'local plan does not describe the installed GPT partitions')
    return plan, split


def install_12g_volumes(folder):
    """Seed the previously empty System and Data partitions from OrangeFox."""
    local = ROOT / 'out/caihong-12g'
    plan, split = require_local_plan(folder)
    adb = PadRecoveryADB(LOCAL_SERIAL)
    sizes, f2fs = verify_device(adb, folder)
    root = read_json(local / 'root-image-build.json')
    data = read_json(local / 'data-image-build.json')
    inputs = read_json(local / 'storage/initial-images.json')
    require(root['adb_serial'] == adb.serial and root['destination_partition'] == 'unixnu-root'
            and inputs['unixnu-root']['sha256'] == root['image_sha256'], 'wrong System image')
    require(data['first_install'] and data['direct_ufs_partition'] and data['apfsck_exit_code'] == 0
            and data['apfs_volume_uuid_readback'] == data['volume_uuid']
            and data['image_bytes'] == sizes['unixnu-data'][1] == 82 << 30, 'wrong initial Data image')
    jobs = [('unixnu-root', ROOT / root['image'], root['image_bytes']),
            ('unixnu-data', ROOT / 'out/ufs-100g/unixnu-data.apfs', data['image_bytes'])]
    receipt = local / 'storage/seed-install.json'
    lock = receipt.with_suffix('.lock')
    # Keep an abandoned lock after an interrupted invocation for manual readback.
    with lock.open('x') as handle:
        handle.write(adb.serial + '\n')
    try:
        state = read_json(receipt) if receipt.exists() else dict(
            serial=adb.serial, gpt_sha256=split['gpt_sha256'], android_f2fs=f2fs,
            data_volume_uuid=data['volume_uuid'], images={})
        require(state['serial'] == adb.serial and state['gpt_sha256'] == split['gpt_sha256']
                and state['data_volume_uuid'] == data['volume_uuid'], 'receipt belongs to another installation')
        def save():
            temporary = receipt.with_suffix('.pending')
            temporary.write_text(json.dumps(state, indent=2) + '\n')
            temporary.replace(receipt)

        boot_id = adb.shell('cat /proc/sys/kernel/random/boot_id')
        parts = {part['name']: part for part in plan['layout']['partitions']}
        for name, path, length in jobs:
            target, size = sizes[name]
            expected = inputs[name]
            require(length == expected['bytes'] == path.stat().st_size and 0 < length <= size
                    and length % 4096 == 0, f'{name} length does not fit')
            previous = state['images'].get(name)
            if previous:
                require(previous['sha256'] == expected['sha256'] and previous['target'] == target
                        and previous['bytes'] == length, 'image changed since the previous write')
                if previous['readback_verified']:
                    continue
            with path.open('rb') as source:
                require(hashlib.file_digest(source, 'sha256').hexdigest() == expected['sha256'],
                        f'{name} changed since host verification')
            if not previous:
                if name == 'unixnu-data':
                    header = adb.run('exec-out', f'dd if={target} bs=4096 count=1 status=none',
                                     capture_output=True).stdout
                    require(len(header) == 4096 and header[32:36] != b'NXSB',
                            'an APFS Data container already exists; preserve it')
                require(adb.shell('getprop ro.boot.serialno') == adb.serial
                        and adb.shell('readlink -f /dev/block/by-name/' + name) == target
                        and adb.run('get-state', capture_output=True, text=True).stdout.strip() == 'recovery',
                        'tablet or partition changed')
                state['images'][name] = dict(target=target, bytes=length, sha256=expected['sha256'],
                                             recovery_boot_id=boot_id, written_bytes=0, readback_verified=False)
                save()
            record = state['images'][name]
            if record.get('written_bytes') != length:
                require(record.get('recovery_boot_id') == boot_id, 'inspect an interrupted transfer before resuming')
                print(f'Writing {name} to {target}.', flush=True)
                start_sector = parts[name]['start'] * plan['identity']['sector'] // 512
                write_recovery_chunks(adb, path, name, record, size, start_sector, save)
            print(f'Checking {name} on the tablet.', flush=True)
            digest = adb.shell(f'set -o pipefail; head -c {length} {target} | sha256sum').split()[0]
            require(digest == expected['sha256'], f'{name} readback mismatch; inspect before retrying')
            state['images'][name]['readback_verified'] = True
            save()
    finally:
        lock.unlink()


def root_command(command):
    return 'su -c ' + shlex.quote('set -e; ' + command)


def verify_boot_gpt(adb, folder):
    reviewed = read_json(ROOT / 'out/ufs-100g/split/reviewed/gpt-layout.json')

    for region, skip in (('primary', 0), ('backup', reviewed['backup_lba'])):
        expected = (folder / f'gpt-{region}.after').read_bytes()
        count = reviewed[f'{region}_blocks']
        command = f'dd if=/dev/block/sda bs=4096 skip={skip} count={count} status=none'
        actual = adb.run('exec-out', root_command(command), capture_output=True).stdout
        require(actual == expected, f'live {region} GPT differs from the installed layout')


def verified_boot_image(checkpoint, boot_build):
    manifest = f'direct-ufs-{checkpoint or "payload"}-build.json'
    if boot_build:
        payload = read_json(boot_build / 'payload-build.json')
        kext_fileset = read_json(boot_build / 'kernel-build.json')
        image = boot_build / 'boot.fat'
    else:
        payload = read_json(ROOT / 'evidence' / manifest)
        kext_fileset = read_json(ROOT / 'evidence/direct-ufs-kernel-build.json')
        image = Path(payload['boot'])
    return validate_boot_image(image, payload, kext_fileset, checkpoint, archived=bool(boot_build))


def validate_boot_image(image, payload, kext_fileset, checkpoint, *, archived=False):
    recorded_checkpoint = payload.get('checkpoint', 'early-mmu' if payload.get('early_mmu_check') else None)
    require(kext_fileset['mode'] == 'direct-ufs'
            and kext_fileset['mapping_complete'] and not kext_fileset['allow_missing']
            and not kext_fileset['missing'] and not kext_fileset['stubbed']
            and kext_fileset['selected_page_size'] == 16384
            and payload['payload']['payload_kernel_sha256'] == kext_fileset['kernel_sha256'],
            'Boot requires the linked direct-UFS 16 KiB kernel')
    bootstrap = payload.get('bootstrap', {})
    require((bootstrap.get('tg0'), bootstrap.get('tg1'), bootstrap.get('l2_block_bytes')) == (2, 1, 32 << 20),
            'Boot image lacks the linked OPD2404 16 KiB bootstrap record')
    require(payload.get('base_kernel_sha256', payload['payload']['kernel_sha256']) == kext_fileset['kernel_sha256']
            and (recorded_checkpoint == checkpoint or (archived and checkpoint is None and recorded_checkpoint == 'graphics-console-trace'))
            and (checkpoint or payload['payload']['payload_kernel_sha256'] == kext_fileset['kernel_sha256'])
            and not payload['android_ramdisk_included'] and not payload['data_ramdisk_included'], 'invalid Boot payload')
    with image.open('rb') as source:
        digest = hashlib.file_digest(source, 'sha256').hexdigest()
    size = 1 << 30
    require(image.stat().st_size == size and digest == payload['payload']['payload_sha256'],
            'Boot image differs from its manifest')
    return image, digest, payload


def local_boot_guard(adb, folder, plan, *, recovery):
    info = plan['identity']
    if recovery:
        live = identity(adb, lambda device: recovery_version(device, decrypted=False))
        require(live == info, 'recovery device or kernel differs from the prepared plan')
        current = snapshot(adb, live)
        require(current.primary == (folder / 'gpt-primary.after').read_bytes() and
                current.backup == (folder / 'gpt-backup.after').read_bytes(), 'live GPT differs from the installed split')
    else:
        require(adb.shell('getprop ro.product.model') == 'OPD2404' and
                adb.shell('getprop ro.boot.serialno') == adb.serial and
                adb.shell('getprop ro.boot.slot_suffix') == '_a' and
                adb.shell('getprop sys.boot_completed') == '1', 'bound Android is not ready')
        geometry = root_command(f'blockdev --getss {info["disk"]}; blockdev --getsize64 {info["disk"]}')
        require(adb.shell(geometry).split() == [str(info['sector']), str(info['total_bytes'])],
                'unexpected Android UFS geometry')
        for side in ('primary', 'backup'):
            expected = (folder / f'gpt-{side}.after').read_bytes()
            blocks = len(expected) // info['sector']
            offset = 0 if side == 'primary' else info['total_bytes'] // info['sector'] - blocks
            command = root_command(f'dd if={info["disk"]} bs=4096 skip={offset} count={blocks} status=none')
            result = adb.run('exec-out', command, capture_output=True).stdout
            require(result == expected, f'live {side} GPT differs from the installed layout')
    boot_id = adb.shell('cat /proc/sys/kernel/random/boot_id')
    part, = [p for p in plan['layout']['partitions'] if p['index'] == 15 and p['name'] == 'unixnu-boot']
    start = part['start'] * info['sector'] // 512
    require((part['end'] - part['start'] + 1) * info['sector'] == BOOT_BYTES, 'unexpected Boot partition size')
    return partition_guard(adb, part['name'], BOOT_TARGET, BOOT_BYTES, start, boot_id, recovery=recovery), start, boot_id


def write_android_boot(adb, image, guard, digest):
    remote = '/data/local/tmp/unixnu-boot-' + uuid.uuid4().hex + '.fat'
    try:
        adb.run('push', '-Z', str(image), remote)
        command = guard + (f'[ "$(stat -c %s {remote})" = {BOOT_BYTES} ]; '
                           f'[ "$(sha256sum {remote} | cut -d " " -f 1)" = {digest} ]; '
                           f'dd if={remote} of={BOOT_TARGET} bs=4M conv=notrunc,fsync status=none')
        adb.shell(root_command(command))
    finally:
        subprocess.run([adb.executable, '-s', adb.serial, 'shell', f'rm -f {remote}'],
                       capture_output=True, timeout=10)


def update_local_boot(folder, paths=None, *, graphics=True, storage=LOCAL_STORAGE, adb=None,
                      allow_recovery=True):
    """Update only unixnu-boot and record the candidate after physical readback."""
    adb = adb if adb is not None else PadRecoveryADB(LOCAL_SERIAL)
    plan, split = require_local_plan(folder, storage=storage, serial=adb.serial)
    image, payload, kernel = boot_candidate(paths, graphics=graphics)
    _, digest, _ = validate_boot_image(image, payload, kernel, 'graphics-console-trace')
    require(payload['serial'] == adb.serial and payload['cpu_count'] == payload['configured_cpu_count'] == 8,
            'Boot payload is for a different tablet or CPU configuration')
    content = boot_content_identity(image, payload)
    receipt = storage / 'seed-install.json'
    lock = receipt.with_suffix('.lock')
    with lock.open('x') as handle:
        handle.write(adb.serial + '\n')
    try:
        state = read_json(receipt)
        require(state['serial'] == adb.serial and state['gpt_sha256'] == split['gpt_sha256'] and
                state['data_volume_uuid'] == kernel['data_volume_uuid'].upper() and
                all(state['images'].get(name, {}).get('readback_verified') for name in ('unixnu-root', 'unixnu-data')),
                'Boot candidate does not match the verified System and Data installation')
        mode = adb.run('get-state', capture_output=True, text=True).stdout.strip()
        require(mode in ('device', 'recovery'), 'the bound tablet must be in Android or OrangeFox')
        recovery = mode == 'recovery'
        require(allow_recovery or not recovery, 'ColorOS stopped before the Boot update')
        guard, start, boot_id = local_boot_guard(adb, folder, plan, recovery=recovery)
        already_installed = live_boot_matches(adb, guard, content, recovery=recovery)
        if already_installed:
            print('The matching Boot candidate is already installed. Preserving its trace.', flush=True)
        else:
            if recovery:
                transfer = dict(recovery_boot_id=boot_id, target=BOOT_TARGET, bytes=BOOT_BYTES, written_bytes=0)
                write_recovery_chunks(adb, image, 'unixnu-boot', transfer, BOOT_BYTES, start, lambda: None)
            else:
                write_android_boot(adb, image, guard, digest)
            command = guard + f'sha256sum {BOOT_TARGET}'
            actual = adb.shell(command if recovery else root_command(command)).split()[0]
            require(actual == digest, 'updated Boot partition readback differs from the source image')
        previous = state['images'].get('unixnu-boot')
        if previous and previous.get('sha256') != digest:
            state.setdefault('previous_boots', []).append(dict(previous, kernel_sha256=state.get('boot_kernel_sha256')))
        scope = 'immutable-fat-and-trace-token' if already_installed and content[1] else 'full-partition-sha256'
        state['images']['unixnu-boot'] = dict(target=BOOT_TARGET, bytes=BOOT_BYTES, sha256=digest, written_bytes=BOOT_BYTES,
                                             readback_verified=True, readback_scope=scope, boot_id=boot_id)
        state['boot_kernel_sha256'] = kernel['kernel_sha256']
        state['boot_profile'] = 'a750' if kernel['a750_graphics_enabled'] else 'gop'
        state['all_three_volumes_verified'] = True
        temporary = receipt.with_suffix('.pending')
        temporary.write_text(json.dumps(state, indent=2) + '\n')
        temporary.replace(receipt)
    finally:
        lock.unlink()


def update_boot(adb, folder, checkpoint=None, boot_build=None):
    """Update the installed Boot partition from the bound Android session."""
    require(adb.run('get-state', capture_output=True, text=True).stdout.strip() == 'device'
            and adb.shell('getprop ro.product.model') == 'OPD2404'
            and adb.shell('getprop ro.serialno') == adb.serial
            and adb.shell('getprop sys.boot_completed') == '1', 'bound Android is not ready')
    artifact_dir = ROOT / 'out/ufs-100g'
    installed = read_json(artifact_dir / 'install.json')
    require(installed['complete'] and installed['serial'] == adb.serial, 'the UFS installation is incomplete')
    verify_boot_gpt(adb, folder)
    image, digest, payload = verified_boot_image(checkpoint, boot_build)
    size = 1 << 30
    target = '/dev/block/sda15'
    checks = (f'[ "$(getprop ro.serialno)" = {shlex.quote(adb.serial)} ]; '
              f'[ "$(readlink -f /dev/block/by-name/unixnu-boot)" = {target} ]; '
              f'[ "$(blockdev --getsize64 {target})" = {size} ]; '
              '[ "$(cat /sys/class/block/sda15/start)" = 780572672 ]; '
              '[ -z "$(ls /sys/class/block/sda15/holders)" ]; '
              'dev=$(cat /sys/class/block/sda15/dev); '
              '[ -z "$(awk -v dev="$dev" \'$3 == dev { print }\' /proc/self/mountinfo)" ]; ')
    print(f'Updating {target} for the verified OPD2404 Boot payload.', flush=True)
    command = root_command(checks + f'set -o pipefail; gzip -dc | dd of={target} bs=4M conv=notrunc,fsync')
    with subprocess.Popen(['gzip', '-1c', str(image)], stdout=subprocess.PIPE) as encoder:
        try:
            adb.run('shell', '-T', command, stdin=encoder.stdout)
        finally:
            encoder.stdout.close()
        require(encoder.wait() == 0, 'compressing the Boot image failed')
    actual = adb.shell(root_command(checks + f'sha256sum {target}')).split()[0]
    require(actual == digest, 'updated Boot partition readback differs from the source image')
    progress = dict(serial=adb.serial, target=target, bytes=size, readback_verified=True,
                    sha256=digest, kernel_sha256=payload['payload']['payload_kernel_sha256'], checkpoint=checkpoint)
    (artifact_dir / 'boot-update.json').write_text(json.dumps(progress, indent=2) + '\n')
    print('Updated Boot partition passed SHA-256 readback.', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('plan_directory', type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--verify-only', action='store_true', help='Check recovery and the completed split without writing images')
    mode.add_argument('--seed-12g-storage', action='store_true',
                      help='Write and read back the initial System and Data volumes of the 12 GB tablet')
    mode.add_argument('--install-12g-boot', action='store_true',
                      help='Install the local 16 KiB Boot image after System and Data have passed readback')
    mode.add_argument('--install-12g-graphics', action='store_true',
                      help='Install the local A750 Boot image with its matched signed driver')
    mode.add_argument('--update-boot', action='store_true', help='Update Boot from rooted Android and preserve Root and Data')
    add_boot_candidate_options(parser)
    probe = parser.add_mutually_exclusive_group()
    probe.add_argument('--checkpoint', choices=('cold-entry', 'after-vm', 'after-console', 'after-timebase',
                                                'before-vm-memory', 'after-vm-pages', 'after-kmem', 'after-kmem-startups',
                                                'after-vm-fault', 'after-vm-memory', 'after-iokit', 'before-interrupts',
                                                'after-screen', 'after-trust-cache', 'after-machine-lockdown',
                                                'before-iokit-matching', 'after-iokit-matching', 'before-kperf', 'before-bsd',
                                                'after-bsd-bufferinit', 'after-bsd-pmgr', 'after-bsd-iokit-time',
                                                'after-bsd-rtc-wait', 'bsd-pmgr-panic',
                                                'after-pmgr-original-load', 'before-pmgr-nub-create', 'after-pmgr-nub-create',
                                                'before-ufs-attach', 'after-ufs-attach', 'before-ufs-source-create',
                                                'after-ufs-source-create', 'before-ufs-host-bringup', 'after-ufs-host-bringup',
                                                'before-ufs-smmu', 'after-ufs-smmu', 'ufs-smmu-panic', 'ufs-smmu-conflict',
                                                'before-ufs-nop', 'after-ufs-nop', 'after-ufs-power-query',
                                                'after-ufs-wake', 'after-ufs-tur', 'after-ufs-poll-arg',
                                                'ufs-host-guard', 'ufs-host-return',
                                                'before-ufs-data-start', 'after-mobile-graphics-load',
                                                'before-ufs-gpt-read',
                                                'after-display-metaclasses', 'before-display-simd',
                                                'before-display-console-call', 'before-display-console', 'after-display-console',
                                                'display-synchronous-fault', 'display-startup-panic', 'boot-trace',
                                                'graphics-console-trace',
                                                'panic-format', 'panic-fault', 'panic-pc',
                                                'before-display-allocation',
                                                'after-display-allocation', 'after-early-display',
                                                'display-vtable', 'after-display-class-size', 'after-display-first-metacast',
                                                'before-display-init', 'after-display-init',
                                                'before-late-display', 'after-late-display',
                                                'before-root-selection',
                                                'before-root-mount', 'after-root-mount',
                                                'platform-configure',
                                                'platform-registered', 'platform-entry',
                                                'platform-uuid-crypto-state', 'platform-match-worker',
                                                'platform-probe-candidates', 'platform-start-candidate',
                                                'platform-selected-driver', 'platform-pm-entry',
                                                'platform-power-domain-start', 'after-platform-mapper',
                                                'after-platform-ranges', 'before-platform-install',
                                                'after-platform-install', 'before-platform-notify-init',
                                                'after-platform-notify-init', 'before-platform-notify-create',
                                                'after-platform-notify-create'),
                       help='Install the selected checkpoint payload on Boot')
    probe.add_argument('--early-mmu-check', action='store_const', const='early-mmu', dest='checkpoint',
                       help='Install the MMU checkpoint payload on Boot')
    probe.add_argument('--pre-mmu-check', action='store_const', const='pre-mmu', dest='checkpoint',
                       help='Install the checkpoint immediately before enabling the MMU')
    probe.add_argument('--bootstrap-tables-check', action='store_const', const='bootstrap-tables', dest='checkpoint',
                       help='Install the checkpoint after constructing the bootstrap tables')
    probe.add_argument('--before-table-clear-check', action='store_const', const='before-table-clear', dest='checkpoint',
                       help='Install the checkpoint before the first write to the table pool')
    probe.add_argument('--kernel-entry-check', action='store_const', const='kernel-entry', dest='checkpoint',
                       help='Install the kernel entry checkpoint payload on Boot')
    args = parser.parse_args()
    paths = selected_boot_paths(parser, args)
    if args.checkpoint and not args.update_boot:
        parser.error('The entry-checkpoint payload requires --update-boot')
    if paths and (not args.update_boot or args.checkpoint):
        parser.error('a Boot candidate requires --update-boot with the unmodified kernel')
    if args.seed_12g_storage:
        install_12g_volumes(args.plan_directory)
        return
    if args.install_12g_boot or args.install_12g_graphics:
        update_local_boot(args.plan_directory, graphics=args.install_12g_graphics)
        return
    plan = read_json(args.plan_directory / 'plan.json')
    serial = plan['identity']['hardware_serial']
    if args.update_boot and serial == LOCAL_SERIAL:
        if args.checkpoint:
            parser.error('the bound 12 GB tablet requires a matching graphics-console-trace candidate')
        update_local_boot(args.plan_directory, paths)
        return
    adb = PadRecoveryADB(serial)
    if args.update_boot:
        if paths and not args.boot_build:
            parser.error('a reference plan supports only the existing --boot-build archive layout')
        update_boot(adb, args.plan_directory, args.checkpoint, args.boot_build)
        return
    sizes, f2fs = verify_device(adb, args.plan_directory)
    if args.verify_only:
        return
    require(serial != LOCAL_SERIAL, 'use --seed-12g-storage or --update-boot for the bound 12 GB tablet')

    artifact_dir = ROOT / 'out/ufs-100g'
    receipt = artifact_dir / 'install.json'
    payload = read_json(ROOT / 'evidence/direct-ufs-payload-build.json')
    kernel = read_json(ROOT / 'evidence/direct-ufs-kernel-build.json')
    root = read_json(ROOT / 'evidence/userdata-image-build.json')
    data = read_json(artifact_dir / 'unixnu-data.apfs.json')
    require(not receipt.exists(), 'an installation has already started; inspect its recorded progress')
    require(kernel['gop_display_enabled'] and kernel['selected_page_size'] == 16384 and
            payload['payload']['payload_kernel_sha256'] == kernel['kernel_sha256'] and payload['cpu_count'] == 8 and
            not payload['android_ramdisk_included'] and not payload['data_ramdisk_included'] and
            data['direct_ufs_partition'] and data['volume_uuid'] == kernel['data_volume_uuid'],
            'payload evidence differs from the selected OPD2404 macOS build')
    jobs = [('unixnu-root', Path(payload['root']), root['image_sha256']),
            ('unixnu-data', Path(payload['data']), None),
            ('unixnu-boot', Path(payload['boot']), payload['payload']['payload_sha256'])]
    progress = dict(serial=adb.serial, android_f2fs=f2fs, images={}, complete=False)

    def save():
        temporary = receipt.with_suffix('.tmp')
        temporary.write_text(json.dumps(progress, indent=2) + '\n')
        temporary.replace(receipt)

    for name, image, expected_sha256 in jobs:
        target, size = sizes[name]
        length = image.stat().st_size
        expected_size = root['image_bytes'] if name == 'unixnu-root' else size
        require(length == expected_size and length % 4096 == 0 and 0 < length <= size,
                f'{image.name} has an unexpected size')
        print(f'Hashing {image.name} ({length / (1 << 30):.2f} GiB).', flush=True)
        with image.open('rb') as source:
            digest = hashlib.file_digest(source, 'sha256').hexdigest()
        require(expected_sha256 in (None, digest), f'{image.name} does not match its recorded digest')
        image_record = dict(target=target, bytes=length, sha256=digest, readback_verified=False)
        progress['images'][name] = image_record
        save()
        print(f'Writing {image.name} to {target}.', flush=True)
        write_image(adb, image, target, size)
        print(f'Verifying the {name} readback.', flush=True)
        actual = adb.shell(f'set -o pipefail; dd if={target} bs=4M iflag=count_bytes '
                           f'count={length} status=none | sha256sum').split()[0]
        require(actual == digest, f'{name} readback differs from the source image')
        image_record['readback_verified'] = True
        save()
    progress['complete'] = True
    save()
    print('The three OPD2404 UFS images match their on-device readbacks.', flush=True)


if __name__ == '__main__':
    main()
