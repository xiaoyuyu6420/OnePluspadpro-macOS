#!/usr/bin/env python3
"""Package the linked kernel for the documented first-entry checkpoint.

No root image or Data seed is installed. This artifact is expected to stop
before mounting macOS, and is kept separate from the desktop payload.
"""
import argparse
import json
from pathlib import Path
import sys


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "sources/UniXNU/scripts"))
from unixnu import bootimg, cli, firmware, payload
from unixnu.config import Context


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--page-reset", action="store_true", help="Automatically enter XNU and reset after checking live native pages")
    parser.add_argument("--ramdisk-only", action="store_true", help="Build firmware with the stock splash and shared RAM disk boot path")
    diagnostic_modes = {"protocols": ("state", "1"), "initrd": ("initrd", "2"),
                        "bds": ("bds", "3"), "storage": ("storage", "4")}
    parser.add_argument("--report-firmware", nargs="?", const="protocols", choices=diagnostic_modes,
                        help="Report firmware protocols, initrd, BDS or storage progress by a timed reset")
    parser.add_argument("--output", type=Path, help="Directory for this entry image and its payload")
    parser.add_argument("--boot-header", type=int, choices=(3, 4), help="Override the Android boot image header version")
    opts = parser.parse_args()
    if opts.report_firmware and not opts.ramdisk_only:
        parser.error("--report-firmware requires --ramdisk-only")
    step = "firmware" if opts.ramdisk_only else "payload"
    args = cli.parser().parse_args(["build", step, "-D", str(ROOT), "--os", "macos-27", "--target", "DEBUG"])
    ctx = Context(args)
    original = ctx.work
    kernel = original / "kernel/kernel.macho"
    record = json.loads(kernel.with_suffix(".json").read_text())
    if not record.get("mapping_complete") or record.get("missing") or record.get("stubbed"):
        raise SystemExit("First-entry image requires the complete strict prelink output")
    name = "entry-page-reset" if opts.page_reset else "entry"
    if opts.ramdisk_only:
        name += "-ramdisk"
    if opts.report_firmware:
        name += "-" + diagnostic_modes[opts.report_firmware][0]
    entry = opts.output.resolve() if opts.output is not None else original / name
    ctx.logs = entry / "logs"
    ctx.logs.mkdir(parents=True, exist_ok=True)
    ctx.uefi = ctx.option("uefi", "UNIXNU_UEFI")
    if opts.ramdisk_only:
        ctx.board["firmware"]["defines"].update(
            PAD_RAMDISK_ONLY="1", PAD_PROBE_RESET="1", PAD_PROBE_EXCEPTION_RESET="1",
            PAD_PROBE_EXCEPTION_DELAY="2", PAD_PROBE_OUTPUT="Build/caihongRamDiskEntryPkg",
        )
        if opts.report_firmware:
            ctx.board["firmware"]["defines"]["PAD_PROBE_RAMDISK_STATE"] = diagnostic_modes[opts.report_firmware][1]
        ctx.board["firmware"]["fd"] = "Build/caihongRamDiskEntryPkg/{target}_CLANGPDB/FV/SILICIUM_UEFI.fd"
        cli.cmd_build(ctx)
    cli.prepare(ctx, ["payload"])
    ctx.work = entry
    ctx.board["payload"]["title"] = "OPD2404 XNU first entry (no macOS root)"
    ctx.board["payload"]["timeout"] = -1
    if opts.page_reset:
        if b"OPD2404 page checkpoint: PSCI returned" not in kernel.read_bytes():
            raise SystemExit("Rebuild the linked kernel with the board page checkpoint")
        payload_spec = ctx.board["payload"]
        payload_spec["title"] = "OPD2404 native page checkpoint"
        payload_spec["timeout"] = 3
        payload_spec["kernel_args"] = [arg for arg in payload_spec["kernel_args"] if not arg.startswith("opd2404-page-diag=")]
        payload_spec["kernel_args"].append("opd2404-page-diag=2")
    payload.begin_build(ctx)
    image = payload.build(ctx, kernel)
    payload.finish_build(ctx)
    image_options = ctx.board["bootimg"]["image"]
    image_options["ramdisk_compression"] = "uefi-chunks"
    if opts.boot_header is not None:
        image_options["header_version"] = opts.boot_header
    elif opts.ramdisk_only:
        # OPD2404 Fastboot has handed over the bundled FAT with v3.
        image_options["header_version"] = 3
    fw = firmware.fd_path(ctx, ctx.uefi, "DEBUG")
    bootimg.build(ctx, ctx.uefi, fw, ROOT / ".cache/firmware/caihong.dtb", image,
                  ctx.work / "boot/boot.img")
    (ctx.work / "purpose.json").write_text(json.dumps(dict(
        checkpoint="XNU entry and platform expert", desktop_ready=False, page_reset=opts.page_reset,
        ramdisk_only_firmware=opts.ramdisk_only,
        firmware_exception_reset_seconds=2 if opts.ramdisk_only else None,
        firmware_state_report=opts.report_firmware,
        root_images_included=False, data_seed_included=False, device_writes_performed=False,
        hardware_boot_verified=False), indent=2) + "\n")


if __name__ == "__main__":
    main()
