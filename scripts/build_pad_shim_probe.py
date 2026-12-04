#!/usr/bin/env python3
"""Package the exact board BootShim with a reset at one early checkpoint."""

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'sources/UniXNU/scripts'))
from unixnu import bootimg, cli
from unixnu.config import Context


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stage', choices=('entry', 'after-copy'))
    args = parser.parse_args()
    uefi = ROOT / 'sources/uefi-caihong'
    options = cli.parser().parse_args(['bootimg', '-D', str(ROOT), '--os', 'macos-27',
                                       '--target', 'DEBUG', '--uefi', str(uefi)])
    ctx = Context(options)
    stock = ROOT / 'out/root-diagnosis/stock-fdt.bin'
    compatible = subprocess.check_output(['fdtget', stock, '/soc/psci', 'compatible'], text=True).split()
    method = subprocess.check_output(['fdtget', stock, '/soc/psci', 'method'], text=True).strip()
    if 'arm,psci-1.0' not in compatible or method != 'smc':
        raise SystemExit('The captured OPD2404 tree does not select PSCI over SMC')
    stage = {'entry': '_Start:', 'after-copy': '_Entry:'}[args.stage]
    source = (uefi / 'BootShim/BootShim.S').read_text()
    if source.count(stage + '\n') != 1:
        raise SystemExit('The upstream BootShim checkpoint changed')
    # No stack or data mappings are required for PSCI SYSTEM_RESET (32-bit ID).
    # Deliberately do not fall through if the monitor rejects the reset.
    checkpoint = '''  dsb sy
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  smc #0
1: wfe
  b 1b
'''
    out = ctx.work / 'shim-probe' / args.stage
    out.mkdir(parents=True, exist_ok=True)
    path = out / 'BootShim.S'
    path.write_text(source.replace(stage + '\n', stage + '\n' + checkpoint, 1))
    with tempfile.TemporaryDirectory(prefix='opd2404-shim-') as directory:
        overlay = Path(directory)
        (overlay / 'Resources').symlink_to(uefi / 'Resources', target_is_directory=True)
        (overlay / 'BootShim').mkdir()
        (overlay / 'BootShim/BootShim.S').symlink_to(path)
        bootimg.build(ctx, overlay, uefi / 'Build/caihongPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd',
                      ROOT / '.cache/firmware/caihong.dtb', output=out / 'boot.img')
    report_path = out / 'boot.json'
    report = json.loads(report_path.read_text())
    report.update(probe_stage=args.stage, psci_node='/soc/psci', psci_conduit=method,
                  psci_operation='SYSTEM_RESET', expected_usb='Android after cold reset')
    report_path.write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
