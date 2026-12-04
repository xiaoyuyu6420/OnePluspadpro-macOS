#!/usr/bin/env python3
"""Check, update Boot, or temporarily launch macOS on a provisioned OPD2404."""

import argparse
from pathlib import Path
import shutil
import subprocess

from pad_device_identity import CONFIG, ROOT, load_identity, validate_serial


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('check', 'boot', 'update-and-boot'))
    parser.add_argument('--boot-build', type=Path, required=True,
                        help='directory with boot.fat, payload-build.json and kernel-build.json')
    parser.add_argument('--carrier', type=Path, help='bound UEFI boot.img with adjacent boot.json')
    parser.add_argument('--storage', type=Path, default=ROOT / 'out/caihong-12g/storage',
                        help='local receipts and plan-100g directory for the installed layout')
    parser.add_argument('--device-config', type=Path, default=CONFIG, help='local device.json binding')
    parser.add_argument('--host-only', action='store_true', help='check local inputs without using USB')
    args = parser.parse_args()
    if args.host_only and args.action != 'check':
        parser.error('--host-only is available only with check')
    return args


def main():
    args = arguments()
    try:
        from install_pad_ufs import boot_content_identity, live_boot_matches, local_boot_guard, update_local_boot
        from prepare_pad_ufs_gpt import BoundPadADB, require
        from start_pad_12g_macos import boot_temporary, installed_boot
    except ModuleNotFoundError as error:
        if error.name in ('gpt', 'partition'):
            raise SystemExit('Check out the pinned UniXNU tree under sources/UniXNU. See INSTALL.md.') from error
        raise

    binding = load_identity(args.device_config)
    serial = validate_serial(binding.get('adb_serial'), binding)
    require(binding.get('label') == 'OPD2404' and binding.get('fastboot_serial') == serial,
            'device.json must bind both transports to the same OPD2404')
    storage = args.storage.resolve()
    build = args.boot_build.resolve()
    paths = tuple(build / name for name in ('boot.fat', 'payload-build.json', 'kernel-build.json'))
    carrier = (args.carrier or build / 'carrier' / 'boot.img').resolve()

    boot = installed_boot(paths, carrier, storage=storage, serial=serial,
                          require_matching_boot=args.action == 'boot')
    require(boot.record.get('loader_handoff_log_enabled') is False,
            'the carrier must disable UEFI handoff log writes to Boot FAT')
    require(boot.payload['cpu_count'] == boot.payload['configured_cpu_count'] == 8,
            'the candidate must describe the eight-core OPD2404 build')
    geometry = [(part['index'], part['name'], (part['end'] - part['start'] + 1) * 4096)
                for part in boot.plan['layout']['partitions']]
    require(geometry == [(15, 'unixnu-boot', 1 << 30), (16, 'unixnu-root', 17 << 30),
                         (17, 'unixnu-data', 82 << 30)], 'unexpected macOS volume layout')
    print('Local device binding, layout, Boot FAT, kernel and carrier verified.', flush=True)
    if args.host_only:
        return

    require(shutil.which('adb'), 'Android platform-tools adb is required on PATH')
    if args.action != 'check':
        require(shutil.which('fastboot'), 'Android platform-tools fastboot is required on PATH')
    adb = BoundPadADB(serial)
    device = adb.run('get-state', capture_output=True, text=True, timeout=10).stdout.strip()
    require(device == 'device', 'start this command with ColorOS running and USB debugging authorized')
    guard, _, _ = local_boot_guard(adb, boot.folder, boot.plan, recovery=False)
    content = boot_content_identity(boot.image, boot.payload)

    if args.action == 'check':
        matches = live_boot_matches(adb, guard, content, recovery=False)
        recorded = (boot.digest == boot.receipt['images']['unixnu-boot']['sha256']
                    and boot.kernel['kernel_sha256'] == boot.receipt['boot_kernel_sha256'])
        if matches and recorded:
            print('The live Boot FAT and its receipt match this candidate. Use boot to launch it.')
        elif matches:
            print('The Boot FAT matches but the receipt is stale. Use update-and-boot to refresh it.')
        else:
            print('The installed Boot FAT differs. Use update-and-boot to install this candidate.')
        return

    unlocked = adb.shell('getprop ro.boot.flash.locked')
    state = adb.shell('getprop ro.boot.vbmeta.device_state')
    require(unlocked != '1' and state != 'locked' and (unlocked == '0' or state == 'unlocked'),
            'ColorOS does not report an unlocked bootloader')
    if args.action == 'update-and-boot':
        update_local_boot(boot.folder, paths, storage=storage, adb=adb, allow_recovery=False)

    # The updater shares this lock. Read back the selected candidate again inside
    # the launch lock in case a different update won the race between operations.
    lock = storage / 'seed-install.lock'
    with lock.open('x') as handle:
        handle.write(serial + '\n')
    try:
        boot = installed_boot(paths, carrier, storage=storage, serial=serial)
        guard, _, _ = local_boot_guard(adb, boot.folder, boot.plan, recovery=False)
        require(live_boot_matches(adb, guard, content, recovery=False),
                'live Boot does not match the selected candidate; check it before restarting')
        boot_temporary(adb, boot)
    finally:
        lock.unlink()
    print('Fastboot accepted the temporary carrier. Check the tablet for the macOS desktop.')


if __name__ == '__main__':
    try:
        main()
    except (KeyError, OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        raise SystemExit(f'OPD2404: {error}') from error
