#!/usr/bin/env python3
"""Stage the same AppKit animation on two GPU drivers using the saved WPA2 network."""
from pathlib import Path
import argparse
import os
import plistlib
import secrets
import shutil
import struct
import subprocess
import tempfile

from stage_pad_scoped_gpu import BASE, ROOT, ADDON, JOB, PAYLOAD, SPLIT_CLEAN_PROFILES, entries, inventory, read, sha, write_json, write_ufs_fat

CONTROL = 'associated-guarded'
TILES = 'associated-sheng-tiles'
PROFILE = BASE/'public-wifi-gpu-control/ap-settings.json'

# Both the guest and the independent AP observe the tablet's actual IPv4 traffic.
reach = '''[ "$(/usr/sbin/ipconfig getifaddr en0 2>/dev/null)" = 192.0.2.24 ] &&
    /sbin/ping -n -q -c 1 -W 1000 -S 192.0.2.24 192.0.2.1 >/dev/null 2>&1'''
wait = '''        connected=0
        for_second=0
        while [ "$for_second" -lt 165 ]; do
            if reachable; then connected=1; break; fi
            /bin/sleep 1
            for_second=$((for_second+1))
        done
        [ "$connected" -eq 1 ] || { echo corewlan-no-ipv4; exit 0; }
        echo corewlan-ipv4-before
'''
framework = """ObjC.import('CoreWLAN');
const client = $.CWWiFiClient.sharedWiFiClient;
const iface = client.interfaceWithName('en0');
if (!iface || iface.isNil()) throw Error('en0 unavailable');
const name = iface.interfaceName;
const interfaceName = typeof name === 'string' ? name : ObjC.unwrap(name);
if (interfaceName !== 'en0' || Number(iface.powerOn) !== 1 || Number(iface.serviceActive) !== 1) {
    throw Error('en0 unavailable');
}
console.log('corewlan-active-en0');
console.log('corewlan-ready-uptime ' + $.NSProcessInfo.processInfo.systemUptime);
$.NSRunLoop.currentRunLoop.runUntilDate($.NSDate.dateWithTimeIntervalSinceNow(18));
"""

