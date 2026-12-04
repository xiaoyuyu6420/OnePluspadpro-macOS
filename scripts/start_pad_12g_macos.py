"""Temporarily start the verified OPD2404 UFS installation from Android or OrangeFox."""
import argparse
import hashlib
import json
import re
import subprocess
import time
from datetime import datetime, timezone
from pathlib import Path
from types import SimpleNamespace

from install_pad_ufs import (LOCAL_SERIAL, LOCAL_STORAGE, add_boot_candidate_options, boot_candidate,
                             boot_content_identity, live_boot_matches, local_boot_guard, read_json,
                             require_local_plan, selected_boot_paths, validate_boot_image)
from prepare_pad_ufs_gpt import ROOT, PadRecoveryADB, require


def installed_boot(paths=None, carrier_image=None, *, storage=LOCAL_STORAGE, serial=LOCAL_SERIAL,
                   require_matching_boot=True):
    """Return the local Boot image, its installed receipt and the UEFI carrier after matching them."""
    local = storage.parent
    folder = storage / 'plan-100g'
    plan, split = require_local_plan(folder, storage=storage, serial=serial)
    receipt = read_json(storage / 'seed-install.json')
    require(receipt['serial'] == serial and receipt['gpt_sha256'] == split['gpt_sha256']
            and receipt.get('all_three_volumes_verified')
            and all(receipt['images'][name]['readback_verified']
                    for name in ('unixnu-boot', 'unixnu-root', 'unixnu-data')),
            'all three local macOS volumes need verified device readbacks')
    profile = receipt.get('boot_profile', 'gop')
    require(profile in ('gop', 'a750'), 'unrecognized installed local Boot profile')
    image, payload, kernel = boot_candidate(paths, graphics=profile == 'a750')
    _, digest, _ = validate_boot_image(image, payload, kernel, 'graphics-console-trace')
    require(payload['serial'] == serial and kernel['data_volume_uuid'].upper() == receipt['data_volume_uuid'],
            'candidate belongs to another tablet or Data volume')
    if require_matching_boot:
        require(digest == receipt['images']['unixnu-boot']['sha256']
                and kernel['kernel_sha256'] == receipt['boot_kernel_sha256'],
                'installed Boot and kernel do not match the candidate')
    carrier = carrier_image if carrier_image is not None else local / 'uefi/ufs-desktop/boot.img'
    record = read_json(carrier.with_name('boot.json'))
    boot_partition, = (partition for partition in plan['layout']['partitions']
                       if partition['name'] == 'unixnu-boot')
    data = carrier.read_bytes()
    require(data.startswith(b'ANDROID!') and len(data) == record['image_bytes']
            and hashlib.sha256(data).hexdigest() == record['image_sha256']
            and record['header_version'] == 4 and record['ramdisk_bytes'] == 0
            and record.get('bound_serial', '').lower() == serial.lower()
            and record.get('bound_partition_guid_in_dxe', '').lower() == boot_partition['guid'].lower()
            and record['boot_storage'] == 'UFS LUN 0' and record['handoff_watchdog']['mode'] == 'boot',
            'the temporary carrier differs from the local direct-UFS firmware')
    return SimpleNamespace(local=local, serial=serial, folder=folder, plan=plan, receipt=receipt, profile=profile,
                           image=image, payload=payload, kernel=kernel, digest=digest,
                           carrier=carrier, record=record)


def fastboot_identity(adb):
    """Return the bound fastboot command after the bootloader enumerates with the expected identity."""
    fastboot = ['fastboot', '-s', adb.serial]
    if subprocess.run(['adb', '-s', adb.serial, 'get-state'], capture_output=True, text=True).returncode == 0:
        adb.run('reboot', 'bootloader', timeout=15)
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        devices = subprocess.check_output(fastboot + ['devices'], text=True, timeout=8).splitlines()
        if any(line.split() == [adb.serial, 'fastboot'] for line in devices):
            break
        time.sleep(1)
    else:
        raise SystemExit('bound bootloader did not enumerate')
    for key, expected in [('serialno', adb.serial), ('product', 'pineapple'), ('current-slot', 'a'), ('unlocked', 'yes')]:
        reply = subprocess.check_output(fastboot + ['getvar', key], text=True, stderr=subprocess.STDOUT, timeout=10)
        require(re.search(rf'(?m)^(?:\(bootloader\)\s*)?{key}:\s*{re.escape(expected)}\s*$', reply),
                f'Fastboot {key} differs from the local tablet')
    return fastboot


def boot_folder(boot, name, **report):
    """Record a launch request under a new UTC boot folder."""
    moment = datetime.now(timezone.utc)
    trace = boot.local / 'boots' / moment.strftime('%Y%m%dT%H%M%SZ')
    trace.mkdir(parents=True, exist_ok=False)
    report.update(serial=boot.serial, requested_at=moment.isoformat(), carrier_sha256=boot.record['image_sha256'],
                  boot_volume_sha256=boot.digest, kernel_sha256=boot.kernel['kernel_sha256'], boot_profile=boot.profile)
    (trace / name).write_text(json.dumps(report, indent=2) + '\n')
    return trace


def boot_temporary(adb, boot):
    fastboot = fastboot_identity(adb)
    result = subprocess.run(fastboot + ['boot', str(boot.carrier)], capture_output=True, text=True, timeout=90)
    print(result.stdout + result.stderr)
    boot_folder(boot, 'fastboot.json', fastboot_returncode=result.returncode,
                fastboot_log=result.stdout + result.stderr, persistent_android_boot_written=False,
                macos_desktop_observed=False)
    result.check_returncode()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_boot_candidate_options(parser)
    parser.add_argument('--carrier', type=Path, help='Use a bound UEFI boot.img with its adjacent boot.json')
    args = parser.parse_args()
    paths = selected_boot_paths(parser, args)
    lock = LOCAL_STORAGE / 'seed-install.lock'
    with lock.open('x') as handle:
        handle.write(LOCAL_SERIAL + '\n')
    try:
        boot = installed_boot(paths, carrier_image=args.carrier)
        adb = PadRecoveryADB(LOCAL_SERIAL)
        mode = adb.run('get-state', capture_output=True, text=True).stdout.strip()
        require(mode in ('device', 'recovery'), 'the bound tablet must be in Android or OrangeFox')
        recovery = mode == 'recovery'
        guard, _, _ = local_boot_guard(adb, boot.folder, boot.plan, recovery=recovery)
        content = boot_content_identity(boot.image, boot.payload)
        require(live_boot_matches(adb, guard, content, recovery=recovery),
                'live Boot content differs from the requested candidate; install the matching image before restarting')
        boot_temporary(adb, boot)
    finally:
        lock.unlink()
    print('The bound bootloader accepted the temporary image. Waiting for a runtime observation.')


if __name__ == '__main__':
    main()
