#!/usr/bin/env python3
"""Compare the board's recorded-import GPU and Wi-Fi control, then restore one normal image."""
from pathlib import Path
import importlib.util
import os
import sys
import threading

from observe_pad_dhcp import BASE, CONTROL, SERIAL, adb_present, observe, read, receipt_matches

TRIAL = BASE/'sheng-recorded-imports'
NORMAL = BASE/'resident-sheng-recorded-imports'
PREVIOUS = BASE/'public-wifi-gpu-control'
STABLE = BASE/'resident-native'
CONTROL_NORMAL = BASE/'resident-wifi-short-get'
spec = importlib.util.spec_from_file_location('opd_connected', CONTROL/'after-retirement.py')
connected = importlib.util.module_from_spec(spec)
spec.loader.exec_module(connected)
comp = connected.comp
comp.HERE = comp.trial.HERE = TRIAL
comp.STABLE = STABLE
comp.PRIOR_RESTORE = PREVIOUS/'restore/boot-update.json'
comp.PAIRS = [(CONTROL, CONTROL_NORMAL), (TRIAL, NORMAL)]


class Stop:
    def __init__(self):
        self.event = threading.Event()

    def poll(self, milliseconds):
        return self.event.wait(milliseconds / 1000)


def verify():
    comp.verify()
    trace = read(PREVIOUS/'restore/xnu/boot-trace.json')
    image = read(STABLE/'payload-build.json')
    if (trace['serial'] != SERIAL or trace['token'] != image['boot_trace']['token']
            or trace['kernel_sha256'] != image['payload']['payload_kernel_sha256'] or trace['panic']
            or trace['cpu_latest']['user_online'] != 8 or trace['ram_latest']['page_bytes'] != 16384):
        raise RuntimeError('Prior physical restore identity or XNU evidence differs')
    if not receipt_matches(STABLE, comp.PRIOR_RESTORE):
        raise ValueError('Expected the read-back normal boot volume')
    a, b = (read(f/'host-verification.json') for f in (TRIAL, NORMAL))
    for key in ('kernel_sha256','scope_owner','guard_sha256','authenticated_bridge_sha256','turnip_sha256','metal_sha256'):
        if a[key] != b[key]:
            raise ValueError(f'Diagnostic and daily driver packages disagree on {key}')
    if a['scope_owner'] != 'recorded Vulkan command buffers' or not all(x['strict_link'] and x['all_fat_entries_verified'] for x in (a,b)):
        raise ValueError('Expected verified arm64e recorded-import images')


def scoped_deltas(trace, interval):
    times = {s['sequence']:s['uptime_ms'] for s in trace['samples']}
    points = [(times[row['sample']],row['fields']) for row in trace.get('a750_phases', {}).get('scoped-imports', [])
              if interval.get('start_ms') is not None and interval.get('end_ms') is not None
              and interval['start_ms'] <= times.get(row['sample'], -1) <= interval['end_ms']]
    if len(points) < 2:
        return dict(measured=False, samples=len(points))
    values = {k:int(points[-1][1][k])-int(points[0][1][k]) for k in ('submits','skipped_imports','acquires','write_handles')}
    return dict(measured=min(values.values()) >= 0, samples=len(points), **values)


def connected_desktop(result, trace, interval):
    association = result.get('corewlan_association', {})
    memory = trace.get('ram_latest', {})
    return (result.get('healthy_desktop') and result.get('candidate', {}).get('qualified')
            and interval['verified'] and memory.get('actual_bytes') == 15386443776
            and memory.get('outside_refused_pages') == 0
            and all(association.get(k) for k in ('framework_confirmed', 'driver_accepted',
                                                  'ap_authorized', 'dhcp', 'echo_reply')))


def continue_after_locked_control(folder, result, expected=CONTROL):
    if folder != expected:
        return False
    trace = read(folder/'xnu/boot-trace.json')
    image = read(folder/'payload-build.json')
    shot = trace.get('desktop_scanout', {})
    sessions = trace.get('desktop_sessions', [])
    pids = sessions[-1]['pids'] if sessions else {}
    return (trace.get('serial') == SERIAL and trace.get('token') == image['boot_trace']['token']
            and trace.get('kernel_sha256') == image['payload']['payload_kernel_sha256']
            and not trace['panic'] and not any(s['process'] == 'WindowServer' for s in trace['desktop_exits'])
            and trace.get('cpu_latest', {}).get('user_online') == 8
            and trace.get('ram_latest', {}).get('page_bytes') == 16384
            and result.get('usable_memory_bytes') == 15386443776
            and all(pids.get(k) for k in ('WindowServer', 'Finder', 'Dock'))
            and shot.get('console_state') == 'locked' and shot.get('non_black_pixels', 0) > 0)