def build(parent_name, name, configured_network=False, kernel_build=None, hold_display=False, wait_unlocked=False):
    parent, out = BASE/parent_name, BASE/name
    manifest, kernel, verified = [read(parent/p) for p in ('payload-build.json','kernel-build.json','host-verification.json')]
    fields = manifest['payload']
    replacement = None
    if kernel_build:
        selected = read(kernel_build)
        replacement = ROOT / selected['kernel']
        if (selected['selected_page_size'] != 16384 or not selected['mapping_complete']
                or selected['missing'] or selected['stubbed'] or not selected['wcn7850_stack_linked']
                or not selected['a750_scoped_imports'] or selected['adreno_revision'] != kernel['adreno_revision']
                or sha(replacement) != selected['kernel_sha256']):
            raise ValueError('The connected desktop requires the matching native Wi-Fi and GPU kernel')
        kernel = selected
    if sha(parent/'boot.fat') != fields['payload_sha256'] or not verified['all_fat_entries_verified']:
        raise ValueError('Source FAT does not match its manifest')
    if (out/'boot.fat').exists() or (out/'boot-update.json').exists():
        raise ValueError('The prepared image already exists')
    out.mkdir(mode=0o700, exist_ok=True)
    token = secrets.randbits(64) or 1
    runtime = read(Path(manifest['metal_runtime']))
    old_addon = ROOT/runtime['addon']['path']
    assert sha(old_addon) == fields['gpu_addon_sha256']
    addon = entries(old_addon)
    mode, content = addon[JOB]
    probe = reach
    if configured_network:
        template = read(BASE/'public-wifi-gpu-control/runtime.json')['addon']
        template_path = ROOT/template['path']
        assert sha(template_path) == template['sha256']
        mode, content = entries(template_path)[JOB]
        probe = '''local_addr=$(/usr/sbin/ipconfig getifaddr en0 2>/dev/null) || return 1
    case "$local_addr" in ""|169.254.*|0.0.0.0) return 1 ;; esac
    if [ "$local_addr" = 192.0.2.24 ]; then peer=192.0.2.1
    else peer=$(/usr/sbin/ipconfig getoption en0 router 2>/dev/null) || return 1; fi
    case "$peer" in ""|*[!0-9.]*) return 1 ;; esac
    /sbin/ping -n -q -c 1 -W 1000 -S "$local_addr" "$peer" >/dev/null 2>&1'''
    plist = plistlib.loads(content)
    args = plist['ProgramArguments']
    assert args[:2] == ['/bin/sh','-c'] and args[2].count('        /bin/sleep 9') == 1
    assert args[2].count('        exec /bin/launchctl') == 1
    args[2] = args[2].replace('echo launcher',f'echo launcher\necho corewlan-boot-token-{token:016x}\nreachable() {{\n{probe}\n}}')
    if hold_display and not wait_unlocked:
        # Limit the standard idle-sleep assertion to the benchmark process.
        # User-initiated locks and loginwindow authentication stay in effect.
        args[2] = args[2].replace('echo launcher\n',
                                  'echo launcher\n/usr/bin/caffeinate -di -w "$$" &\n', 1)
    start = wait
    if wait_unlocked:
        # IOService::updateConsoleUsers publishes this boolean at the registry root.
        # A restored session can switch back to locked a few seconds after Dock starts.
        start = '''        stable=0
        connected=0
        for_second=0
        while [ "$for_second" -lt 165 ]; do
            locked=$(/usr/sbin/ioreg -a -l -d 1 -p IOService |
                /usr/bin/plutil -extract IOConsoleLocked raw -expect bool -o - - 2>/dev/null) || locked=unknown
            if [ "$locked" = false ] && [ "$(/usr/bin/stat -f %u /dev/console)" = "$uid" ]; then
                stable=$((stable+1))
                if [ "$stable" -ge 10 ] && reachable; then connected=1; break; fi
            else
                stable=0
            fi
            /bin/sleep 1
            for_second=$((for_second+1))
        done
        [ "$connected" -eq 1 ] || { echo corewlan-no-unlocked-network-window; exit 0; }
        echo corewlan-console-unlocked
        echo corewlan-ipv4-before
'''
        if hold_display:
            start += '        /usr/bin/caffeinate -di -w "$$" &\n'
    args[2] = args[2].replace('        /bin/sleep 9\n', start).replace('        exec /bin/launchctl','        /bin/launchctl')
    args[2] = args[2].replace(' -e "$1"\n',' -e "$1"\n        if reachable; then echo corewlan-ipv4-after; fi\n        exit 0\n')
    old_marker = "try {\n    ObjC.import('CoreWLAN');"
    assert args[-1].count(old_marker) == 1 and args[-1].index('window-open') < args[-1].index(old_marker)
    args[-1] = framework + args[-1].split(old_marker)[0]
    assert 'corewlan-ipv4-after' in args[2] and 'uptime-end' in args[-1]
    addon[JOB] = mode, plistlib.dumps(plist)
    local_profile = read(PROFILE)
    assert not any(local_profile[k].encode() in v for _,v in addon.values() for k in ('psk','ssid'))
    write_json(out/'ap-settings.json',local_profile)
    dest = out/'addon.bin'
    ADDON['write'](dest,[(n,m,body) for n,(m,body) in addon.items()])
    assert entries(dest) == addon
    image = out/'boot.fat'
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        stage, check = (Path(tmp)/p for p in ('stage','readback'))
        for path in (stage,check): path.mkdir()
        subprocess.run(['mcopy','-s','-i',parent/'boot.fat','::/EFI',stage],check=True)
        before = inventory(stage)
        for suffix,key in (('','payload_kernel_sha256'),('.adt','adt_sha256'),('.trustcache','trust_cache_sha256'),('.gpuaddon','gpu_addon_sha256')):
            assert before[PAYLOAD+suffix] == fields[key]
        shutil.copyfile(dest,stage/(PAYLOAD+'.gpuaddon'))
        if replacement:
            shutil.copyfile(replacement, stage/PAYLOAD)
        adt = stage/(PAYLOAD+'.adt')
        data=bytearray(adt.read_bytes())
        for key,old,new in [('opd2404-desktop-window-seconds',155,320),('opd2404-capture-second',80,160)]:
            tag=struct.pack('<32sI',key.encode(),4); assert data.count(tag)==1
            pos=data.index(tag)+len(tag); assert struct.unpack_from('<I',data,pos)[0]==old
            struct.pack_into('<I',data,pos,new)
        tag=struct.pack('<32sI',b'random-seed',256);assert data.count(tag)==1
        pos=data.index(tag)+len(tag);data[pos:pos+256]=secrets.token_bytes(256);adt.write_bytes(data)
        expected=inventory(stage)
        changed = {PAYLOAD+'.gpuaddon',PAYLOAD+'.adt'}
        if replacement and before[PAYLOAD] != kernel['kernel_sha256']:
            changed.add(PAYLOAD)
        assert {n for n in expected if expected[n]!=before[n]} == changed
        assert expected[PAYLOAD] == kernel['kernel_sha256']
        write_ufs_fat(stage,image,'UNIXNUPAD',1024,token)
        subprocess.run(['mcopy','-s','-i',image,'::/EFI',check],check=True)
        assert inventory(check)==expected
    marker=manifest['boot_trace']
    with image.open('rb') as stream:
        stream.seek(marker['offset_bytes'])
        assert stream.read(marker['bytes'])==struct.pack('<8sQ',b'PADBTINI',token)+bytes(marker['bytes']-16)
    marker['token']=f'{token:016x}'
    fields.update(payload_sha256=sha(image),adt_sha256=expected[PAYLOAD+'.adt'],gpu_addon_sha256=sha(dest))
    manifest.update(boot=str(image),metal_runtime=str(out/'runtime.json'))
    if replacement:
        fields.update(kernel_sha256=expected[PAYLOAD], payload_kernel_sha256=expected[PAYLOAD], hardware_tested=False)
        manifest['base_kernel_sha256'] = expected[PAYLOAD]
        verified.update(kernel_sha256=expected[PAYLOAD], parent_kernel_sha256=before[PAYLOAD])
    runtime.update(addon=dict(path=str(dest.relative_to(ROOT)),sha256=sha(dest)),disposable_join=False,
                   measurement='The desktop animation starts after a bound IPv4 echo and a public en0 query.',
                   ipv4_peer='configured en0 router or the local comparison access point' if configured_network else 'local comparison access point')
    if hold_display:
        runtime['benchmark_idle_assertion'] = 'caffeinate -di, scoped to the temporary launcher'
    if wait_unlocked:
        runtime['session_condition'] = 'Same foreground UID with Dock and IOConsoleLocked=false for ten consecutive observations, followed by a fresh en0 gateway echo'
    write_json(out/'kernel-build.json',kernel)
    write_json(out/'payload-build.json',manifest)
    write_json(out/'runtime.json',runtime)
    verified.update(baseline=parent.name,boot_sha256=fields['payload_sha256'],all_fat_entries_verified=True,
                    independent_wpa2_identity=False,saved_network=True,hardware_measurement=None,boot_token=marker['token'],
                    identical_adt_except=['/chosen/random-seed','opd2404-desktop-window-seconds','opd2404-capture-second'])
    write_json(out/'host-verification.json',verified)
    print(name,fields['payload_sha256'],flush=True)

