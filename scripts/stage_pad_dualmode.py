#!/usr/bin/env python3
"""Stage OPD2404 dual-mode cover + Apple native battery + real SoC + touch/trackpad boot image."""
import argparse
import hashlib
import json
import secrets
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
import uuid
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from stage_pad_scoped_gpu import (
    ADDON, CORE_SCRIPTS, PAYLOAD, ROOT,
    entries, inventory, read, sha, trust_modules, write_json, write_ufs_fat,
)
from pad_adt_identity import add_board_serial_number, add_board_soc_name, add_board_syscfg_v2
from pad_adt_identity import _walk_adt
from build_pad_bluetooth import add_bluetooth_properties
from prepare_pad_touch_inputs import probe_firmware


def upgrade_nvram_proxy(data):
    """Expand volatile CHRP NVRAM bank to 32 KiB with both common and system partitions.

    macOS powerd stores battery-health in the system NVRAM namespace (40A0DDD2-...);
    the default 8 KiB bank only has a 2 KiB common partition and no system partition,
    causing powerd to fail writes with kIOReturnNoSpace -> 0xe00002ca every 10 seconds.
    """
    nodes = {}
    if _walk_adt(data, 0, (), nodes)[0] != len(data):
        raise ValueError("Unexpected ADT length before NVRAM upgrade")
    _, _, _, props = nodes[("chosen",)]
    if "nvram-bank-size" not in props or "nvram-proxy-data" not in props:
        return

    def chrp_header(name: bytes, size: int) -> bytearray:
        raw = bytearray(struct.pack("<BBH12s", 0x70, 0, size // 16, name))
        checksum = sum(raw)
        while checksum > 255:
            checksum = (checksum & 255) + (checksum >> 8)
        raw[1] = checksum
        return raw

    bank_size = 32768
    common_total = 16 + 12288
    system_total = 16 + 12288
    image = bytearray(bank_size)
    image[:16] = chrp_header(b"nvram", 32)
    off = 32
    image[off : off + 16] = chrp_header(b"common", common_total)
    off += common_total
    image[off : off + 16] = chrp_header(b"system", system_total)
    off += system_total
    image[off : off + 16] = chrp_header(b"free", bank_size - off)
    struct.pack_into("<I", image, 16, zlib.adler32(image[20:]) & 0xFFFFFFFF)

    bs_off, bs_len = props["nvram-bank-size"]
    if bs_len != 4:
        raise ValueError(f"Unexpected nvram-bank-size length: {bs_len}")
    struct.pack_into("<I", data, bs_off, bank_size)

    # Re-walk in case offsets are checked, then replace nvram-proxy-data in place.
    px_off, px_len = props["nvram-proxy-data"]
    old_padded = px_len + (-px_len % 4)
    new_blob = bytes(image)
    new_padded = new_blob + bytes(-len(new_blob) % 4)
    data[px_off - 4 : px_off + old_padded] = struct.pack("<I", len(new_blob)) + new_padded
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError("Invalid ADT after upgrading NVRAM proxy")


def add_touch_probe_firmware(data):
    nodes = {}
    if _walk_adt(data, 0, (), nodes)[0] != len(data):
        raise ValueError("Unexpected ADT length")
    start, count, end, props = nodes[("chosen",)]
    image = probe_firmware()
    name = "opd2404-nt36532-probe-fw"
    if name in props:
        offset, size = props[name]
        if data[offset:offset + size] != image:
            raise ValueError("Conflicting touch probe firmware")
        return
    data[end:end] = struct.pack("<32sI", name.encode(), len(image)) + image + bytes(-len(image) % 4)
    struct.pack_into("<I", data, start, count + 1)
    if _walk_adt(data, 0)[0] != len(data):
        raise ValueError("Invalid ADT after adding touch probe firmware")


def remove_owner_module(path, cdhash):
    """Remove the single-entry module owned by the archived executable."""
    digest = bytes.fromhex(cdhash)
    if len(digest) != 20:
        raise ValueError("Invalid archived executable CDHash")
    ident = uuid.uuid5(uuid.NAMESPACE_URL, "org.unixnu.owner:" + cdhash)
    expected = struct.pack("<I16sI", 2, ident.bytes, 1) + digest + bytes((2, 0, 0, 0))
    modules = trust_modules(path)
    if expected not in modules or any(digest in m for m in modules if m != expected):
        raise ValueError("Archived executable trust entry differs from its dedicated module")
    kept = [module for module in modules if module != expected]
    offsets = []
    offset = 4 + len(kept) * 4
    for module in kept:
        offsets.append(offset)
        offset += len(module)
    path.write_bytes(struct.pack(f"<{1 + len(kept)}I", len(kept), *offsets) + b"".join(kept))
    if trust_modules(path) != kept:
        raise ValueError("Owner trust readback differs after removing the executable entry")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--parent", type=Path,
                    default=ROOT / "out/power-caihong/wifi-serial-iris33-input-soc-diag")
    ap.add_argument("--kernel-build", type=Path,
                    default=ROOT / "evidence/direct-ufs-edge-kernel-build.json")
    ap.add_argument("--coverd", type=Path,
                    default=ROOT / "out/power-caihong/coverd")
    ap.add_argument("--audio-hal", type=Path, default=None)
    ap.add_argument("--gpu-bundle", type=Path, default=None,
                    help="Optional directory containing staging/NativeAdrenoMetal.bundle and plugin-build.json")
    ap.add_argument("--bt-encoding", type=int, default=3, choices=(1, 3),
                    help="ADT /arm-io/bluetooth transport-encoding (3 = native macOS UART HCI)")
    ap.add_argument("--extra-boot-args", type=str, default="",
                    help="Optional extra kernel boot-args appended to unixnu.toml")
    ap.add_argument("--output", type=Path,
                    default=ROOT / "out/power-caihong/hid-standard-dualmode")
    args = ap.parse_args()

    build = read(args.kernel_build)
    kernel = ROOT / build["kernel"]
    if not (build["selected_page_size"] == 16384 and build["mapping_complete"]
            and not build["missing"] and not build["stubbed"] and sha(kernel) == build["kernel_sha256"]):
        raise ValueError("Incomplete native 16 KiB kernel build")

    coverd_report = read(args.coverd / "report.json")
    coverd_bin = args.coverd / "bin/unixnu-coverd"
    coverd_plist = args.coverd / "Library/LaunchDaemons/org.unixnu.coverd.plist"
    if sha(coverd_bin) != coverd_report["sha256"]:
        raise ValueError("unixnu-coverd binary sha256 mismatch")

    previous = read(args.parent / "payload-build.json")
    payload = previous["payload"]
    runtime = read(Path(previous["metal_runtime"])) if previous.get("metal_runtime") and Path(previous["metal_runtime"]).is_file() else {}

    out = args.output.resolve()
    out.mkdir(mode=0o700, parents=True, exist_ok=False)
    image = out / "boot.fat"
    token = secrets.randbits(64) or 1

    with tempfile.TemporaryDirectory(dir=out) as tmp:
        tree = Path(tmp) / "build"
        verify = Path(tmp) / "readback"
        tree.mkdir()
        verify.mkdir()

        subprocess.run(["mcopy", "-s", "-i", args.parent / "boot.fat", "::/EFI", tree], check=True)
        before = inventory(tree)
        if before[PAYLOAD] != payload["payload_kernel_sha256"]:
            raise ValueError("Parent FAT kernel mismatch")

        # 1. Replace kernel.macho
        shutil.copyfile(kernel, tree / PAYLOAD)
        shutil.copyfile(kernel, out / "kernel.macho")

        # 2. Add unixnu-coverd + LaunchDaemon (and optional CoreAudio HAL bundle) to addon.bin
        addon_name = PAYLOAD + ".gpuaddon"
        addon_path = tree / addon_name
        files = entries(addon_path)
        files["bin/unixnu-coverd"] = (0o755, coverd_bin.read_bytes())
        files["Library/LaunchDaemons/org.unixnu.coverd.plist"] = (0o644, coverd_plist.read_bytes())
        rl_key = "Library/LaunchDaemons/org.unixnu.caihong.enable-remote-login.plist"
        if rl_key in files:
            rl_mode, rl_raw = files[rl_key]
            rl_text = rl_raw.decode("utf-8")
            old_guard = '[ ! -e "$state" ] || exit 0'
            heal_cmds = (
                '    /usr/bin/find /private/var/db/powerlog/Library/BatteryLife/Archives -maxdepth 1 -name \'powerlog_*.PLSQL*\' -delete 2&gt;/dev/null || :\n'
            )
            bad_ws_block = (
                '    ws_plist=/Library/Preferences/com.apple.windowserver.displays.plist\n'
                '    if [ -e "$ws_plist" ] &amp;&amp; /usr/bin/plutil -p "$ws_plist" 2&gt;/dev/null | /usr/bin/grep -q \'"Scale" =&gt; 1\' &amp;&amp; ! /usr/bin/plutil -p "$ws_plist" 2&gt;/dev/null | /usr/bin/grep -q \'"Wide" =&gt; 3000\'; then\n'
                '        /usr/bin/defaults delete /Library/Preferences/com.apple.windowserver.displays 2&gt;/dev/null || :\n'
                '        /bin/rm -f "$ws_plist" /Users/*/Library/Preferences/ByHost/com.apple.windowserver.displays.*.plist || :\n'
                '        /usr/bin/killall -9 cfprefsd 2&gt;/dev/null || :\n'
                '        /usr/bin/killall -9 WindowServer 2&gt;/dev/null || :\n'
                '    fi\n'
            )
            if bad_ws_block in rl_text:
                rl_text = rl_text.replace(bad_ws_block, "")
            new_guard = (
                'if [ -e "$state" ]; then\n'
                + heal_cmds +
                '    /bin/launchctl enable system/com.openssh.sshd || :\n'
                '    /bin/launchctl print system/com.openssh.sshd &gt;/dev/null 2&gt;&amp;1 || '
                '/bin/launchctl bootstrap system /System/Library/LaunchDaemons/ssh.plist || :\n'
                '    exit 0\n'
                'fi'
            )
            old_pl = "/usr/bin/find /private/var/db/powerlog/Library/BatteryLife/Archives -maxdepth 1 -name 'powerlog_*.PLSQL' ! -name 'powerlog_2026-*' -delete"
            new_pl = "/usr/bin/find /private/var/db/powerlog/Library/BatteryLife/Archives -maxdepth 1 -name 'powerlog_*.PLSQL*' -delete 2&gt;/dev/null || :; /bin/rm -f /Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/libvulkan_freedreno.dylib"
            if old_pl in rl_text:
                rl_text = rl_text.replace(old_pl, new_pl, 1)
            elif old_guard in rl_text:
                rl_text = rl_text.replace(old_guard, new_guard, 1)
            elif 'if [ -e "$state" ]; then\n    /bin/launchctl enable system/com.openssh.sshd' in rl_text:
                rl_text = rl_text.replace(
                    'if [ -e "$state" ]; then\n',
                    'if [ -e "$state" ]; then\n' + heal_cmds,
                    1,
                )
            files[rl_key] = (rl_mode, rl_text.encode("utf-8"))
        extra_cdhashes = [coverd_report["cdhash"]]
        audio_hal_report = None
        if args.audio_hal:
            audio_hal_report = read(args.audio_hal / "report.json")
            for rel, expected_sha in audio_hal_report["files"].items():
                src_file = args.audio_hal / rel
                if sha(src_file) != expected_sha:
                    raise ValueError(f"audio-hal file sha256 mismatch: {rel}")
                mode = 0o755 if "/MacOS/" in rel else 0o644
                files[rel] = (mode, src_file.read_bytes())
            extra_cdhashes.append(audio_hal_report["cdhash"])
        if args.gpu_bundle:
            gpu_meta = read(args.gpu_bundle / "plugin-build.json")
            gpu_src = args.gpu_bundle / "staging/NativeAdrenoMetal.bundle"
            prefix = "GPUBundles/NativeAdrenoMetal.bundle"
            for key in [k for k in list(files.keys()) if k == prefix or k.startswith(prefix + "/")]:
                del files[key]
            for path in sorted(gpu_src.rglob("*")):
                if path.is_file():
                    rel = f"{prefix}/{path.relative_to(gpu_src).as_posix()}"
                    mode = 0o755 if "/Contents/MacOS/" in rel else 0o644
                    files[rel] = (mode, path.read_bytes())
            extra_cdhashes.append(gpu_meta["plugin"]["cdhash"])
            if gpu_meta.get("turnip"):
                extra_cdhashes.append(gpu_meta["turnip"]["cdhash"])
            runtime["plugin_metadata"] = str((args.gpu_bundle / "plugin-build.json").relative_to(ROOT))
        ADDON["write"](addon_path, [(n, mode, data) for n, (mode, data) in files.items()])
        if entries(addon_path) != files:
            raise ValueError("Addon readback differs")

        # 3. Append cdhashes to trustcache (skip any already present)
        trust_name = PAYLOAD + ".trustcache"
        trust_path = tree / trust_name
        if sha(trust_path) != payload["trust_cache_sha256"]:
            raise ValueError("Parent trustcache sha256 mismatch")
        new_trust = out / "owner-trust.bundle"
        shutil.copyfile(trust_path, new_trust)
        cdhash = coverd_report["cdhash"]
        for h in extra_cdhashes:
            if not any(bytes.fromhex(h) in m for m in trust_modules(new_trust)):
                tmp_trust = Path(tmp) / f"trust-{h[:8]}.bundle"
                subprocess.run(
                    [sys.executable, str(CORE_SCRIPTS / "trust-append-module.py"),
                     str(new_trust), str(tmp_trust), h],
                    check=True,
                )
                if len(trust_modules(tmp_trust)) != len(trust_modules(new_trust)) + 1:
                    raise ValueError("Trustcache module count did not increment")
                shutil.copyfile(tmp_trust, new_trust)
        shutil.copyfile(new_trust, trust_path)

        # 4. Refresh ADT random-seed and verify board identity + SoC name
        adt_name = PAYLOAD + ".adt"
        adt_path = tree / adt_name
        adt_data = bytearray(adt_path.read_bytes())
        tag = struct.pack("<32sI", b"random-seed", 256)
        if adt_data.count(tag) != 1:
            raise ValueError("Missing random-seed in ADT")
        pos = adt_data.index(tag) + len(tag)
        adt_data[pos : pos + 256] = secrets.token_bytes(256)
        add_board_serial_number(adt_data)
        add_board_syscfg_v2(adt_data)
        add_board_soc_name(adt_data)
        add_touch_probe_firmware(adt_data)
        upgrade_nvram_proxy(adt_data)
        if build.get("bluetooth_linked"):
            add_bluetooth_properties(
                adt_data,
                encoding=args.bt_encoding,
                use_stock_address=build.get("bluetooth_stock_address", False),
            )
        adt_path.write_bytes(adt_data)

        config_name = "EFI/UniXNU/unixnu.toml"
        config = tree / config_name
        raw = config.read_text()
        old_args = payload["kernel_args"]
        entry_args = [e["args"] for e in tomllib.loads(raw)["entry"] if e["id"] == "xnu"]
        if entry_args != [old_args] or raw.count(old_args) != 1:
            raise ValueError("Boot loader and manifest disagree on XNU arguments")
        if args.extra_boot_args.strip():
            new_args = old_args
            if len((new_args + " " + args.extra_boot_args.strip()).encode("ascii")) > 1020:
                # Reclaim non-essential diagnostic args while preserving opd2404-boot-trace=1!
                new_args = new_args.replace(" armcpu-diagnostics=1", "")
                new_args = new_args.replace(" exec-log=0", "")
            new_args = new_args + " " + args.extra_boot_args.strip()
            if len(new_args.encode("ascii")) > 1020:
                raise ValueError(f"kernel_args too long: {len(new_args)}")
            config.write_text(raw.replace(old_args, new_args, 1))
            payload["kernel_args"] = new_args
        elif len(payload["kernel_args"].encode("ascii")) > 1020:
            raise ValueError(f"kernel_args too long: {len(payload['kernel_args'])}")

        after = inventory(tree)
        allowed = {PAYLOAD, adt_name, addon_name, trust_name, config_name}
        changed = {k for k in before.keys() & after.keys() if before[k] != after[k]}
        if before.keys() != after.keys() or not changed <= allowed:
            raise ValueError(f"Unexpected FAT diff: {changed}")

        # 6. Write boot.fat and verify full FAT readback
        write_ufs_fat(tree, image, "UNIXNUPAD", 1024, token)
        subprocess.run(["mcopy", "-s", "-i", image, "::/EFI", verify], check=True)
        if inventory(verify) != after:
            raise ValueError("boot.fat readback mismatch")
        shutil.copyfile(verify / addon_name, out / "addon.bin")

    # Verify boot trace marker
    trace = previous["boot_trace"]
    with image.open("rb") as f:
        f.seek(trace["offset_bytes"])
        if f.read(trace["bytes"]) != struct.pack("<8sQ", b"PADBTINI", token) + bytes(trace["bytes"] - 16):
            raise ValueError("Bad boot trace marker")
    trace["token"] = f"{token:016x}"

    payload.update(
        kernel_sha256=build["kernel_sha256"],
        payload_kernel_sha256=build["kernel_sha256"],
        payload_sha256=sha(image),
        adt_sha256=after[PAYLOAD + ".adt"],
        gpu_addon_sha256=after[PAYLOAD + ".gpuaddon"],
        trust_cache_sha256=after[PAYLOAD + ".trustcache"],
        hardware_tested=False,
    )
    runtime.update(
        addon=dict(path=str((out / "addon.bin").relative_to(ROOT)), sha256=payload["gpu_addon_sha256"]),
        owner_trust=dict(path=str((out / "owner-trust.bundle").relative_to(ROOT)), sha256=payload["trust_cache_sha256"]),
        coverd=dict(cdhash=cdhash, sha256=coverd_report["sha256"]),
    )
    write_json(out / "runtime.json", runtime)
    previous.update(
        boot=str(image),
        base_kernel_sha256=build["kernel_sha256"],
        metal_runtime=str(out / "runtime.json"),
    )
    previous["charger_profile"]["parent"] = args.parent.name
    previous["charger_profile"]["coverd_cdhash"] = cdhash
    previous["charger_profile"]["bluetooth_transport_encoding"] = args.bt_encoding
    write_json(out / "payload-build.json", previous)

    kb = dict(build)
    kb["kernel"] = str((out / "kernel.macho").relative_to(ROOT))
    write_json(out / "kernel-build.json", kb)

    print(
        f"STAGED: {out}\n"
        f"  boot.fat   = {payload['payload_sha256']}\n"
        f"  kernel     = {payload['kernel_sha256']}\n"
        f"  adt        = {payload['adt_sha256']}\n"
        f"  addon      = {payload['gpu_addon_sha256']}\n"
        f"  trustcache = {payload['trust_cache_sha256']}\n"
        f"  coverd     = {cdhash}\n"
        f"  kargs_len  = {len(payload['kernel_args'])}"
    )


if __name__ == "__main__":
    main()
