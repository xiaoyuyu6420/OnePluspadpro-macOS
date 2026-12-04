#!/usr/bin/env python3
"""Start or resume observing a temporary OPD2404 firmware probe."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[1]
USB = Path('/sys/bus/usb/devices')
USB_ROUTE = re.compile(r'[0-9]+-[0-9]+(?:\.[0-9]+)*')
OBSERVATION_TIMEOUT = 'Observation ended without a verified return to Android'
# This tablet has taken almost four minutes to enumerate Fastboot after an
# Android reboot. The serial-bound getvar returns as soon as Fastboot appears.
FASTBOOT_DISCOVERY_SECONDS = 300


def read_handoff_log(adb, serial, path):
    command = f"""set -e
    [ "$(getprop ro.serialno)" = {shlex.quote(serial)} ]
    [ "$(readlink -f /dev/block/by-name/unixnu-boot)" = /dev/block/sda15 ]
    [ "$(blockdev --getsize64 /dev/block/sda15)" = 1073741824 ]
    point=$(mktemp -d /dev/pad-esp.XXXXXXXX)
    trap 'rmdir "$point"' EXIT
# Keep the diagnostic volume out of Android's shared mount tree.
toybox mount -o rprivate none /
    mount -t vfat -o ro,nosuid,nodev,noexec /dev/block/sda15 "$point"
    trap 'umount "$point"; rmdir "$point"' EXIT
    cat "$point/EFI/UniXNU/opd2404-uefi.log"
    """
    try:
        private_mount = 'toybox unshare -m sh -c ' + shlex.quote(command)
        result = subprocess.run(adb + ['shell', '-T', 'su -c ' + shlex.quote(private_mount)],
                                capture_output=True, check=True, timeout=12)
        if not result.stdout.strip():
            return 'The bound firmware log was empty'
        path.write_bytes(result.stdout)
    except (OSError, subprocess.SubprocessError) as error:
        return str(error)
    return None


def usb_state(port):
    try:
        return {key: (port / key).read_text().strip()
                for key in ('serial', 'idVendor', 'idProduct', 'product', 'devnum')}
    except FileNotFoundError:
        return {}


def is_crash_device(device, serial):
    return ((device.get('idVendor'), device.get('idProduct')) == ('05c6', '900e')
            and device.get('product', '').upper().endswith('_SN:' + serial.upper()))


def is_android_device(device, serial):
    return device.get('idVendor') == '22d9' and device.get('serial') == serial


def watchdog_recovery_started(route):
    unit = f'unixnupad-watchdog-recovery@{route}.service'
    try:
        result = subprocess.run(['systemctl', 'show', '--property=ActiveState', '--value', unit],
                                capture_output=True, text=True, check=True, timeout=3)
    except (OSError, subprocess.SubprocessError):
        return False
    return result.stdout.strip() in {'activating', 'active'}


def observe_route(route, serial, log_device):
    def belongs_to_tablet(device):
        return (device.get('serial') == serial or is_crash_device(device, serial)
                or (log_device and all(device.get(key) == value for key, value in log_device.items())))

    device = usb_state(USB / route)
    if belongs_to_tablet(device):
        return route, device
    # USB can move to the companion bus or another port while recovering.
    matches = []
    for port in USB.iterdir():
        if port.name == route or not USB_ROUTE.fullmatch(port.name):
            continue
        state = usb_state(port)
        if belongs_to_tablet(state):
            matches.append((port.name, state))
    if len(matches) == 1:
        return matches[0]
    return route, {}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--resume-from', type=Path, metavar='RESULT_JSON',
                        help='Observe a previously launched probe without rebooting or sending firmware')
    parser.add_argument('--seconds', type=int, default=110)
    parser.add_argument('--crash-table', action='store_true', help='Record the Sahara region index before recovery')
    parser.add_argument('--crash-uefi-log', action='store_true', help='Capture the fixed tablet UEFI log before recovery')
    args = parser.parse_args()
    image = args.image.resolve()
    manifest = json.loads(image.with_suffix('.json').read_text())
    with image.open('rb') as file:
        checksum = hashlib.file_digest(file, 'sha256').hexdigest()
    if checksum != manifest['image_sha256']:
        parser.error('Image does not match its manifest')
    if not 15 <= args.seconds <= 600:
        parser.error('Observation time must be 15 to 600 seconds')
    config = json.loads((ROOT / 'device.json').read_text())
    serial = config['adb_serial']
    if config['fastboot_serial'] != serial or serial in config['excluded_serials']:
        parser.error('The tablet Fastboot serial is not bound')
    log_device = manifest.get('usb_log')
    if log_device and log_device['serial'] != config['reserved_cdc_serial']:
        parser.error('Firmware log descriptor does not belong to the bound tablet')
    previous = None
    if args.resume_from:
        previous = json.loads(args.resume_from.read_text())
        if (previous.get('serial') != serial or previous.get('image_sha256') != checksum
                or not previous.get('bootloader_accepted') or not previous.get('observation_started_utc')
                or not previous.get('android_boot_id_before') or previous.get('android_boot_id_after')
                or previous.get('terminal') not in (None, OBSERVATION_TIMEOUT)
                or not USB_ROUTE.fullmatch(previous.get('port', ''))):
            parser.error('The receipt must identify an outstanding probe of this tablet and firmware')
    recovery_python = ROOT / '.cache/pad-recovery-venv/bin/python'
    if not recovery_python.is_file():
        recovery_python = Path(sys.executable)
    recovery_python = str(recovery_python)
    try:
        subprocess.run([recovery_python, '-c',
                        'from usb.backend.libusb1 import get_backend; raise SystemExit(get_backend() is None)'],
                       check=True, capture_output=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        parser.error('Automatic tablet recovery requires PyUSB and libusb before temporary boot')
    args.output.mkdir(parents=True, exist_ok=False)
    receipt = args.output / 'result.json'
    data = {'utc': datetime.now(timezone.utc).isoformat(), 'serial': serial,
            'image': str(image), 'image_sha256': checksum, 'partition_write_performed': False,
            'commands': [], 'usb': []}
    boot_files = manifest.get('ufs_gpt_read_check', {}).get('boot_files_after_valid_gpt')
    if boot_files:
        data['boot_filesystem_log_path'] = boot_files['log_path']

    def save():
        pending = receipt.with_suffix('.tmp')
        pending.write_text(json.dumps(data, indent=2) + '\n')
        pending.replace(receipt)

    def call(command, timeout):
        try:
            result = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
            row = {'exit_code': result.returncode, 'stdout': result.stdout, 'stderr': result.stderr}
        except subprocess.TimeoutExpired as exc:
            row = {'exit_code': None, 'stdout': (exc.stdout or b'').decode(errors='replace'),
                   'stderr': (exc.stderr or b'').decode(errors='replace')}
        data['commands'].append({'argv': command, **row})
        save()
        return row

    adb, fastboot = ['adb', '-s', serial], ['fastboot', '-s', serial]
    identity_args = ['shell', '-T', 'getprop ro.product.model; getprop ro.boot.serialno; '
                     'getprop sys.boot_completed; cat /proc/sys/kernel/random/boot_id']
    if previous:
        route = previous['port']
        data.update(port=route, android_boot_id_before=previous['android_boot_id_before'],
                    bootloader_accepted=True, resumed_from=str(args.resume_from))
        boot_time = datetime.fromisoformat(previous.get('boot_time_utc', previous['observation_started_utc']))
    else:
        before = call(adb + identity_args, 8)['stdout'].split()
        if len(before) != 4 or before[:3] != ['OPD2404', serial, '1']:
            raise SystemExit('Bound Android has not completed boot')
        data['android_boot_id_before'] = before[3]
        route = call(adb + ['get-devpath'], 8)['stdout'].strip().removeprefix('usb:')
        if not USB_ROUTE.fullmatch(route):
            raise SystemExit('Could not identify the tablet USB route')
        port = USB / route
        if usb_state(port).get('serial') != serial:
            raise SystemExit('The Android USB route does not belong to the tablet')
        data['port'] = route
        if call(adb + ['reboot', 'bootloader'], 8)['exit_code'] != 0:
            raise SystemExit('The tablet did not accept reboot-to-bootloader')
        began = time.monotonic()
        identity = call(fastboot + ['getvar', 'serialno'], FASTBOOT_DISCOVERY_SECONDS)
        data['fastboot_discovery_seconds'] = round(time.monotonic() - began, 2)
        if identity['exit_code'] != 0 or not re.search(r'(?m)^serialno:\s*' + re.escape(serial) + r'\s*$',
                                                     identity['stdout'] + identity['stderr']):
            data['terminal'] = 'Bound tablet did not answer Fastboot with its serial number'
            save()
            raise SystemExit(data['terminal'])
        if usb_state(port).get('serial') != serial:
            raise SystemExit('Fastboot route differs from the bound Android route')
        boot = call(fastboot + ['boot', str(image)], 45)
        data['bootloader_accepted'] = boot['exit_code'] == 0
        save()
        print(boot['stdout'] + boot['stderr'], end='', flush=True)
        if not data['bootloader_accepted']:
            raise SystemExit('Fastboot rejected the probe image')
        boot_time = datetime.now(timezone.utc)

    started = datetime.now(timezone.utc)
    start = time.monotonic()
    elapsed_before_observation = max(0, (started - boot_time).total_seconds())
    data.update(boot_time_utc=boot_time.isoformat(), observation_started_utc=started.isoformat())
    save()
    last = None
    tried_reset = False
    tried_log = False
    crash_observed_at = None
    while time.monotonic() - start < args.seconds:
        observed_route, device = observe_route(route, serial, log_device)
        if (observed_route, device) != last:
            elapsed = round(elapsed_before_observation + time.monotonic() - start, 2)
            data['usb'].append({'seconds_after_boot': elapsed, 'port': observed_route, 'device': device})
            last = observed_route, device
            save()
        if log_device and not tried_log and all(device.get(key) == value for key, value in log_device.items()):
            tried_log = True
            log = call([recovery_python, str(ROOT / 'scripts/pad_usb_firmware_log.py'), '--port', observed_route,
                        '--output', str(args.output / 'firmware-usb.log')], 17)
            if log['exit_code'] == 0:
                data['firmware_usb_log'] = json.loads(log['stdout'])
                save()
        if not tried_reset and is_crash_device(device, serial):
            if crash_observed_at is None:
                crash_observed_at = time.monotonic()
            # udev registers the crash device after the sysfs attributes appear.
            if not (args.crash_table or args.crash_uefi_log) and time.monotonic() - crash_observed_at < 2:
                time.sleep(.3)
                continue
            tried_reset = True
            data['sahara_seen'] = True
            if not (args.crash_table or args.crash_uefi_log) and watchdog_recovery_started(observed_route):
                data['sahara_recovery_service'] = f'unixnupad-watchdog-recovery@{observed_route}.service'
                save()
                print('Bound tablet crash mode. Waiting for the host watchdog recovery service.', flush=True)
                continue
            recovery = [recovery_python, str(ROOT / 'scripts/pad_sahara_recover.py'), '--port', observed_route,
                        '--output', str(args.output / 'sahara-reset.json')]
            if args.crash_table:
                recovery.append('--table')
            if args.crash_uefi_log:
                recovery.extend(['--uefi-log', str(args.output / 'uefi-log.bin')])
            result = call(recovery, 24 if args.crash_uefi_log else 18 if args.crash_table else 10)
            data['sahara_reset_acknowledged'] = result['exit_code'] == 0
            save()
            print('Bound tablet crash mode. ' + result['stdout'].strip(), flush=True)
        if is_android_device(device, serial):
            current = call(adb + identity_args, 7)['stdout'].split()
            if (len(current) == 4 and current[:3] == ['OPD2404', serial, '1']
                    and current[3] != data['android_boot_id_before']):
                data['android_boot_id_after'] = current[3]
                if data.get('boot_filesystem_log_path') == '/EFI/UniXNU/opd2404-uefi.log':
                    path = args.output / 'opd2404-uefi.log'
                    error = read_handoff_log(adb, serial, path)
                    if path.is_file():
                        data['boot_filesystem_log'] = path.name
                    elif error:
                        data['boot_filesystem_log_error'] = error
                data['terminal'] = 'Bound tablet returned to Android with a new boot ID'
                save()
                print(data['terminal'], flush=True)
                return
            time.sleep(1)
        else:
            time.sleep(.3)
    data['terminal'] = OBSERVATION_TIMEOUT
    save()
    raise SystemExit(data['terminal'])


if __name__ == '__main__':
    main()
