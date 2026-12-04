#!/usr/bin/python3
"""Measure the guarded A750 driver and sheng tile changes on the same saved network."""
from pathlib import Path
import os
import subprocess
import sys
import time

from run_pad_recorded_gpu import BASE, PREVIOUS, SERIAL, STABLE, TRIAL, comp, connected, continue_after_locked_control, read, receipt_matches
from stage_pad_associated_animation import CONTROL, TILES

CONTROL = BASE / CONTROL
TILES = BASE / TILES
RESTORE = TRIAL / 'restore'
REPORT = TRIAL / 'radio-diagnosis/matched-windowserver-reports.json'
comp.HERE = comp.trial.HERE = TILES
comp.PAIRS = [(CONTROL, BASE/'resident-wifi-cache-ranges'), (TILES, BASE/'resident-sheng-turnip-tiles')]
comp.PRIOR_RESTORE = RESTORE/'boot-update.json'
comp.SAVED_PROFILE = PREVIOUS/'ap-settings.json'
gate = connected.gate
gate.UNIT = 'unixnupad-resumed-connected-9bc9598b.service'
gate.INVOCATION = '110a868bd135491e90d54cdead958e3f'


def verify():
    comp.verify()
    stable = read(STABLE/'payload-build.json')
    lease = read(RESTORE/'dhcp-messages.json')
    if not (receipt_matches(STABLE,comp.PRIOR_RESTORE) and lease['serial'] == SERIAL
            and lease['boot_sha256'] == stable['payload']['payload_sha256']
            and lease['resident'] and lease['lease']['authorized_echo_after_expiry']):
        raise ValueError('Physical saved-network baseline differs')
    for folder, normal in comp.PAIRS:
        bounded = read(folder/'payload-build.json')
        daily = read(normal/'payload-build.json')
        # Each diagnostic variant must actually use its daily driver and trust modules.
        bounded_runtime = read(Path(bounded['metal_runtime']))
        daily_runtime = read(Path(daily['metal_runtime']))
        if (bounded['payload']['trust_cache_sha256'] != daily['payload']['trust_cache_sha256']
                or bounded_runtime['plugin_metadata'] != daily_runtime['plugin_metadata']):
            raise ValueError('Normal GPU or trust package differs from the measured driver')
    left,right = (read(path/'host-verification.json') for path,_ in comp.PAIRS)
    if left['kernel_sha256'] != right['kernel_sha256'] or not right.get('turnip_sha256'):
        raise ValueError('Tile comparison must use one kernel and a verified Turnip build')


def wait_for_readback():
    gate.wait_for_control()
    if read(TRIAL/'return-status.json').get('phase') != 'resident readback complete':
        raise RuntimeError('Previous resident did not finish readback')
    trace = read(RESTORE/'xnu/boot-trace.json')
    image = read(STABLE/'payload-build.json')
    if (trace['serial'] != SERIAL or trace['token'] != image['boot_trace']['token']
            or trace['kernel_sha256'] != image['payload']['payload_kernel_sha256'] or trace.get('panic')):
        raise RuntimeError('Previous resident identity or health differs')
    comp.trial.record('waiting for read-only WindowServer crash collection')
    # The helper writes its report before unmounting. Wait for the actual reader to exit as well.
    helper = Path('/proc/1736412/stat')
    while True:
        try:
            fields = helper.read_text().split(') ', 1)[1].split()
        except FileNotFoundError:
            break
        if fields[0] == 'Z' or fields[19] != '36393118':
            break
        time.sleep(2)
    if not REPORT.is_file():
        comp.trial.expect_android()
        subprocess.run(['unshare','--mount','--propagation','private',sys.executable,
                        '.cache/pad-apfs-inspect/collect-pair-windowserver.py',str(TRIAL)],check=True)
    report = read(REPORT)
    previous = read(TRIAL/'xnu/boot-trace.json')
    pids = {v['pid'] for v in previous['desktop_exits'] if v['process']=='WindowServer' and v['namespace']==28 and v['reason']==261}
    if not pids or set(report['kernel_pids'])!=pids or report['boot']!=read(TRIAL/'radio-diagnosis/index.json')['ordered_boots'][-1]:
        raise RuntimeError('Crash readback does not identify the recorded driver')
    comp.trial.expect_android()
    comp.run.match_installed(STABLE)


def qualify(result, folder):
    image = read(folder/'payload-build.json')
    framework = read(folder/'data-observation.json').get('corewlan', [])
    token = 'corewlan-boot-token-' + image['boot_trace']['token']
    fresh = len([line for line in framework if line.startswith('corewlan-boot-token-')])==1 and token in framework
    guest = fresh and {'corewlan-ipv4-before','corewlan-active-en0','corewlan-ipv4-after'} <= set(framework)
    radio = connected.connected_interval(folder,'corewlan-ready-uptime')
    access = read(folder/'ap-observation.json')
    ap = access['serial']==SERIAL and all(access.get(k) for k in ('activated','authorized','leased_ipv4','icmp_reply'))
    result.update(association_during_animation=radio, guest_ipv4_before_and_after=guest,
                  ap_station_ipv4_verified=ap, use_candidate=False)


def run():
    verify()
    wait_for_readback()
    basic_measure = comp.measure
    control_rate = None

    def measure(folder):
        nonlocal control_rate
        result = basic_measure(folder, seconds=430, qualify=qualify)
        rate = result.get('candidate', {})
        eligible = bool(rate.get('qualified') and result.get('healthy_desktop')
                        and result['usable_memory_bytes']==15386443776
                        and result.get('association_during_animation', {}).get('verified')
                        and result.get('ap_station_ipv4_verified') and result.get('guest_ipv4_before_and_after')
                        and read(folder/'xnu/boot-trace.json').get('ram_latest', {}).get('outside_refused_pages')==0)
        target = eligible and all(rate[k]['latched']+1 >= rate[k]['ms']*.120 for k in ('full','best30'))
        improved = False
        if folder == CONTROL:
            if eligible:
                control_rate = {k:rate[k] for k in ('full','best30')}
        elif eligible and control_rate:
            improved = rate['full']['fps'] > control_rate['full']['fps'] and rate['best30']['fps'] >= control_rate['best30']['fps']
        result.update(connected_desktop_qualified=eligible, connected_120_fps=target,
                      matched_control=control_rate, use_candidate=bool(target or improved))
        comp.save(folder/'selection.json',result)
        return result

    comp.measure = measure
    comp.main(continue_after=lambda folder,result:continue_after_locked_control(folder,result,expected=CONTROL))


if __name__=='__main__':
    os.umask(0o077)
    if sys.argv[1:]==['--verify']:
        verify()
    elif not sys.argv[1:]:
        try:
            run()
        except Exception as error:
            comp.trial.record('stopped',reason=str(error))
            raise
    else:
        sys.exit('Expected --verify or no arguments')