if __name__=='__main__':
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel-build', type=Path, help='Use an archived native board kernel with the selected GPU profile')
    parser.add_argument('--output-name', help='Write a fresh comparison under this name')
    parser.add_argument('--hold-display', action='store_true', help='Hold an idle-sleep assertion for the temporary animation')
    parser.add_argument('--wait-unlocked', action='store_true', help='Wait for the signed-in console to be unlocked before measuring')
    variants = parser.add_mutually_exclusive_group()
    variants.add_argument('--encode-arguments', action='store_true', help='Measure the repaired Metal driver on the connected Wi-Fi network')
    for name in ('read-import-snoop', 'submit-read-class', 'scanout-clean', 'submit-read-worker',
                 'rw-pin-snoop', 'thermal-headroom', 'scanout-boundaries', 'upstream-gpu-shaders', 'display-queue-cleanup',
                 *SPLIT_CLEAN_PROFILES):
        variants.add_argument('--' + name, dest='gpu_profile', action='store_const', const=name,
                              help='Run the configured-network animation on the ' + name + ' kernel')
    options = parser.parse_args()
    if (options.kernel_build or options.output_name or options.hold_display or options.wait_unlocked) and not options.gpu_profile:
        parser.error('Select a GPU profile when overriding its kernel or output')
    if options.gpu_profile:
        build(options.gpu_profile, options.output_name or 'connected-' + options.gpu_profile,
              configured_network=True, kernel_build=options.kernel_build, hold_display=options.hold_display,
              wait_unlocked=options.wait_unlocked)
    elif options.encode_arguments:
        build('sheng-encode-arguments', 'connected-encode-arguments', configured_network=True)
    else:
        build('public-wifi-gpu-control', CONTROL)
        build('sheng-turnip-tiles', TILES)
