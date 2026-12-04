"""Restore the recorded OrangeFox image on the bound OPD2404."""

import argparse
import hashlib
import subprocess
import time

from install_pad_ufs import LOCAL_SERIAL, read_json
from prepare_pad_ufs_gpt import ROOT, PadRecoveryADB, recovery_version, require
from start_pad_12g_macos import fastboot_identity


RECOVERY_BYTES = 104857600
RECOVERY_TARGET = '/dev/block/sde28'


def restore():
    saved = read_json(ROOT / 'private/caihong-12g/recovery-persistence.json')
    require(saved['serial'] == LOCAL_SERIAL, 'the recorded OrangeFox image belongs to a different tablet')
    installed = saved['recovery_a_readback']
    image = ROOT / 'out/caihong-12g/recovery/OrangeFox-R12.0-Unofficial-caihong.img'
    with image.open('rb') as source:
        digest = hashlib.file_digest(source, 'sha256').hexdigest()
    require(image.stat().st_size == RECOVERY_BYTES and digest == installed,
            'the local OrangeFox image is not the one read back from this tablet')
    adb = PadRecoveryADB(LOCAL_SERIAL)
    fastboot = fastboot_identity(adb)
    subprocess.run(fastboot + ['flash', 'recovery_a', str(image)], check=True, timeout=300)
    subprocess.run(fastboot + ['reboot'], check=True, timeout=30)
    deadline = time.monotonic() + 300
    while time.monotonic() < deadline:
        state = subprocess.run(['adb', '-s', adb.serial, 'get-state'], capture_output=True, text=True,
                               timeout=10).stdout.strip()
        if state == 'recovery':
            break
        if state == 'device' and adb.shell('getprop sys.boot_completed') == '1':
            adb.run('reboot', 'recovery', timeout=15)
            break
        time.sleep(2)
    else:
        raise SystemExit('the bound tablet did not come back after the restore')
    deadline = time.monotonic() + 300
    while time.monotonic() < deadline:
        try:
            if adb.shell('getprop ro.orangefox.boot; getprop init.svc.adbd') == '1\nrunning':
                break
        except subprocess.CalledProcessError:
            pass
        time.sleep(2)
    else:
        raise SystemExit('OrangeFox did not finish starting')
    recovery_version(adb, decrypted=False)
    require(adb.shell('readlink -f /dev/block/by-name/recovery_a') == RECOVERY_TARGET and
            adb.shell(f'blockdev --getsize64 {RECOVERY_TARGET}') == str(RECOVERY_BYTES) and
            adb.shell(f'sha256sum {RECOVERY_TARGET}').split()[:1] == [installed],
            'recovery_a does not read back as OrangeFox')
    print('OrangeFox is restored in recovery_a and read back.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--restore-fastboot', action='store_true',
                        help='restore and verify the recorded OrangeFox image')
    args = parser.parse_args()
    if not args.restore_fastboot:
        parser.error('use start_pad_12g_macos.py for temporary macOS boot; pass --restore-fastboot to restore OrangeFox')
    restore()


if __name__ == '__main__':
    main()
