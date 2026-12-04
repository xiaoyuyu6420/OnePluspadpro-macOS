#!/usr/bin/env python3
"""Build a separate OPD2404 image with a reset at a SEC or DXE checkpoint."""

import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
from textwrap import indent
from uuid import UUID


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'sources/UniXNU/scripts'))
from unixnu import bootimg, cli, firmware
from unixnu.config import Context


RESET = '''  // OPD2404 boot probe: PSCI SYSTEM_RESET (SMC) before the next stage.
  dsb sy
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  smc #0
9: wfe
  b 9b
'''
C_RESET = '''  // OPD2404 boot probe: PSCI SYSTEM_RESET (SMC) before the next stage.
  __asm__ volatile ("dsb sy\\n\\t"
                    "movz w0, #0x0009\\n\\t"
                    "movk w0, #0x8400, lsl #16\\n\\t"
                    "smc #0\\n\\t"
                    "9: wfe\\n\\t"
                    "b 9b" ::: "x0", "memory");
'''
SEC_DIRECTORY = Path('Silicon/Silicium/SiliciumPkg/Sec')
DXE_MAIN = Path('Mu_Basecore/MdeModulePkg/Core/Dxe/DxeMain/DxeMain.c')
DXE_DISPATCHER = Path('Mu_Basecore/MdeModulePkg/Core/Dxe/Dispatcher/Dispatcher.c')
CHECKPOINTS = {
    'entry': (SEC_DIRECTORY / 'AArch64/ModuleEntryPoint.S', 'ASM_FUNC (_ModuleEntryPoint)\n', RESET),
    'stack': (SEC_DIRECTORY / 'AArch64/ModuleEntryPoint.S', '  // Jump to C Code\n', RESET),
    'after-platform': (SEC_DIRECTORY / 'Sec.c', '  PlatformInitialize ();\n', C_RESET),
    'after-memory': (SEC_DIRECTORY / 'Sec.c', '  // Build CPU HOB\n', C_RESET),
    'pre-dxe': (SEC_DIRECTORY / 'Sec.c', '  // Load DXE Core\n', C_RESET),
    'dxe-entry': (DXE_MAIN, '  VectorInfoList = NULL;\n', C_RESET),
    'dxe-dispatch': (DXE_MAIN, '  CoreInitializeDispatcher ();\n', C_RESET),
    'dxe-bds': (DXE_MAIN, '  CoreDispatcher ();\n', C_RESET),
}


