#!/usr/bin/env python3
"""Build a separate firmware-only image with the OPD2404 recovery deadline."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from uuid import UUID


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'sources/UniXNU/scripts'))
from unixnu import bootimg, cli, firmware
from unixnu.config import Context


UFS_DRIVER = 'Binaries/caihong/QcomPkg/Drivers/UFSDxe/UFSDxe-section-00.efi'
UFS_DRIVER_SHA256 = 'ba65b1f43bc0cd7a19acf114d28f93a547529a7ec250bffce77394a670b7b3b7'
CLOCK_DRIVER = 'Binaries/caihong/QcomPkg/Drivers/ClockDxe/ClockDxe-section-00.efi'
CLOCK_DRIVER_SHA256 = '3917a57e4b9967ad5f08d469c69e8f276f6f7733cb1bf87913d6d1944200ffc7'
CLOCK_DISPLAY_SAMPLE_CALLS = (0x7b88, 0x7c78, 0x7c90, 0x7cb8, 0x7ce4, 0x7d20,
                              0xa730, 0xa768, 0xa7a8, 0xa7c4, 0xa7dc, 0xa810,
                              0x7d3c, 0x7d50, 0x7d64)
PSCI_RESET = '''
    dsb sy
    movz w0, #9
    movk w0, #0x8400, lsl #16
    smc #0
1:  wfe
    b 1b
'''
WAIT_FOR_RESET = '''
    mrs x10, cntfrq_el0
    mrs x11, cntpct_el0
    madd x10, x9, x10, x11
3:  mrs x11, cntpct_el0
    cmp x11, x10
    b.lo 3b
''' + PSCI_RESET
UFS_ASSERT_DELAY = '''
    // Encode the generated constructor's original ASSERT line in the delay.
    sub w9, w1, #568
    cmp w9, #27
    b.hi 1f
    mov w10, #3
    udiv w11, w9, w10
    msub w9, w11, w10, w9
    cbnz w9, 1f
    add w9, w10, w11, lsl #1
    b 2f
1:  mov w9, #26
2:
''' + WAIT_FOR_RESET
UFS_STATUS_RESET = '''
    mov w8, #4
    cmp w0, #0
    csel w9, wzr, w8, eq
''' + WAIT_FOR_RESET
UFS_SENSE_RESET = '''
    ldrb w8, [x1, #0x21]
    ldrb w10, [x1, #0x22]
    orr w8, w10, w8, lsl #8
    mov w9, #2
    cmp w8, #3
    b.lo 5f
    ldrb w10, [x1, #0x23]
    and w10, w10, #0x7f
    cmp w10, #0x72
    b.lo 1f
    mov w9, #4
    cmp w10, #0x73
    b.hi 5f
    cmp w8, #8
    b.lo 5f
    ldrb w10, [x1, #0x24]
    mov w9, #6
    b 4f
1:  mov w9, #4
    cmp w10, #0x70
    b.lo 5f
    mov w9, #14
    cmp w8, #12
    b.lo 5f
    cmp w8, #18
    b.hi 5f
    ldrb w11, [x1, #0x25]
    cmp w10, #0x70
    mov w9, #16
    mov w8, #24
    csel w9, w9, w8, eq
    mov w10, w11
4:  and w10, w10, #0xf
    cmp w10, #6
    b.eq 5f
    add w9, w9, #2
    cmp w10, #2
    b.eq 5f
    add w9, w9, #2
    cmp w10, #5
    b.eq 5f
    add w9, w9, #2
5:
''' + WAIT_FOR_RESET
UFS_NOT_READY_RESET = '''
    ldrb w8, [x1, #0x21]
    ldrb w10, [x1, #0x22]
    orr w8, w10, w8, lsl #8
    mov w9, #76
    cmp w8, #14
    b.lo 5f
    ldrb w8, [x1, #0x2a]
    cmp w8, #6
    b.lo 5f
    ldrb w8, [x1, #0x23]
    and w8, w8, #0x7f
    cmp w8, #0x70
    b.ne 5f
    ldrb w8, [x1, #0x25]
    and w8, w8, #0xf
    cmp w8, #2
    b.ne 5f
    ldrb w8, [x1, #0x2f]
    cmp w8, #4
    b.ne 1f
    ldrb w8, [x1, #0x30]
    mov w9, #72
    cmp w8, #31
    b.hi 5f
    add w9, w8, #1
    lsl w9, w9, #1
    b 5f
1:  cmp w8, #0x3a
    mov w9, #70
    mov w10, #74
    csel w9, w9, w10, eq
5:
''' + WAIT_FOR_RESET
UFS_OPEN_FAILURES = {
    0xa418: 'return_from_0xa34c',
    0xa458: 'return_from_0xa3a8',
    0xa46c: 'return_from_0xb97c',
    0xa478: 'return_from_0xcc4c',
    0xa488: 'return_from_0xbbb4',
    0xa4a0: 'return_from_0xbaa8',
    0xa4ac: 'return_from_0xbcc8',
    0xa4b8: 'return_from_0xc6c8',
}
UFS_ASSERT = 0x6f70
UFS_OPEN_ERROR = 0xa41c
UFS_READY_ERROR = 0xba68
UFS_TRACE_STOPS = {
    'constructors': [(0x3c68, PSCI_RESET)],
    'boot-device': [(0x3ce8, PSCI_RESET), (0x3d60, '    mov w9, #4\n' + WAIT_FOR_RESET)],
    'hwio': [(0x3e14, PSCI_RESET), (0x3dc4, '    mov w9, #4\n' + WAIT_FOR_RESET)],
    'smmu': [(0x3e18, UFS_STATUS_RESET)],
    'host-init': [(0xa364, UFS_STATUS_RESET)],
    'device-descriptor': [(0x3e80, UFS_STATUS_RESET)],
    'open-failure': [(UFS_OPEN_ERROR, f'    b . - {UFS_OPEN_ERROR - UFS_ASSERT}\n')],
    'unit-ready': [(UFS_READY_ERROR, f'    mov w9, #0x5546\n    b . - {UFS_READY_ERROR + 4 - UFS_ASSERT}\n')],
    'sense-data': [(0xb150, UFS_SENSE_RESET)],
    'not-ready': [(0xb150, UFS_NOT_READY_RESET)],
}
UFS_TRACE_DELAYS = {
    'constructors': {'main': 0},
    'boot-device': {'ufs_boot_device': 0, 'other_boot_device': 4},
    'hwio': {'both_regions_mapped': 0, 'return_from_hwio_error': 4},
    'smmu': {'configuration_succeeded': 0, 'configuration_returned_error': 4},
    'host-init': {'host_initialization_succeeded': 0, 'host_initialization_returned_error': 4},
    'device-descriptor': {'device_information_succeeded': 0, 'device_information_returned_error': 4},
    'open-failure': {label: 2 + 2 * index for index, label in enumerate(UFS_OPEN_FAILURES.values())},
    'unit-ready': {'sense_decoder_error_651': 2, 'transport_error_652': 4,
                   'scsi_busy_653': 6, 'other_scsi_status_654': 8},
    'sense-data': {
        'length_below_three': 2, 'invalid_or_truncated_format': 4,
        'descriptor_unit_attention': 6, 'descriptor_not_ready': 8,
        'descriptor_illegal_request': 10, 'descriptor_other_key': 12,
        'fixed_length_outside_stock_bounds': 14,
        'fixed_unit_attention': 16, 'fixed_not_ready': 18,
        'fixed_illegal_request': 20, 'fixed_other_key': 22,
        'deferred_fixed_unit_attention': 24, 'deferred_fixed_not_ready': 26,
        'deferred_fixed_illegal_request': 28, 'deferred_fixed_other_key': 30,
    },
    'not-ready': {**{f'asc_04_ascq_{index:02x}': 2 + 2 * index for index in range(32)},
                  'asc_3a': 70, 'asc_04_ascq_above_1f': 72,
                  'other_asc': 74, 'unexpected_sense_header_or_key': 76},
}
UFS_EXTENDED_ASSERT_DELAYS = {'sense-data': 34, 'not-ready': 80}


MENU = '''version = 1

[boot]
timeout = 60
fallback_timeout = 60
connect_all = true
default = "reset"

[ui]
title = "OPD2404 UEFI probe"
logo = false
console = "graphics"

[[entry]]
id = "reset"
title = "Return to Android after 60 seconds"
type = "action"
action = "reset"

[[entry]]
id = "tools"
title = "Tools"
type = "action"
action = "tools"
'''


def pack(ctx, uefi, compression, header_version, target, out):
    ctx.board['bootimg']['image']['kernel_compression'] = compression
    ctx.board['bootimg']['image']['header_version'] = header_version
    with tempfile.TemporaryDirectory(prefix='opd2404-probe-') as directory:
        root = Path(directory)
        config, fat = root / 'unixnu.toml', root / 'payload.img'
        config.write_text(MENU)
        with fat.open('wb') as file:
            file.truncate(16 * 1024 * 1024)
        for command in (['mformat', '-i', fat, '-v', 'PADPROBE', '::'],
                        ['mmd', '-i', fat, '::/EFI', '::/EFI/UniXNU'],
                        ['mcopy', '-i', fat, config, '::/EFI/UniXNU/unixnu.toml']):
            subprocess.run(command, check=True)
        bootimg.build(ctx, uefi, firmware.fd_path(ctx, uefi, target),
                      ROOT / '.cache/firmware/caihong.dtb', fat, out)


def ufs_trace_fragments(stage, other_assert_delay=26):
    assertion = UFS_ASSERT_DELAY
    if stage == 'open-failure':
        # The original function keeps the last BL return address in x30
        # when it reaches the common error branch. Record which call failed.
        assertion = '1:  adr x8, 1b\n    sub x8, x30, x8\n'
        for address, label in UFS_OPEN_FAILURES.items():
            delay = UFS_TRACE_DELAYS[stage][label]
            assertion += f'    mov w9, #{delay}\n    mov w10, #{address - UFS_ASSERT}\n    cmp x8, x10\n    b.eq 4f\n'
        assertion += f'    mov w9, #{other_assert_delay}\n4:\n' + WAIT_FOR_RESET
    elif stage == 'unit-ready':
        # The TEST UNIT READY helper has four error classes at its shared
        # failure branch. The marker distinguishes that branch from ASSERT.
        assertion = '''
    mov w8, #0x5546
    cmp w9, w8
    b.ne 1f
    sub w8, w22, #651
    cmp w8, #3
    b.hi 1f
    add w9, w8, #1
    lsl w9, w9, #1
    b 2f
1:  mov w9, #26
2:
''' + WAIT_FOR_RESET
    elif stage in UFS_EXTENDED_ASSERT_DELAYS:
        assertion = f'    mov w9, #{UFS_EXTENDED_ASSERT_DELAYS[stage]}\n' + WAIT_FOR_RESET
    return [*UFS_TRACE_STOPS[stage], (UFS_ASSERT, assertion)]


def exception_fv_index(directory):
    names = {}
    for row in (directory / 'Guid.xref').read_text().splitlines():
        if not row.strip():
            continue
        identifier, name = row.split(maxsplit=1)
        names[UUID(identifier)] = name
    volume = (directory / 'FVMAIN.Fv').read_bytes()
    images = {}
    for row in (directory / 'FVMAIN.Fv.txt').read_text().splitlines():
        if row.startswith('0x'):
            offset, identifier = row.split()
            offset = int(offset, 16)
            guid = UUID(identifier)
            if volume[offset:offset + 16] != guid.bytes_le:
                raise SystemExit('The firmware volume map does not match its FFS headers')
            # EFI_FFS_FILE_HEADER.Type. Only loaded DXE images can own ELR.
            if guid in names and volume[offset + 18] in (0x05, 0x07, 0x08, 0x09):
                images[guid] = names[guid]
    priority = ['DxeCore', 'UFSDxe', 'DDRInfoDxe', 'TzDxeLA', 'ScmDxeCompat', 'PmicGlinkDxe',
                'UsbPwrCtrlDxe', 'UsbfnDwc3Dxe', 'XhciPciEmulationDxe', 'XhciDxe', 'UsbDeviceDxe',
                'UsbConfigDxe', 'UsbInitDxe', 'TsensDxe', 'LimitsDxe', 'UCDxe', 'SimpleFbDxe',
                'OplusProject', 'FeatureEnablerDxe', 'PILDxe', 'PILProxyDxe']
    ranked = sorted(images, key=lambda guid: priority.index(images[guid]) if images[guid] in priority else len(priority))
    if not 1 <= len(ranked) <= 103:
        raise SystemExit('The reviewed FVMAIN index does not fit the observation window')
    # Start beyond the longest GPT outcome (25 + 5 + 11 * 3 seconds).
    return {guid: (images[guid], 68 + 2 * index) for index, guid in enumerate(ranked)}


def assemble_firmware_text(name, original, text_end, fragments, padding):
    patched = bytearray(original)
    with tempfile.TemporaryDirectory(prefix='opd2404-firmware-') as directory:
        assembly = Path(directory) / 'variant.S'
        obj = assembly.with_suffix('.o')
        code = assembly.with_suffix('.bin')
        # This pinned PE's .text virtual and file offsets agree.
        for offset, instructions in fragments:
            assembly.write_text('.text\n' + instructions)
            subprocess.run(['aarch64-linux-gnu-as', '-o', obj, assembly], check=True)
            subprocess.run(['llvm-objcopy', '--only-section=.text', '-O', 'binary', obj, code], check=True)
            machine_code = code.read_bytes()
            end = offset + len(machine_code)
            if not 0x1000 <= offset < end <= text_end:
                raise SystemExit(f'{name} patch outside its pinned text section')
            if offset in padding and any(original[offset:end]):
                raise SystemExit(f'{name} added routine requires zero-filled text padding')
            patched[offset:offset + len(machine_code)] = machine_code
    return patched


def trace_clock_display(stock_clock):
    fragments = []
    padding = set()
    for index, call in enumerate(CLOCK_DISPLAY_SAMPLE_CALLS):
        instruction = int.from_bytes(stock_clock[call:call + 4], 'little')
        if instruction >> 26 != 0b100101:
            raise SystemExit(f'ClockDxe does not have a call at {call:#x}')
        displacement = instruction & 0x03ffffff
        if displacement & 0x02000000:
            displacement -= 0x04000000
        target = call + 4 * displacement
        trampoline = 0x1f900 + index * 0x60
        fragments.append((call, f'    bl . + ({trampoline} - {call})\n'))
        fragments.append((trampoline, f'''
    stp x29, x30, [sp, #-16]!
    bl . + ({target} - {trampoline + 4})
    movz w8, #0x9000
    movk w8, #0x0af0, lsl #16
    ldr w9, [x8]
    ldr w10, [x8, #4]
    movz w11, #{0x3000 + index * 16:#x}
    movk w11, #0x81cf, lsl #16
    movz w12, #{call:#x}
    stp w12, w9, [x11]
    str w10, [x11, #8]
    movz w8, #0xc004
    movk w8, #0x0af0, lsl #16
    ldr w9, [x8]
    str w9, [x11, #12]
    ldp x29, x30, [sp], #16
    ret
'''))
        padding.add(trampoline)
    call = 0xa6c8
    trampoline = 0x1ff00
    cleanup_trace = (ROOT / 'firmware/patches/opd2404-clock-trace-cleanup.S').read_text()
    fragments.extend([(call, f'    bl . + ({trampoline} - {call})\n'), (trampoline, cleanup_trace)])
    padding.add(trampoline)
    return assemble_firmware_text('ClockDxe', stock_clock, 0x20000, fragments, padding)


def clock_frame_observers(stock_clock, replacements):
    helper = 0x1fd00
    source = ROOT / 'firmware/patches/opd2404-clock-frame-sample.S'
    fragments = [(helper, source.read_text())]
    # The generic clock helpers are used again by storage and the loader.
    # Observe only call sites local to the early clock initialization.
    calls = (0x799c, 0x7a68, *CLOCK_DISPLAY_SAMPLE_CALLS, 0xa620, 0xa634)
    for index, call in enumerate(calls):
        instruction = int.from_bytes(stock_clock[call:call + 4], 'little')
        if instruction >> 26 != 0b100101:
            raise SystemExit(f'Expected ClockDxe initialization call at {call:#x}')
        displacement = ((instruction & 0x3ffffff) ^ 0x2000000) - 0x2000000
        target = replacements.get(call, call + 4 * displacement)
        stub = 0x1f900 + index * 0x20
        fragments.extend([(call, f'    bl . + ({stub} - {call})\n'), (stub, f'''
    stp x29, x30, [sp, #-16]!
    stp x0, x1, [sp, #-16]!
    bl . + ({target} - {stub + 8})
    bl . + ({helper} - {stub + 12})
    add sp, sp, #16
    ldp x29, x30, [sp], #16
    ret
''')])
    return fragments


def build_ufs_variant(ctx, uefi, fragments, fault_images=None, keep_display=False, trace_clock=False,
                      trace_frames=False, claim_scanout=False):
    # Reimport and verify the unit's pinned drivers before applying the variant.
    subprocess.run([sys.executable, ROOT / 'scripts/prepare_pad_firmware.py'], check=True,
                   env=dict(os.environ, UNIXNU_UEFI=str(uefi), UNIXNU_DEVICE=str(ROOT)))
    driver = uefi / UFS_DRIVER
    original = driver.read_bytes()
    if hashlib.sha256(original).hexdigest() != UFS_DRIVER_SHA256:
        raise SystemExit('UFSDxe differs from the reviewed OPD2404 firmware binary')
    patched = assemble_firmware_text('UFSDxe', original, 0x1e000, fragments, {0x1d800})

    clock = uefi / CLOCK_DRIVER
    if keep_display or trace_clock:
        stock_clock = clock.read_bytes()
        if hashlib.sha256(stock_clock).hexdigest() != CLOCK_DRIVER_SHA256:
            raise SystemExit('ClockDxe differs from the reviewed OPD2404 firmware binary')
    if trace_clock:
        patched_clock = trace_clock_display(stock_clock)
    elif keep_display:
        cleanup = 0xa6c8
        trampoline = 0x1ff00
        assembly = (ROOT / 'firmware/patches/opd2404-clock-keep-display.S').read_text()
        clock_fragments = [(cleanup, f'    bl . + ({trampoline} - {cleanup})\n'), (trampoline, assembly)]
        replacements = {}
        if claim_scanout:
            call, entry = 0x7d3c, 0x1fe00
            replacements[call] = entry
            clock_fragments.append((entry, (ROOT / 'firmware/patches/opd2404-clock-claim-scanout.S').read_text()))
            if not trace_frames:
                clock_fragments.append((call, f'    bl . + ({entry} - {call})\n'))
        if trace_frames:
            clock_fragments.extend(clock_frame_observers(stock_clock, replacements))
        padding = {offset for offset, _ in clock_fragments if offset >= 0x1f900}
        patched_clock = assemble_firmware_text('ClockDxe', stock_clock, 0x20000, clock_fragments, padding)

    header = uefi / 'Platforms/OnePlus/caihongPkg/Drivers/PadProbeResetDxe/PadProbeFaultImages.inc'
    ctx.args.skip_preflight = True
    try:
        if fault_images is not None:
            rows = []
            for guid, (_, seconds) in fault_images.items():
                low, middle, high, *_ = guid.fields
                tail = ', '.join(f'0x{byte:02x}' for byte in guid.bytes[8:])
                rows.append(f'  {{ {{ 0x{low:08x}, 0x{middle:04x}, 0x{high:04x}, {{ {tail} }} }}, {seconds} }},\n')
            header.write_text(''.join(rows))
        driver.write_bytes(patched)
        if keep_display or trace_clock:
            clock.write_bytes(patched_clock)
        cli.cmd_build(ctx)
    finally:
        driver.write_bytes(original)
        if keep_display or trace_clock:
            clock.write_bytes(stock_clock)
        if fault_images is not None:
            header.unlink(missing_ok=True)
    return hashlib.sha256(patched).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel-compression', choices=('gzip', 'none'), default='gzip')
    parser.add_argument('--header-version', type=int, choices=(3, 4), default=4)
    parser.add_argument('--target', choices=('DEBUG', 'RELEASE'), default='DEBUG')
    parser.add_argument('--output', type=Path, help='Output boot image path')
    parser.add_argument('--usb-log', action='store_true', help='Build the private USB log-and-reset firmware')
    parser.add_argument('--ufs-boot', action='store_true', help='Build the firmware carrier for the internal UFS boot partition')
    parser.add_argument('--charger-adsp', action=argparse.BooleanOptionalAction, default=None,
                        help='Start the stock charging ADSP at handoff (default for a regular UFS desktop boot)')
    parser.add_argument('--ufs-entry-trace', nargs='?', const='constructors', choices=UFS_TRACE_STOPS,
                        help='Trace a stage of stock UFSDxe initialization')
    parser.add_argument('--ufs-read-check', action='store_true', help='Read the UFS GPT header and entries at the firmware deadline')
    parser.add_argument('--ufs-early-gpt', action='store_true', help='Read the GPT when the matching UFS Block I/O protocol appears')
    parser.add_argument('--ufs-gop-check', action='store_true', help='Check the physical GOP mode after the GPT readback')
    parser.add_argument('--ufs-fat-check', action='store_true', help='Check the installed UFS boot files and save the firmware log on the matching ESP')
    parser.add_argument('--skip-handoff-log-write', action='store_true',
                        help='Check the installed UFS boot files without writing the firmware log to the ESP')
    parser.add_argument('--display-handoff-report', action='store_true', help='Record OPD2404 display hardware before the loader handoff')
    parser.add_argument('--panel-alpha-pattern', action='store_true', help='Show a bounded GOP pattern with two alpha values before resetting')
    parser.add_argument('--trace-panel-clock-frames', action='store_true',
                        help='Sample display mixer completion during stock clock initialization')
    parser.add_argument('--claim-scanout-clocks', action='store_true',
                        help='Claim the active display clocks before camera CESTA initialization')
    parser.add_argument('--claim-scanout-supplies', action='store_true',
                        help='Take the board FDT display supply proxy votes before ClockDxe')
    native_display = parser.add_mutually_exclusive_group()
    native_display.add_argument('--native-display', action='store_true', help='Initialize OPD2404 display hardware with its original drivers')
    native_display.add_argument('--late-native-display', action='store_true', help='Start the original OPD2404 display drivers after UFS is available')
    parser.add_argument('--display-clock-vote', action='store_true', help='Request OPD2404 display bus clocks and core power in the firmware handoff')
    display_clock = parser.add_mutually_exclusive_group()
    display_clock.add_argument('--keep-firmware-display', action='store_true', help='Keep the OPD2404 CESTA clock references needed for the inherited display')
    display_clock.add_argument('--trace-firmware-display-clock', action='store_true', help='Record the display domain at each stage of ClockDxe initialization')
    parser.add_argument('--ufs-page-check', action='store_true', help='Request the XNU reset checkpoint after runtime 16 KiB checks')
    parser.add_argument('--handoff-watchdog', choices=('qualify', 'protect', 'boot'),
                        help='Qualify watchdog expiry, protect the XNU page checkpoint, or protect a regular XNU boot')
    parser.add_argument('--ufs-ready-fix', action='store_true', help='Recover the OPD2404 UFS device from NOT READY 04/02')
    parser.add_argument('--trace-ufs-read-failure', action='store_true',
                        help='Identify stock UFS open failures and exceptions during GPT readback')
    parser.add_argument('--trace-ufs-exception-image', action='store_true',
                        help='Identify which loaded DXE image faulted during the UFS readback')
    parser.add_argument('--exception-fv-index', type=Path, metavar='FV_DIR',
                        help='Use the matching firmware volume map and GUID cross-reference to identify the faulting image')
    parser.add_argument('--trace-ufs-spmi-fault', nargs='?', const='range', choices=('range', 'access', 'route', 'caller'),
                        help='Identify the stock SPMIDxe instruction and fault-address ranges')
    checkpoints = parser.add_mutually_exclusive_group()
    checkpoints.add_argument('--trace-ufs-active-return', action='store_const', const='active', dest='ufs_wake_checkpoint',
                             help='Reset when the ACTIVE command returns')
    checkpoints.add_argument('--trace-ufs-tur-return', action='store_const', const='tur', dest='ufs_wake_checkpoint',
                             help='Reset when the post-ACTIVE TEST UNIT READY returns')
    checkpoints.add_argument('--trace-ufs-descriptor-return', action='store_const', const='descriptor',
                             dest='ufs_wake_checkpoint', help='Reset after the first stock device descriptor query returns')
    opts = parser.parse_args()
    if opts.usb_log and opts.target != 'DEBUG':
        parser.error('USB log export requires a DEBUG firmware build')
    if opts.usb_log and opts.ufs_boot:
        parser.error('Select one board firmware variant')
    if opts.ufs_entry_trace and (not opts.ufs_boot or opts.target != 'DEBUG'):
        parser.error('UFS entry tracing requires --ufs-boot with DEBUG firmware')
    if opts.ufs_read_check and (not opts.ufs_boot or opts.ufs_entry_trace or opts.target != 'DEBUG'):
        parser.error('UFS readback requires --ufs-boot with DEBUG firmware and no entry trace')
    if opts.ufs_ready_fix and (not opts.ufs_boot or opts.ufs_entry_trace):
        parser.error('UFS readiness recovery requires --ufs-boot and no entry trace')
    if opts.ufs_wake_checkpoint and (not opts.ufs_ready_fix or opts.ufs_read_check or opts.target != 'DEBUG'):
        parser.error('UFS wake tracing requires the DEBUG readiness variant without GPT readback')
    if opts.trace_ufs_read_failure and not (opts.ufs_ready_fix and opts.ufs_read_check):
        parser.error('UFS failure tracing requires both the readiness variant and GPT readback')
    if opts.ufs_early_gpt and (not opts.trace_ufs_read_failure or opts.trace_ufs_exception_image):
        parser.error('Early GPT readback requires UFS failure tracing without exception image decoding')
    if opts.ufs_gop_check and (not opts.ufs_read_check or opts.ufs_early_gpt or opts.trace_ufs_exception_image):
        parser.error('GOP checking requires the deadline GPT readback without exception image decoding')
    if opts.ufs_fat_check and (not opts.ufs_read_check or not opts.ufs_ready_fix or opts.ufs_gop_check
                               or opts.ufs_early_gpt or opts.trace_ufs_exception_image):
        parser.error('UFS FAT checking requires the GPT deadline and UFS readiness fix')
    if opts.skip_handoff_log_write and not opts.ufs_fat_check:
        parser.error('--skip-handoff-log-write requires --ufs-fat-check')
    if opts.ufs_page_check and not opts.ufs_fat_check:
        parser.error('The UFS XNU page checkpoint requires the firmware handoff log')
    if opts.display_handoff_report and not (opts.ufs_fat_check and opts.handoff_watchdog):
        parser.error('The display handoff report requires the UFS handoff log and watchdog')
    if (opts.native_display or opts.late_native_display or opts.display_clock_vote) and not opts.display_handoff_report:
        parser.error('Display power changes require the handoff report')
    if opts.trace_firmware_display_clock and not opts.display_handoff_report:
        parser.error('ClockDxe display diagnostics require the handoff report')
    if opts.keep_firmware_display and not (opts.ufs_ready_fix and opts.handoff_watchdog):
        parser.error('Display clock retention requires the UFS readiness fix and watchdog handoff')
    if opts.trace_panel_clock_frames and not opts.panel_alpha_pattern:
        parser.error('Clock frame sampling requires the bounded panel pattern')
    if opts.claim_scanout_clocks and not opts.keep_firmware_display:
        parser.error('Early scanout clock acquisition requires the retained display profile')
    if opts.claim_scanout_supplies and not opts.keep_firmware_display:
        parser.error('Display supply votes require the inherited display profile')
    if opts.panel_alpha_pattern and not (opts.display_handoff_report and opts.keep_firmware_display
                                         and opts.handoff_watchdog == 'boot'):
        parser.error('The panel pattern requires the display handoff report, retained display and boot watchdog')
    if opts.handoff_watchdog and not opts.ufs_fat_check:
        parser.error('Watchdog handoff requires the UFS handoff log')
    if opts.handoff_watchdog == 'protect' and not opts.ufs_page_check:
        parser.error('The protect mode requires the XNU page checkpoint')
    if opts.handoff_watchdog == 'boot' and opts.ufs_page_check:
        parser.error('The boot mode continues past the XNU page checkpoint')
    if opts.trace_ufs_exception_image and not opts.trace_ufs_read_failure:
        parser.error('Exception image tracing requires UFS failure tracing')
    if opts.exception_fv_index and not opts.trace_ufs_exception_image:
        parser.error('A firmware volume index requires exception image tracing')
    if opts.trace_ufs_spmi_fault and not opts.trace_ufs_exception_image:
        parser.error('SPMI fault tracing requires exception image tracing')
    if opts.trace_ufs_spmi_fault and (bool(opts.exception_fv_index) != (opts.trace_ufs_spmi_fault == 'caller')):
        parser.error('Only the SPMI caller trace uses the full firmware volume index')
    fault_images = exception_fv_index(opts.exception_fv_index) if opts.exception_fv_index else None
    other_assert_delay = 18 if fault_images or opts.trace_ufs_spmi_fault else 50
    if opts.charger_adsp is None:
        opts.charger_adsp = bool(opts.ufs_boot and opts.handoff_watchdog == 'boot' and opts.keep_firmware_display
                                 and not opts.display_handoff_report and not opts.panel_alpha_pattern)
    if opts.charger_adsp and not (opts.ufs_boot and opts.handoff_watchdog == 'boot'):
        parser.error('The charging carrier needs the watchdog-protected UFS desktop')
    args = cli.parser().parse_args(['build', 'firmware', '-D', str(ROOT), '--os', 'macos-27', '--target', opts.target])
    ctx = Context(args)
    context_firmware = ctx.board['firmware']
    context_firmware['defines']['PAD_PROBE_RESET'] = '1'
    context_firmware['fd'] = 'Build/caihongProbePkg/{target}_CLANGPDB/FV/SILICIUM_UEFI.fd'
    probe_dir = ctx.work / 'firmware-probe'
    if opts.target == 'RELEASE':
        probe_dir /= 'release'
    if opts.usb_log:
        probe_dir /= 'usb-log'
        context_firmware['defines'].update(PAD_PROBE_USB_LOG='1', PAD_PROBE_EXCEPTION_RESET='1',
                                           PAD_PROBE_OUTPUT='Build/caihongUsbLogPkg')
        context_firmware['fd'] = 'Build/caihongUsbLogPkg/{target}_CLANGPDB/FV/SILICIUM_UEFI.fd'
    elif opts.ufs_boot:
        probe_dir /= 'ufs-' + opts.ufs_entry_trace if opts.ufs_entry_trace else 'ufs'
        if opts.ufs_ready_fix:
            probe_dir /= 'device-ready'
        if opts.ufs_wake_checkpoint:
            probe_dir /= opts.ufs_wake_checkpoint + '-return'
        build_dir = 'Build/caihongUfsEntryPkg' if opts.ufs_entry_trace or opts.ufs_ready_fix else 'Build/caihongUfsPkg'
        if opts.charger_adsp:
            build_dir = 'Build/caihongChargerAdspPkg'
            probe_dir /= 'charger-adsp'
            context_firmware['defines']['PAD_CHARGER_ADSP'] = '1'
        context_firmware['defines'].update(PAD_UFS_BOOT='1', PAD_PROBE_OUTPUT=build_dir)
        if opts.ufs_read_check:
            context_firmware['defines']['PAD_PROBE_UFS_READ'] = '1'
        if opts.ufs_early_gpt:
            probe_dir /= 'early-gpt'
            context_firmware['defines']['PAD_PROBE_UFS_EARLY'] = '1'
        if opts.ufs_gop_check:
            probe_dir /= 'gop-check'
            context_firmware['defines']['PAD_PROBE_UFS_GOP'] = '1'
        if opts.ufs_fat_check:
            probe_dir /= 'fat-check'
            context_firmware['defines']['PAD_PROBE_UFS_FAT'] = '1'
        if opts.skip_handoff_log_write:
            probe_dir /= 'skip-handoff-log-write'
            context_firmware['defines']['PAD_PROBE_SKIP_HANDOFF_LOG_WRITE'] = '1'
        if opts.display_handoff_report:
            probe_dir /= 'display-handoff'
            context_firmware['defines']['PAD_DISPLAY_HANDOFF'] = '1'
        if opts.native_display:
            probe_dir /= 'native-display'
            context_firmware['defines']['PAD_NATIVE_DISPLAY'] = '1'
        if opts.late_native_display:
            probe_dir /= 'late-native-display'
            context_firmware['defines']['PAD_LATE_NATIVE_DISPLAY'] = '1'
        if opts.display_clock_vote:
            probe_dir /= 'display-clock-vote'
            context_firmware['defines']['PAD_DISPLAY_CLOCK_VOTE'] = '1'
        if opts.keep_firmware_display:
            context_firmware['defines']['PAD_SPLASH_RAIL_VOTE'] = '1'
            probe_dir /= 'keep-firmware-display'
            context_firmware['defines']['PAD_KEEP_FIRMWARE_DISPLAY'] = '1'
        if opts.panel_alpha_pattern:
            probe_dir /= 'panel-alpha-pattern'
            context_firmware['defines']['PAD_PANEL_ALPHA_PATTERN'] = '1'
        if opts.trace_panel_clock_frames:
            probe_dir /= 'clock-frames'
            context_firmware['defines']['PAD_TRACE_DISPLAY_CLOCK'] = '2'
        if opts.trace_firmware_display_clock:
            probe_dir /= 'trace-firmware-display-clock'
            context_firmware['defines']['PAD_TRACE_DISPLAY_CLOCK'] = '1'
        if opts.ufs_page_check:
            probe_dir /= 'xnu-pages'
            context_firmware['defines']['PAD_PROBE_XNU_PAGES'] = '1'
        if opts.handoff_watchdog:
            probe_dir /= 'watchdog-' + opts.handoff_watchdog
            context_firmware['defines'].update(PAD_PROBE_HARDWARE_WATCHDOG='1',
                                               PAD_PROBE_HANDOFF_WATCHDOG='2' if opts.handoff_watchdog == 'qualify' else '1')
        if opts.ufs_wake_checkpoint == 'descriptor':
            context_firmware['defines']['PAD_PROBE_EXCEPTION_RESET'] = '1'
        if opts.trace_ufs_read_failure:
            probe_dir /= 'read-failure'
            context_firmware['defines'].update(PAD_PROBE_EXCEPTION_RESET='1', PAD_PROBE_EXCEPTION_DELAY='20')
        if opts.trace_ufs_exception_image:
            probe_dir /= 'exception-image'
            context_firmware['defines']['PAD_PROBE_EXCEPTION_IMAGE'] = '1'
        if fault_images:
            probe_dir /= 'fv-index'
            context_firmware['defines']['PAD_PROBE_EXCEPTION_FV_INDEX'] = '1'
        if opts.trace_ufs_spmi_fault:
            probe_dir /= 'spmi-' + opts.trace_ufs_spmi_fault
            modes = {'range': '1', 'access': '2', 'route': '3', 'caller': '4'}
            context_firmware['defines']['PAD_PROBE_EXCEPTION_SPMI'] = modes[opts.trace_ufs_spmi_fault]
        context_firmware['fd'] = build_dir + '/{target}_CLANGPDB/FV/SILICIUM_UEFI.fd'
    ctx.logs = probe_dir / 'logs'
    ctx.logs.mkdir(parents=True, exist_ok=True)
    uefi = cli.need_uefi(ctx)
    if opts.ufs_entry_trace:
        variant_digest = build_ufs_variant(ctx, uefi, ufs_trace_fragments(opts.ufs_entry_trace))
    elif opts.ufs_ready_fix:
        source = ROOT / 'firmware/patches/opd2404-ufs-device-ready.S'
        assembly = source.read_text()
        if opts.ufs_wake_checkpoint:
            assembly = f'.set PAD_TRACE_{opts.ufs_wake_checkpoint.upper()}_RETURN, 1\n' + assembly
        fragments = [(0xa468, '    bl . + (0x1d800 - 0xa468)\n'),
                     (0xba20, '    b.eq . + (0x1d900 - 0xba20)\n'),
                     (0x1d800, assembly)]
        if opts.ufs_wake_checkpoint == 'descriptor':
            # The pinned UFSDxe calls the stock descriptor reader at 0xa474.
            # Its return status is still in w0 at this branch.
            fragments += [(0xa478, '    b . + (0x1d940 - 0xa478)\n'),
                          (UFS_ASSERT, '    mov w9, #14\n' + WAIT_FOR_RESET)]
        if opts.trace_ufs_read_failure:
            fragments += ufs_trace_fragments('open-failure', other_assert_delay=other_assert_delay)
        variant_digest = build_ufs_variant(ctx, uefi, fragments, fault_images=fault_images,
                                           keep_display=opts.keep_firmware_display,
                                           trace_clock=opts.trace_firmware_display_clock,
                                           trace_frames=opts.trace_panel_clock_frames,
                                           claim_scanout=opts.claim_scanout_clocks)
        if fault_images and fault_images.keys() != exception_fv_index(firmware.fd_path(ctx, uefi, opts.target).parent).keys():
            raise SystemExit('The rebuilt firmware volume differs from the exception image index')
    else:
        cli.cmd_build(ctx)
        variant_digest = None
    out = opts.output or probe_dir / f'{opts.kernel_compression}-v{opts.header_version}' / 'boot.img'
    if opts.usb_log or opts.ufs_boot:
        ctx.board['bootimg']['image'].update(kernel_compression=opts.kernel_compression, header_version=opts.header_version)
        bootimg.build(ctx, uefi, firmware.fd_path(ctx, uefi, opts.target),
                      ROOT / '.cache/firmware/caihong.dtb', output=out)
        manifest = out.parent / 'boot.json'
        report = json.loads(manifest.read_text())
        if opts.usb_log:
            binding = json.loads((ROOT / 'device.json').read_text())
            report['usb_log'] = {
                'idVendor': '1209', 'idProduct': '0001', 'serial': binding['reserved_cdc_serial'],
                'product': 'OPD2404 UEFI Log',
            }
        else:
            if opts.charger_adsp:
                report['charger_pil_handoff'] = 'FULL_ADSP'
            report['boot_storage'] = 'UFS LUN 0'
            if opts.display_handoff_report:
                report['display_handoff_report'] = True
            if opts.panel_alpha_pattern:
                report['panel_alpha_pattern'] = {'hold_seconds': 20, 'left_alpha': 0, 'right_alpha': 255,
                                                 'video_signatures': True}
            if opts.native_display:
                report['native_display'] = True
            if opts.late_native_display:
                report['late_native_display'] = True
            if opts.display_clock_vote:
                report['display_clock_vote'] = True
            if opts.keep_firmware_display:
                if opts.trace_panel_clock_frames:
                    report['clock_frame_observers'] = True
                if opts.claim_scanout_clocks:
                    report['early_clock_references'] = ['disp_cc_mdss_mdp_clk', 'gcc_disp_ahb_clk', 'gcc_disp_hf_axi_clk']
                report['display_boot_proxy_corner'] = {'/vcs/vdd_mxa': '0x180', '/vcs/vdd_mm': '0x180'}
                report['keep_firmware_display'] = {'original_clock_driver_sha256': CLOCK_DRIVER_SHA256,
                                                   'cesta_cleanup_call': '0xa6c8',
                                                   'retained_clock_cbcr': ['0xadf3318', '0xadf3314', '0x126004'],
                                                   'watchdog_refresh_during_ram_flush': opts.handoff_watchdog == 'boot'}
            if opts.trace_firmware_display_clock:
                report['trace_firmware_display_clock'] = [f'{call:#x}' for call in CLOCK_DISPLAY_SAMPLE_CALLS]
            report['ufs_partition_plan'] = 'out/caihong-12g/storage/gpt-layout.json'
            if opts.ufs_read_check:
                report['ufs_gpt_read_check'] = {
                    'deadline_seconds': 25, 'delay_prefix_seconds': 5, 'delay_per_state_seconds': 3,
                    'states': ['no_block_io_before_end_of_dxe', 'no_block_io_after_end_of_dxe',
                               'no_block_io_at_ready_to_boot', 'no_present_whole_disk', 'other_sector_size',
                               'other_capacity', 'unsupported_alignment', 'scratch_unavailable',
                               'gpt_header_read_failed', 'gpt_header_invalid', 'gpt_entries_unverified',
                               'gpt_header_and_entries_verified'],
                }
                if opts.ufs_early_gpt:
                    report['ufs_gpt_read_check'] = {
                        'deadline_seconds': 25, 'readback_trigger': 'matching_block_io_published',
                        'deadline_without_readback': 'no_matching_block_io_readback',
                        'early_delay_prefix_seconds': 31, 'delay_per_state_seconds': 4,
                        'states': ['gpt_header_read_failed', 'gpt_header_invalid',
                                   'gpt_entries_unverified', 'gpt_header_and_entries_verified'],
                    }
                if opts.ufs_gop_check:
                    report['ufs_gpt_read_check']['gop_after_valid_gpt'] = {
                        'delay_prefix_seconds': 43, 'delay_per_state_seconds': 3,
                        'states': ['missing_gop', 'no_current_mode', 'outside_stock_carveout',
                                   'geometry_mismatch', 'unsupported_pixel_format', 'valid_before_end_of_dxe',
                                   'valid_after_end_of_dxe', 'valid_at_ready_to_boot'],
                        'expected_mode': [3000, 2120, 32], 'firmware_carveout': [0xd5100000, 0xd7c00000],
                    }
                if opts.ufs_fat_check:
                    report['ufs_gpt_read_check']['deadline_seconds'] = 45
                    report['ufs_gpt_read_check']['boot_files_after_valid_gpt'] = {
                        'delay_prefix_seconds': 55, 'delay_per_state_seconds': 4,
                        'log_saved_state_addend': 0 if opts.skip_handoff_log_write else 6,
                        'states': ['esp_block_io_absent', 'esp_simple_filesystem_absent', 'esp_open_failed',
                                   'boot_config_unreadable', 'arm64e_fileset_header_unreadable',
                                   'config_and_arm64e_fileset_header_verified'],
                        'log_path': None if opts.skip_handoff_log_write else '/EFI/UniXNU/opd2404-uefi.log',
                    }
                    report['loader_handoff_log_enabled'] = not opts.skip_handoff_log_write
                if opts.ufs_page_check:
                    report['xnu_runtime_page_checkpoint'] = {'boot_arg': 'opd2404-page-diag=2', 'reset_delay_seconds': 8,
                                                            'arm_pgshift': 14, 'vm_page_shift': 14, 'vm_page_bytes': 16384,
                                                            'expect_tg0': 2, 'expect_tg1': 1, 'expect_mmu_enabled': True}
                if opts.handoff_watchdog:
                    qualify = opts.handoff_watchdog == 'qualify'
                    report['handoff_watchdog'] = {'mode': opts.handoff_watchdog, 'backend': 'Gunyah virtual watchdog',
                                                  'bark_ms': 8000 if qualify else 28000,
                                                  'bite_ms': 12000 if qualify else 32000,
                                                  'firmware_fallback_seconds': 27 if qualify else None,
                                                  'arm_in_board_dxe': not qualify or opts.display_handoff_report,
                                                  'refresh_before_exit_boot_services': not qualify,
                                                  'kept_armed_at_exit_boot_services': not qualify,
                                                  'physical_expiry_verified': False}
                if opts.trace_ufs_read_failure:
                    report['ufs_gpt_read_check']['failure_delay_seconds'] = {
                        **UFS_TRACE_DELAYS['open-failure'], 'dxe_exception': 20, 'stock_assertion': other_assert_delay,
                    }
                if opts.trace_ufs_exception_image:
                    report['ufs_gpt_read_check']['exception_image_delay_seconds'] = {
                        'unresolved': 20, 'UFSDxe': 42, 'DDRInfoDxe': 56, 'TzDxeLA': 62,
                        'ScmDxeCompat': 68, 'other_image': 74, 'serror': 80,
                    }
                if fault_images:
                    report['ufs_gpt_read_check']['exception_image_delay_seconds'] = {'unresolved': 20, 'serror': 40}
                    report['ufs_gpt_read_check']['exception_fv_index'] = [
                        {'guid': str(guid), 'image': name, 'delay_seconds': seconds}
                        for guid, (name, seconds) in fault_images.items()
                    ]
                if opts.trace_ufs_spmi_fault:
                    report['ufs_gpt_read_check']['exception_image_delay_seconds'] = {
                        'unresolved': 20, 'serror': 40, 'SPMIDxe_outside_selected_range': 42,
                    }
                if opts.trace_ufs_spmi_fault == 'range':
                    report['ufs_gpt_read_check']['spmi_fault_range'] = {
                        'text_base': 0x1000, 'text_bytes': 0x6000, 'pc_bucket_bytes': 0x400,
                        'base_delay_seconds': 44, 'delay_per_bucket_seconds': 2,
                        'address_groups': ['below_64k', 'aoss_mmio', 'other_data_address', 'unavailable'],
                    }
                if opts.trace_ufs_spmi_fault == 'access':
                    report['ufs_gpt_read_check']['spmi_fault_access'] = {
                        'range': [0x3400, 0x3800], 'base_delay_seconds': 44, 'delay_per_code_seconds': 2,
                        'sites': [0x3544, 0x3554, 0x356c, 0x3728, 0x37f0, 'other'],
                        'syndromes': ['translation', 'external_abort', 'permission', 'other'],
                        'address_groups': ['0x0c42f000', 'other_board_spmi_bus0', 'other_or_unavailable'],
                    }
                if opts.trace_ufs_spmi_fault == 'route':
                    report['ufs_gpt_read_check']['spmi_fault_route'] = {
                        'faulting_rva': 0x37f0, 'base_delay_seconds': 44, 'delay_per_code_seconds': 2,
                        'routes': ['observer_ee0', 'observer_other_ee', 'channel_command_0', 'channel_command_0x11'],
                        'apid_bucket_width': 64, 'apid_buckets_per_route': 16,
                    }
                if opts.trace_ufs_spmi_fault == 'caller':
                    report['ufs_gpt_read_check']['spmi_caller_fault_rva'] = 0x37f0
                    report['ufs_gpt_read_check']['exception_image_delay_seconds'] = {
                        'unresolved': 20, 'serror': 40, 'spmi_frames_unavailable': 42,
                    }
            if opts.ufs_ready_fix:
                report['ufs_ready_fix'] = {'driver_sha256': variant_digest, 'original_sha256': UFS_DRIVER_SHA256,
                                           'device_wlun': 0xd0, 'sense_key': 2, 'asc': 4, 'ascq': 2,
                                           'settle_us_before_retry': 50000,
                                           'post_active_unit_attention_retries': 20,
                                           'unit_attention_delay_us': 10000}
                if opts.ufs_wake_checkpoint:
                    delay_key = opts.ufs_wake_checkpoint + '_return_delay_seconds'
                    if opts.ufs_wake_checkpoint == 'descriptor':
                        report['ufs_ready_fix'][delay_key] = {
                            'success': 0, 'error': 4, 'dxe_exception': 8, 'stock_assertion': 14,
                        }
                    else:
                        report['ufs_ready_fix'][delay_key] = {'success': 0, 'error': 3}
            if opts.ufs_entry_trace:
                report['ufs_entry_trace'] = {
                    'driver_sha256': variant_digest, 'original_sha256': UFS_DRIVER_SHA256,
                    'stage': opts.ufs_entry_trace,
                    'other_assert_reset_delay_seconds': UFS_EXTENDED_ASSERT_DELAYS.get(opts.ufs_entry_trace, 26),
                    'checkpoint_reset_delay_seconds': UFS_TRACE_DELAYS[opts.ufs_entry_trace],
                    'constructor_assert_delay_seconds': {line: 3 + 2 * index for index, line in enumerate(range(568, 596, 3))}
                    if opts.ufs_entry_trace not in ('open-failure', 'unit-ready', *UFS_EXTENDED_ASSERT_DELAYS) else {},
                }
        contents = json.dumps(report, indent=2) + '\n'
        manifest.write_text(contents)
        if out.with_suffix('.json') != manifest:
            out.with_suffix('.json').write_text(contents)
    else:
        pack(ctx, uefi, opts.kernel_compression, opts.header_version, opts.target, out)


if __name__ == '__main__':
    main()
