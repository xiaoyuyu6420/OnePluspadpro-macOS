#!/usr/bin/python3
"""Compare A750 import and DPU scanout maintenance on the tablet's saved network."""
import os
import subprocess
import time

from desktop_phases import phase_report
from run_pad_associated_tiles import BASE, SERIAL, comp, qualify, read, receipt_matches
from select_pad_connected_desktop import qualify_pair
from stage_pad_associated_animation import PROFILE


def boot_on_saved_network(start, folder):
    comp.save(folder/'ap-observation.json', dict(serial=SERIAL, active=False, activated=False,
              authorized=False, leased_ipv4=False, icmp_reply=False, host_ap_started=False))
    return start()


def rate_result(folder, daily, result, prev):
    sample = result.get('candidate', {})
    if result['healthy_desktop'] and sample.get('qualified'):
        rated = qualify_pair(folder.name, daily.name)
        result['connected_desktop_qualified'] = rated['qualified']
        if rated['qualified']:
            result['connected_120_fps'] = rated['connected_120_fps']
            result['use_candidate'] = rated['connected_120_fps'] or (
                rated['full']['fps'] > prev['full']['fps'] and rated['best30']['fps'] >= prev['best30']['fps'])
            phase = phase_report(folder)
            comp.save(folder/'animation-phases.json', phase)
            if folder.name in ('connected-scanout-clean', 'connected-submit-read-worker',
                               'connected-rw-pin-snoop', 'connected-thermal-headroom'):
                trace = read(folder/'xnu/boot-trace.json')
                clocks = {row['sequence']: row['uptime_ms'] for row in trace['samples']}
                start, end = phase['window_markers_uptime_ms']
                direct_bytes = [row['scanout_clean_bytes'] for row in trace.get('presentation_time', [])
                                if start <= clocks[row['sample']] <= end and 'scanout_clean_bytes' in row]
                result['direct_scanout_clean_bytes'] = direct_bytes[-1] - direct_bytes[0] if len(direct_bytes) >= 2 else 0
                if result['direct_scanout_clean_bytes'] <= 0:
                    result['use_candidate'] = False
                if folder.name in ('connected-rw-pin-snoop', 'connected-thermal-headroom'):
                    observed = [int(row['fields']['rw_pin_snoop_bytes'])
                                for row in trace.get('a750_phases', {}).get('cache-ranges', [])
                                if clocks[row['sample']] <= end and 'rw_pin_snoop_bytes' in row['fields']]
                    result['rw_pin_snoop_bytes'] = max(observed, default=0)
                    if not result['rw_pin_snoop_bytes']:
                        result['use_candidate'] = False
                if folder.name == 'connected-thermal-headroom':
                    limits = [row['fields'] for row in trace.get('a750_phases', {}).get('cache-ranges', [])
                              if start <= clocks[row['sample']] <= end and 'warm_limited' in row['fields']]
                    for key in ('warm_limited', 'cooling'):
                        result[key] = int(limits[-1][key]) - int(limits[0][key]) if len(limits) >= 2 else 0
                    if not result['warm_limited'] and not rated['connected_120_fps']:
                        result['use_candidate'] = False
                if folder.name == 'connected-submit-read-worker':
                    ranges = [row['fields'] for row in trace.get('a750_phases', {}).get('cache-ranges', [])
                              if start <= clocks[row['sample']] <= end and 'worker_bytes' in row['fields']]
                    for key in ('worker_bytes', 'canceled_bytes'):
                        result[key] = int(ranges[-1][key]) - int(ranges[0][key]) if len(ranges) >= 2 else 0
                    if result['worker_bytes'] <= 0:
                        result['use_candidate'] = False
    comp.save(folder/'selection.json', result)
    return result


def main():
    current = BASE / 'connected-desktop-daily'
    prior = BASE / 'connected-read-import-snoop'
    stable = BASE / 'resident-read-import-snoop'
    candidate = BASE / 'connected-scanout-clean'
    worker = BASE / 'connected-submit-read-worker'
    normals = {BASE/'connected-submit-read-class': BASE/'resident-submit-read-class',
               candidate: BASE/'resident-scanout-clean', worker: BASE/'resident-submit-read-worker'}
    comp.HERE = comp.trial.HERE = candidate
    comp.STABLE = stable
    comp.PRIOR_RESTORE = current / 'boot-update.json'
    comp.SAVED_PROFILE = PROFILE
    comp.PAIRS = list(normals.items())
    comp.verify()
    prev = qualify_pair(prior.name, stable.name)
    selection = read(current / 'selection.json')
    if not prev['qualified'] or selection['selected'] != stable.name or not receipt_matches(stable, comp.PRIOR_RESTORE):
        raise ValueError('Currently installed daily package differs from the measured driver')
    comp.trial.record('waiting for current daily desktop to return', selected=stable.name)
    while True:
        if (current / 'fallback').exists():
            raise RuntimeError('Current daily required its recovery image')
        if read(current / 'return-status.json')['phase'] == 'selected daily desktop readback complete':
            break
        state = subprocess.check_output(['systemctl', 'show', 'unixnupad-connected-daily-5240e94c.service',
                                         '-p', 'ActiveState', '--value'], text=True).strip()
        if state not in ('active', 'activating', 'deactivating'):
            raise RuntimeError('Preceding boot owner stopped before it completed the readback')
        time.sleep(20)
    boot = read(current / 'xnu/boot-trace.json')
    if (boot['serial'] != '????????' or boot['panic'] or boot['token'] != read(stable/'payload-build.json')['boot_trace']['token']
            or not boot.get('desktop_scanout', {}).get('presented_after_unlock')):
        raise ValueError('Prior daily desktop readback incomplete')
    base_measure = comp.measure

    comp.wifi.with_local_ap = boot_on_saved_network

    def measure(folder):
        result = base_measure(folder, seconds=430, qualify=qualify)
        return rate_result(folder, normals[folder], result, prev)

    comp.measure = measure
    comp.trial.expect_android()
    comp.run.match_installed(stable)
    comp.main(initially_installed=stable)


if __name__ == '__main__':
    os.umask(0o077)
    try:
        main()
    except Exception as exc:
        comp.trial.record('stopped', reason=str(exc))
        raise