def driver_checkpoint(uefi, name, before_start):
    apriori = ROOT / 'firmware/Platforms/OnePlus/caihongPkg/Include/APRIORI.inc'
    paths = re.findall(r'^\s*INF\s+([^\s]+\.inf)\s*$', apriori.read_text(), re.M)
    matches = [Path(item) for item in paths if Path(item).stem == name]
    if len(matches) != 1:
        raise SystemExit('Select a unique driver from the tablet APRIORI list')
    path = matches[0]
    package_roots = (uefi, uefi / 'Mu_Basecore', uefi / 'Silicon/Qualcomm',
                     uefi / 'Silicon/Silicium')
    files = [root / path for root in package_roots if (root / path).is_file()]
    if len(files) != 1:
        raise SystemExit(f'Could not locate a unique INF for {path}')
    match = re.search(r'^\s*FILE_GUID\s*=\s*([0-9A-Fa-f-]+)\s*$', files[0].read_text(), re.M)
    if not match:
        raise SystemExit(f'Could not find the EFI file GUID in {path}')
    guid = UUID(match[1])
    suffix = ', '.join(f'0x{byte:02x}' for byte in guid.bytes[8:])
    initializer = f'{{ 0x{guid.time_low:08x}, 0x{guid.time_mid:04x}, 0x{guid.time_hi_version:04x}, {{ {suffix} }} }}'
    reset = ('      {\n'
             f'        STATIC CONST EFI_GUID ProbeFileGuid = {initializer};\n'
             '        if (CompareGuid (&DriverEntry->FileName, &ProbeFileGuid)) {\n'
             f'{indent(C_RESET, "        ")}'
             '        }\n'
             '      }\n')
    if before_start:
        position = '        Status = CoreStartImage (DriverEntry->ImageHandle, NULL, NULL);\n'
    else:
        position = '      if ((DriverEntry->ImageHandle == NULL) && !DriverEntry->IsFvImage) {\n'
    return position, reset, str(guid)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stage', choices=(*CHECKPOINTS, 'dxe-before-driver'))
    parser.add_argument('--driver', help='APRIORI INF basename for dxe-before-driver')
    parser.add_argument('--before-start', action='store_true', help='Place the driver checkpoint after image loading')
    parser.add_argument('--hardware-watchdog', action='store_true', help='Arm the guarded OPD2404 Gunyah watchdog in DXE')
    parser.add_argument('--exception-reset', action='store_true', help='Recover from a fatal DXE CPU exception using PSCI')
    parser.add_argument('--ramdisk-payload', type=Path, help='Use the board RAM disk firmware and this existing FAT payload')
    parser.add_argument('--ufs-boot', action='store_true', help='Use the board UFS firmware without an Android ramdisk')
    parser.add_argument('--ufs-stock-heap', action='store_true', help='Keep the existing low DXE heap for UFS startup diagnosis')
    parser.add_argument('--output', type=Path, help='Directory for the checkpoint image and manifest')
    opts = parser.parse_args()
    stage = opts.stage
    if (stage == 'dxe-before-driver') != bool(opts.driver):
        parser.error('dxe-before-driver requires --driver')
    if opts.before_start and not opts.driver:
        parser.error('--before-start requires --driver')
    if opts.ufs_boot and opts.ramdisk_payload is not None:
        parser.error('UFS firmware does not accept a RAM disk payload')
    if opts.ufs_stock_heap and not opts.ufs_boot:
        parser.error('--ufs-stock-heap requires --ufs-boot')
    uefi = ROOT / 'sources/uefi-caihong'
    fdt = ROOT / 'out/root-diagnosis/stock-fdt.bin'
    if subprocess.check_output(['fdtget', fdt, '/soc/psci', 'method'], text=True).strip() != 'smc':
        raise SystemExit('Expected the tablet stock PSCI SMC conduit')
    args = cli.parser().parse_args(['build', 'firmware', '-D', str(ROOT), '--os', 'macos-27', '--target', 'DEBUG'])
    ctx = Context(args)
    config = ctx.board['firmware']
    config['defines'].update(PAD_PROBE_RESET='1', PAD_PROBE_OUTPUT='Build/caihongSecProbePkg')
    if opts.hardware_watchdog:
        config['defines']['PAD_PROBE_HARDWARE_WATCHDOG'] = '1'
    if opts.exception_reset:
        config['defines']['PAD_PROBE_EXCEPTION_RESET'] = '1'
    if opts.ramdisk_payload is not None:
        config['defines'].update(PAD_RAMDISK_ONLY='1', PAD_PROBE_EXCEPTION_DELAY='2')
        ctx.board['bootimg']['image']['ramdisk_compression'] = 'uefi-chunks'
    if opts.ufs_boot:
        config['defines']['PAD_UFS_BOOT'] = '1'
    if opts.ufs_stock_heap:
        config['defines']['PAD_UFS_STOCK_HEAP'] = '1'
    config['fd'] = 'Build/caihongSecProbePkg/{target}_CLANGPDB/FV/SILICIUM_UEFI.fd'
    if opts.driver:
        position, reset, driver_guid = driver_checkpoint(uefi, opts.driver, opts.before_start)
        relative = DXE_DISPATCHER
        stage = f'dxe-before-{opts.driver}'
    else:
        relative, position, reset = CHECKPOINTS[stage]
    name = stage
    if opts.before_start:
        name += '-start'
    if opts.hardware_watchdog:
        name += '-wdt'
    if opts.exception_reset:
        name += '-exception-reset'
    if opts.ufs_boot:
        name += '-ufs'
    if opts.ufs_stock_heap:
        name += '-stock-heap'
    out = ctx.work / 'sec-probe' / name
    if opts.output is not None:
        out = opts.output.resolve()
    ctx.logs = out / 'logs'
    ctx.logs.mkdir(parents=True, exist_ok=True)
    target = uefi / relative
    original = target.read_bytes()
    source = original.decode()
    if relative.is_relative_to(SEC_DIRECTORY) and 'gSecEntryArg0' not in source:
        raise SystemExit('Expected the tablet FDT handoff patch in SEC')
    if 'OPD2404 boot probe:' in source:
        raise SystemExit('Firmware source already contains a boot probe')
    if '\r\n' in source:
        position = position.replace('\n', '\r\n')
        reset = reset.replace('\n', '\r\n')
    if source.count(position) != 1:
        raise SystemExit('Firmware checkpoint label changed')
    before = stage in ('pre-dxe', 'dxe-entry') or bool(opts.driver)
    probe = source.replace(position, reset + position if before else position + reset, 1).encode()
    (out / target.name).write_bytes(probe)
    try:
        target.write_bytes(probe)
        cli.cmd_build(ctx)
        fd = out / 'firmware.fd'
        shutil.copyfile(firmware.fd_path(ctx, uefi, 'DEBUG'), fd)
    finally:
        target.write_bytes(original)
    bootimg.build(ctx, uefi, fd, ROOT / '.cache/firmware/caihong.dtb', ramdisk=opts.ramdisk_payload,
                  output=out / 'boot.img')
    path = out / 'boot.json'
    report = json.loads(path.read_text())
    report.update(probe_stage=stage if stage.startswith('dxe-') else 'sec-' + stage,
                  psci_operation='SYSTEM_RESET', psci_conduit='smc',
                  hardware_watchdog_enabled=opts.hardware_watchdog,
                  ramdisk_only_firmware=opts.ramdisk_payload is not None,
                  ufs_boot=opts.ufs_boot,
                  ufs_stock_heap=opts.ufs_stock_heap,
                  exception_reset_delay_seconds=(2 if opts.ramdisk_payload is not None else 8) if opts.exception_reset else None)
    if opts.driver:
        report.update(driver=opts.driver, driver_file_guid=driver_guid,
                      driver_checkpoint='before_start' if opts.before_start else 'before_load')
    path.write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