def resume_control():
    archive = CONTROL/'paused-readback'
    state = read(TRIAL/'return-status.json')
    if state.get('phase') != 'paused by user':
        return STABLE
    if (state.get('installed_image') != CONTROL.name or state.get('next_gpu_image_installed') is not False
            or (TRIAL/'boot-update.json').exists() or (TRIAL/'restore').exists()):
        raise RuntimeError('Unexpected recorded image at resume')
    trace = read(archive/'xnu/boot-trace.json')
    image = read(CONTROL/'payload-build.json')
    if (trace['serial'] != SERIAL or trace['token'] != image['boot_trace']['token']
            or state['boot_volume_sha256'] != image['payload']['payload_sha256']
            or trace['kernel_sha256'] != image['payload']['payload_kernel_sha256']):
        raise RuntimeError('Interrupted physical trace does not match the control image')
    current_receipt = CONTROL/'boot-update.json'
    if not receipt_matches(CONTROL, current_receipt if current_receipt.exists() else archive/current_receipt.name):
        raise RuntimeError('Missing verified installation for the interrupted control')
    comp.run.match_installed(CONTROL)
    for name in ('boot-update.log','device','device.log','dhcp-messages.json','ap-observation.json',
                 'data-observation.json','boot-update.json'):
        old, kept = CONTROL/name, archive/name
        if old.exists():
            if kept.exists():
                raise RuntimeError(f'An interrupted attempt already has a second {name}')
            old.rename(kept)
    comp.save(archive/'pause.json',state)
    return CONTROL


def run():
    verify()
    comp.trial.expect_android()
    installed = resume_control()
    comp.run.match_installed(installed)
    basic_measure = comp.measure
    with_ap = comp.wifi.with_local_ap
    # This profile was used by the last stock desktop with a confirmed lease.
    last_profile = read(PREVIOUS/'ap-settings.json')
    control_rate = None

    def monitor(folder, receipt, output, stop, profile, resident):
        try:
            if resident:
                while adb_present():
                    if stop.poll(800):
                        return
            observe(folder, receipt, output, stop, profile, resident)
        except Exception as error:
            # Observation failure must not interrupt normal hardware recovery.
            comp.save(output.with_suffix('.error.json'), {'type':type(error).__name__})

    def monitored_ap(boot, folder):
        nonlocal last_profile
        profile = read(folder/'ap-settings.json')
        def on_ap():
            stop = Stop()
            thread = threading.Thread(target=monitor,args=(folder,folder/'boot-update.json',folder/'dhcp-messages.json',stop,profile,False))
            thread.start()
            try:
                return boot()
            finally:
                stop.event.set()
                thread.join()
        result = with_ap(on_ap,folder)
        access = read(folder/'ap-observation.json')
        if all(access.get(key) for key in ('authorized', 'leased_ipv4', 'icmp_reply')):
            last_profile = profile
        return result

    def measure(folder):
        nonlocal control_rate
        result = basic_measure(folder)
        trace = read(folder/'xnu/boot-trace.json')
        interval = (connected.connected_interval(folder) if (folder/'data-observation.json').is_file()
                    else dict(verified=False, start_ms=None, end_ms=None, reason='Guest motion receipt unavailable'))
        result['association_during_animation'] = interval
        eligible = bool(connected_desktop(result, trace, interval))
        result['connected_desktop_qualified'] = eligible
        rate = result.get('candidate', {})
        at_target = eligible and all(rate[k]['latched'] + 1 >= rate[k]['ms'] * 120 / 1000
                                     for k in ('full', 'best30'))
        if folder == TRIAL:
            result['scoped_maintenance_during_animation'] = scoped_deltas(trace, interval)
            improved = (eligible and control_rate is not None and rate['full']['fps'] > control_rate['full']['fps']
                        and rate['best30']['fps'] >= control_rate['best30']['fps'])
            result['connected_control'] = control_rate
            result['connected_performance_improved'] = bool(improved) if eligible and control_rate else None
            result['use_candidate'] = bool(at_target or improved)
        else:
            if eligible:
                control_rate = rate
            # This control uses a different kernel from the installed resident.
            # Keep the proven resident unless its replacement earns promotion.
            result['use_candidate'] = bool(eligible and (at_target or result.get('performance_improved')))
        comp.save(folder/'selection.json', result)
        return result

    basic_resident = comp.trial.boot_resident
    def resident(folder, restored):
        # Start the AP after charge and serial-bound boot handoff, then cover the lease expiry.
        normal_boot = comp.run.boot
        stop = Stop()
        threads = []
        def with_resident_ap(out, seconds):
            if not threads:
                thread = threading.Thread(target=monitor,args=(folder,restored/'boot-update.json',restored/'dhcp-messages.json',stop,last_profile,True))
                threads.append(thread)
                thread.start()
            return normal_boot(out,seconds)
        comp.run.boot = with_resident_ap
        try:
            return basic_resident(folder,restored)
        finally:
            comp.run.boot = normal_boot
            stop.event.set()
            for thread in threads:
                thread.join()
    comp.wifi.with_local_ap = monitored_ap
    comp.measure = measure
    comp.trial.boot_resident = resident
    comp.main(continue_after=continue_after_locked_control, initially_installed=installed)


if __name__ == '__main__':
    os.umask(0o077)
    if sys.argv[1:] == ['--verify']:
        verify()
    elif not sys.argv[1:]:
        try:
            run()
        except Exception as error:
            comp.trial.record('stopped', reason=str(error))
            raise
    else:
        sys.exit('Expected --verify or no arguments')
