#!/usr/bin/env python3
"""Pair an OPD2404 charging kernel with the existing measured or everyday desktop."""
import argparse
import plistlib
import re
import secrets
import shutil
import struct
import subprocess
import tempfile
import sys
from pathlib import Path

from stage_pad_scoped_gpu import ADDON, BASE, JOB, PAYLOAD, ROOT, entries, inventory, read, sha, write_json, write_ufs_fat


def stage(parent, output, kernel_path, seconds, resident=False, wake_after=None, profile_system=False, ufs_interrupts=False, bounded_cache=False, *, frontend=None, quiet_exec=False, ufs_spin_us=None, native_bluetooth_uart=False, bluetooth_host_adapter=None, finish_cpu_bringup=None):
    host_address = ""
    if bluetooth_host_adapter:
        if not profile_system or resident or not re.fullmatch(r"hci[0-9]+", bluetooth_host_adapter):
            raise ValueError("The host link requires a local HCI adapter and a temporary system profile")
        adapter = Path("/sys/class/bluetooth") / bluetooth_host_adapter
        if not adapter.is_symlink():
            raise ValueError("Selected host Bluetooth adapter is unavailable")
        def adapter_property(key):
            return subprocess.check_output(["busctl", "--system", "get-property", "org.bluez",
                f"/org/bluez/{bluetooth_host_adapter}", "org.bluez.Adapter1", key], text=True).strip()
        address = re.fullmatch(r's "((?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2})"', adapter_property("Address"))
        if not address or adapter_property("AddressType") != 's "public"' or adapter_property("Powered") != "b true":
            raise ValueError("The temporary peer requires a powered local adapter with a public identity")
        host_address = address[1]
    if ufs_spin_us is not None and (not ufs_interrupts or not 0 <= ufs_spin_us <= 200):
        raise ValueError("The UFS spin budget requires IRQ completion and a value from 0 to 200 microseconds")
    if bounded_cache:
        frontend = "bounded-surfaces"
    if frontend not in (None, "bounded-surfaces", "compositor-budget", "video-surface-lifetime", "command-buffer-wait", "perf-metal-ci", "scoped-turnip-ci"):
        raise ValueError("Unknown OPD2404 frontend build")
    if wake_after is not None and (resident or not 45 <= wake_after <= seconds - 30):
        raise ValueError("The display wake must fall inside a bounded idle boot")
    if profile_system and resident:
        raise ValueError("System sampling requires a bounded boot")
    measure = wake_after is not None or profile_system
    build = read(kernel_path)
    if finish_cpu_bringup is None:
        finish_cpu_bringup = build.get("cpu_startup_completion", False)
    if native_bluetooth_uart and not (build.get("bluetooth_linked") and
            (build.get("bluetooth_transport_from_adt") or build.get("bluetooth_transport_encoding") == 3)):
        raise ValueError("The selected kernel does not take the serial transport encoding from the radio node")
    kernel = ROOT / build["kernel"]
    if not (build["selected_page_size"] == 16384 and build["mapping_complete"]
            and not build["missing"] and not build["stubbed"] and sha(kernel) == build["kernel_sha256"]):
        raise ValueError("Incomplete native kernel build")
    previous = read(parent / "payload-build.json")
    payload = previous["payload"]
    runtime = read(Path(previous["metal_runtime"]))
    verified = read(parent / "host-verification.json")
    if not (sha(parent / "boot.fat") == payload["payload_sha256"] == verified["boot_sha256"]
            and verified["kernel_sha256"] == payload["payload_kernel_sha256"]):
        raise ValueError("The parent desktop FAT differs from its receipt")
    output.mkdir(mode=0o700, parents=True, exist_ok=False)
    image = output / "boot.fat"
    token = secrets.randbits(64) or 1
    with tempfile.TemporaryDirectory(dir=output) as temporary:
        tree, verify = [Path(temporary) / name for name in ("build", "readback")]
        for dest in (tree, verify):
            dest.mkdir()
        subprocess.run(["mcopy", "-s", "-i", parent / "boot.fat", "::/EFI", tree], check=True)
        before = inventory(tree)
        if before[PAYLOAD] != payload["payload_kernel_sha256"] or before[PAYLOAD + ".adt"] != payload["adt_sha256"]:
            raise ValueError("Unexpected parent kernel or ADT")
        shutil.copyfile(kernel, tree / PAYLOAD)
        addon_name = PAYLOAD + ".gpuaddon"
        addon_path = tree / addon_name
        files = entries(addon_path)
        rewrite_addon = measure or frontend or JOB in files or build.get("iris33_linked")
        if rewrite_addon:
            if before[addon_name] != payload["gpu_addon_sha256"]:
                raise ValueError("Unexpected desktop addon")
            if build.get("iris33_linked"):
                from stage_pad_iris_firmware import stage as stage_video
                folder = Path(temporary) / "iris33"
                video = stage_video(folder, ROOT / "out/power-caihong/oneplus/vpu33_4v.mbn")
                entry = video["firmware_prefix"] + "/" + Path(video["file"]).name
                files[entry] = (0o600, (folder / entry).read_bytes())
            if JOB in files:
                if resident:
                    raise ValueError("A daily image cannot contain the connected animation job")
                mode, content = files[JOB]
                job = plistlib.loads(content)
                args = job["ProgramArguments"]
                marker = "echo corewlan-boot-token-" + previous["boot_trace"]["token"]
                lines = args[2].splitlines(keepends=True)
                if args[:2] != ["/bin/sh", "-c"] or lines.count(marker + "\n") != 1:
                    raise ValueError("Connected animation does not identify its parent boot")
                at = lines.index(marker + "\n")
                lines[at] = f"echo corewlan-boot-token-{token:016x}\n"
                if "/usr/bin/caffeinate " not in args[2]:
                    lines.insert(at + 1, '/usr/bin/caffeinate -di -w "$$" &\n')
                args[2] = "".join(lines)
                files[JOB] = mode, plistlib.dumps(job)
            if frontend:
                from stage_pad_scoped_gpu import CORE_SCRIPTS, trust_modules
                base = ROOT / "out/gpu-a750-inputs/linux-metal-sheng-upstream-shaders"
                package = base.with_name("linux-metal-caihong-" + frontend)
                if frontend == "scoped-turnip-ci":
                    base = base.with_name("linux-metal-caihong-scoped-turnip")
                else:
                    current_pkg = (ROOT / runtime["plugin_metadata"]).parent
                    if (current_pkg / "gpu-addon.bin").is_file():
                        base = current_pkg
                prior, updated = (entries(folder / "gpu-addon.bin") for folder in (base, package))
                prefix = "GPUBundles/NativeAdrenoMetal.bundle/Contents/"
                changed_files = {prefix + path for path in ("MacOS/NativeAdrenoMetal", "Resources/gpu-build.json",
                                                            "_CodeSignature/CodeResources")}
                if (prior.keys() != updated.keys() or {n for n in prior if prior[n] != updated[n]} != changed_files
                        or any(files.get(n) != content for n, content in prior.items() if n.startswith(prefix))):
                    raise ValueError("The signed cache build differs from the qualified frontend inputs")
                files.update({name: updated[name] for name in changed_files})
                trust_path = tree / (PAYLOAD + ".trustcache")
                if sha(trust_path) != payload["trust_cache_sha256"]:
                    raise ValueError("Parent trust receipt differs")
                signature = read(package / "plugin-build.json")
                target = output / "owner-trust.bundle"
                pkg_last = trust_modules(package / "owner-trust.bundle")[-1]
                append_hashes = [signature["plugin"]["cdhash"]]
                if len(pkg_last) == 2:
                    append_hashes.append(signature["turnip"]["cdhash"])
                subprocess.run([sys.executable, CORE_SCRIPTS / "trust-append-module.py", trust_path, target,
                                *append_hashes], check=True)
                if trust_modules(target) != [*trust_modules(trust_path), pkg_last]:
                    raise ValueError("Signed frontend trust entry differs")
                shutil.copyfile(target, trust_path)
                runtime.update(plugin_metadata=str((package / "plugin-build.json").relative_to(ROOT)),
                               owner_trust=dict(path=str(target.relative_to(ROOT)), sha256=sha(target)))
                payload["trust_cache_sha256"] = sha(target)
            def add_job(label, arguments):
                job = f"Library/LaunchDaemons/{label}.plist"
                if job in files:
                    raise ValueError(f"Duplicate measurement job {label}")
                files[job] = (0o644, plistlib.dumps(dict(Label=label, RunAtLoad=True,
                    ProgramArguments=arguments)))
            if wake_after is not None:
                label = "org.unixnu.caihong.wake-display-once"
                add_job(label, ["/bin/sh", "-c", f"/bin/rm -f /Library/LaunchDaemons/{label}.plist && /bin/sleep {wake_after} && exec /usr/bin/caffeinate -u -t 4"])
            if profile_system:
                add_job("org.unixnu.caihong.system-profile-once", ["/bin/sh", "-c",
                    (ROOT / "package/PadSystemProfile.sh").read_text(), "system-profile", f"{token:016x}", str(seconds),
                    (ROOT / "package/PadBluetoothProfile.pl").read_text(), host_address])
            ADDON["write"](addon_path, [(n, mode, data) for n, (mode, data) in files.items()])
            if entries(addon_path) != files:
                raise ValueError("Wake addon readback differs")
        adt = tree / (PAYLOAD + ".adt")
        data = bytearray(adt.read_bytes())
        stay = struct.pack("<32sI", b"opd2404-stay-in-macos", 4)
        daily_parent = data.count(stay) == 1 and struct.unpack_from("<I", data, data.index(stay) + len(stay))[0] == 1
        if resident and not daily_parent:
            raise ValueError("A resident boot requires the everyday desktop")
        if daily_parent:
            settings = [] if resident else [("opd2404-stay-in-macos", 1, 0),
                                             ("opd2404-desktop-window-seconds", 155, seconds)]
        else:
            settings = [("opd2404-desktop-window-seconds", 320, seconds),
                        ("opd2404-capture-second", 160, seconds // 2)]
        for name, old, new in settings:
            tag = struct.pack("<32sI", name.encode(), 4)
            if data.count(tag) != 1 or struct.unpack_from("<I", data, data.index(tag) + len(tag))[0] != old:
                raise ValueError(f"Unexpected desktop observation setting {name}")
            struct.pack_into("<I", data, data.index(tag) + len(tag), new)
        tag = struct.pack("<32sI", b"random-seed", 256)
        if data.count(tag) != 1:
            raise ValueError("Missing boot entropy property")
        pos = data.index(tag) + len(tag)
        data[pos:pos + 256] = secrets.token_bytes(256)
        from pad_adt_identity import add_board_serial_number, add_board_soc_name, add_board_syscfg_v2
        add_board_serial_number(data)
        add_board_syscfg_v2(data)
        add_board_soc_name(data)
        if build.get("bluetooth_linked"):
            from build_pad_bluetooth import add_bluetooth_properties
            # Production uses the qualified setting. Native UART is opt-in
            # because the stock daemon's vendor probe currently restarts it.
            encoding = 3 if native_bluetooth_uart else 1
            add_bluetooth_properties(data, encoding=encoding, use_stock_address=build.get("bluetooth_stock_address", False))
        adt.write_bytes(data)
        config = "EFI/UniXNU/unixnu.toml"
        options = {}
        if ufs_interrupts:
            options["opd2404-ufs-poll=1"] = "opd2404-ufs-poll=0"
            if ufs_spin_us is not None:
                if "native-ufs-spin-us=" in payload["kernel_args"]:
                    raise ValueError("Parent already supplies a UFS spin budget")
                options["opd2404-ufs-poll=1"] += f" native-ufs-spin-us={ufs_spin_us}"
        if quiet_exec:
            options["exec-log=1"] = "exec-log=0"
        if finish_cpu_bringup:
            settings = [arg for arg in payload["kernel_args"].split() if arg.startswith("armcpu-edge=")]
            if not settings:
                options["smp=1"] = "smp=1 armcpu-edge=1"
            elif settings == ["armcpu-edge=0"]:
                options["armcpu-edge=0"] = "armcpu-edge=1"
            elif settings != ["armcpu-edge=1"]:
                raise ValueError("Ambiguous ArmCpu startup options in parent image")
        if options:
            path = tree / config
            content = path.read_text()
            for old, new in options.items():
                if content.count(old) != 1 or payload["kernel_args"].split().count(old) != 1:
                    raise ValueError(f"Unexpected parent boot option {old}")
                content = content.replace(old, new)
                payload["kernel_args"] = payload["kernel_args"].replace(old, new)
            path.write_text(content)
        after = inventory(tree)
        changed = {k for k in before.keys() & after.keys() if before[k] != after[k]}
        allowed = {PAYLOAD, PAYLOAD + ".adt"}
        if options:
            allowed.add(config)
        if rewrite_addon:
            allowed.add(PAYLOAD + ".gpuaddon")
        if frontend:
            allowed.add(PAYLOAD + ".trustcache")
        if (before.keys() != after.keys() or not changed <= allowed
                or PAYLOAD + ".adt" not in changed or after[PAYLOAD] != build["kernel_sha256"]):
            raise ValueError("Unexpected change in charging image")
        write_ufs_fat(tree, image, "UNIXNUPAD", 1024, token)
        subprocess.run(["mcopy", "-s", "-i", image, "::/EFI", verify], check=True)
        if inventory(verify) != after:
            raise ValueError("Charging image FAT readback differs")
        if rewrite_addon:
            shutil.copyfile(verify / (PAYLOAD + ".gpuaddon"), output / "addon.bin")
    if rewrite_addon:
        payload["gpu_addon_sha256"] = after[PAYLOAD + ".gpuaddon"]
        runtime["addon"] = dict(path=str((output / "addon.bin").relative_to(ROOT)), sha256=payload["gpu_addon_sha256"])
        if wake_after is not None:
            runtime["temporary_display_wake_after_seconds"] = wake_after
        if profile_system:
            runtime["temporary_system_profile"] = True
        write_json(output / "runtime.json", runtime)
        previous["metal_runtime"] = str(output / "runtime.json")
    trace = previous["boot_trace"]
    with image.open("rb") as stream:
        stream.seek(trace["offset_bytes"])
        if stream.read(trace["bytes"]) != struct.pack("<8sQ", b"PADBTINI", token) + bytes(trace["bytes"] - 16):
            raise ValueError("Bad boot trace marker")
    trace["token"] = f"{token:016x}"
    payload.update(kernel_sha256=build["kernel_sha256"], payload_kernel_sha256=build["kernel_sha256"],
                   payload_sha256=sha(image), adt_sha256=after[PAYLOAD + ".adt"], hardware_tested=False)
    previous.update(boot=str(image), base_kernel_sha256=build["kernel_sha256"])
    previous["charger_profile"] = dict(parent=parent.name, resident=resident, daily_addon=daily_parent)
    if frontend == "bounded-surfaces":
        previous["charger_profile"]["surface_cache_bytes_per_process"] = 256 << 20
    if frontend == "compositor-budget":
        previous["charger_profile"]["compositor_working_set_advisory"] = "min(hw.memsize / 32, 512 MiB)"
    if frontend in ("video-surface-lifetime", "command-buffer-wait"):
        previous["charger_profile"]["video_surface_use_until_gpu_completion"] = True
    if frontend == "command-buffer-wait":
        previous["charger_profile"]["command_buffer_encode_wait"] = True
    if ufs_interrupts:
        previous["charger_profile"]["ufs_completion_irq"] = 297
        if ufs_spin_us is not None:
            previous["charger_profile"]["ufs_spin_us"] = ufs_spin_us
    if build.get("bluetooth_linked"):
        previous["charger_profile"]["bluetooth_transport_encoding"] = encoding
    if quiet_exec:
        previous["charger_profile"]["trace_all_process_exec_exit"] = False
    if finish_cpu_bringup:
        previous["charger_profile"]["finish_cpu_bringup"] = True
    if wake_after is not None:
        previous["charger_profile"]["temporary_display_wake_after_seconds"] = wake_after
    if profile_system:
        previous["charger_profile"]["temporary_system_profile"] = True
        if bluetooth_host_adapter:
            previous["charger_profile"]["temporary_host_bluetooth_adapter"] = bluetooth_host_adapter
    # Archive the actual linked file so the globally updated build cannot stale this receipt.
    shutil.copyfile(kernel, output / "kernel.macho")
    build["kernel"] = str((output / "kernel.macho").relative_to(ROOT))
    write_json(output / "kernel-build.json", build)
    write_json(output / "payload-build.json", previous)
    verified.update(baseline=parent.name, parent_kernel_sha256=before[PAYLOAD],
                    kernel_sha256=build["kernel_sha256"], boot_sha256=payload["payload_sha256"],
                    boot_token=trace["token"], normal_resident_addon=resident,
                    all_fat_entries_verified=True, boot_marker_verified=True, hardware_measurement=None)
    write_json(output / "host-verification.json", verified)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--seconds", type=int, default=120, choices=range(60, 361), metavar="60..360")
    parser.add_argument("--kernel", type=Path, default=ROOT / "evidence/direct-ufs-kernel-build.json")
    parser.add_argument("--wake-after", type=int, help="Wake the display once during a bounded idle measurement")
    parser.add_argument("--system-profile", action="store_true", help="Capture stock macOS process, CPU, disk and VM accounting")
    parser.add_argument("--bluetooth-host-adapter", help="Exercise a temporary LE connection to this computer's named adapter")
    parser.add_argument("--ufs-interrupts", action="store_true", help="Use the stock UFS completion IRQ of the OPD2404")
    parser.add_argument("--ufs-spin-us", type=int, help="Microseconds to wait on the issuing CPU before sleeping for the UFS interrupt")
    parser.add_argument("--native-bluetooth-uart", action="store_true", help="Select the stock macOS UART path for WCN7850 initialization work")
    parser.add_argument("--quiet-exec", action="store_true", help="Disable bring-up console output for every process exec and exit")
    parser.add_argument("--finish-cpu-bringup", action="store_true", default=None, help="Enable ArmCpu startup completion when restaging a legacy build record")
    cache = parser.add_mutually_exclusive_group()
    cache.add_argument("--bounded-surface-cache", dest="frontend", action="store_const", const="bounded-surfaces", help="Use the board frontend with bounded reusable surface imports")
    cache.add_argument("--compositor-cache-budget", dest="frontend", action="store_const", const="compositor-budget", help="Give the compositor a board-sized cache advisory")
    cache.add_argument("--video-surface-lifetime", dest="frontend", action="store_const", const="video-surface-lifetime", help="Hold planar video surfaces through GPU completion")
    cache.add_argument("--command-buffer-wait", dest="frontend", action="store_const", const="command-buffer-wait", help="Wait for the requested Metal command buffer's encoding")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--idle-desktop", action="store_true", help="Bound the everyday desktop without the GPU animation")
    mode.add_argument("--resident", action="store_true", help="Keep the everyday desktop running")
    args = parser.parse_args()
    if args.wake_after is not None and not args.idle_desktop:
        parser.error("--wake-after requires --idle-desktop")
    parent = "resident-tsens-valid-retry" if args.idle_desktop or args.resident else "connected-tsens-valid-retry"
    stage(BASE / parent, args.output.resolve(), args.kernel, args.seconds, args.resident, args.wake_after, args.system_profile, args.ufs_interrupts,
          frontend=args.frontend, quiet_exec=args.quiet_exec, ufs_spin_us=args.ufs_spin_us,
          native_bluetooth_uart=args.native_bluetooth_uart, bluetooth_host_adapter=args.bluetooth_host_adapter,
          finish_cpu_bringup=args.finish_cpu_bringup)
