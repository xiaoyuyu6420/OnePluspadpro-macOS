#!/usr/bin/env python3
"""Pair the scoped GPU kernel and signed driver for a connected desktop and its daily image."""
import argparse
import json
import os
from pathlib import Path
import plistlib
import runpy
import secrets
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid

from build_pad_scoped_imports import ADRENO, BFLOAT, MAP_RECOVERY, OUT, PRIMING
from build_pad_storage_payload import write_ufs_fat
from build_pad_turnip_tiles import GUARDED, ROOT, sha, trust_modules, write_json
from pad_recorded_bridge import RUNTIME_PATCHED_TREE, RUNTIME_REVISION


BASE = ROOT / "out/first-device-boot/opd2404-wifi-display-performance"
CORE_SCRIPTS = ROOT / "sources/UniXNU/scripts"
ADDON = runpy.run_path(str(CORE_SCRIPTS / "addon-add-dir.py"))
JOB = "Library/LaunchDaemons/org.unixnu.caihong.window-motion-once.plist"
PAYLOAD = "EFI/UniXNU/Payloads/kernel.macho"
WORKLOOP_PROFILES = ("fence-workloop", "on-demand-swap-history")
CP_PROFILES = ("cp-fence-clock", *WORKLOOP_PROFILES)
RUNTIME_PROFILE = "runtime-779eb522"
THERMAL_PROFILES = ("tsens-valid-retry", RUNTIME_PROFILE, *CP_PROFILES)
FENCE_PROFILES = ("scanout-fence-stages", *THERMAL_PROFILES)
SPLIT_CLEAN_PROFILES = ("parallel-scanout-clean", *FENCE_PROFILES)
SHADER_PROFILES = ("upstream-gpu-shaders", "display-queue-cleanup", *SPLIT_CLEAN_PROFILES)


def read(path):
    return json.loads(path.read_bytes())


def entries(path):
    rows = ADDON["read"](path)
    result = {n: (mode, data) for n, mode, data in rows}
    if len(result) != len(rows):
        raise ValueError(f"Duplicate addon entry in {path}")
    return result


def inventory(path):
    return {p.relative_to(path).as_posix(): sha(p) for p in path.rglob("*") if p.is_file()}


def compose(parent, dest, kernel, signature, normal, package_dir=OUT):
    dest.mkdir(exist_ok=True)
    if any((dest / name).exists() for name in ("boot-update.json", "host-verification.json")):
        raise FileExistsError(f"Existing image or device receipt in {dest}")
    manifest = read(parent / "payload-build.json")
    runtime = read(Path(manifest["metal_runtime"]))
    prior = read(parent / "kernel-build.json")
    assert sha(parent / "boot.fat") == manifest["payload"]["payload_sha256"]
    assert prior["kernel_sha256"] == manifest["payload"]["payload_kernel_sha256"]
    assert prior["selected_page_size"] == 16384 and manifest["cpu_count"] == 8
    for key in ("addon", "owner_trust"):
        assert sha(ROOT / runtime[key]["path"]) == runtime[key]["sha256"]
    for key, info in read(package_dir / "build.json").items():
        if key in ("addon", "owner_trust"):
            assert sha(ROOT / info["path"]) == info["sha256"]

    old = entries(GUARDED / "gpu-addon.bin")
    new = entries(package_dir / "gpu-addon.bin")
    assert old.keys() == new.keys()
    changed = {name for name in old if old[name] != new[name]}
    prefix = "GPUBundles/NativeAdrenoMetal.bundle/Contents/"
    assert changed == {prefix + name for name in ("MacOS/NativeAdrenoMetal", "MacOS/libvulkan_freedreno.dylib",
                                                   "Resources/gpu-build.json", "_CodeSignature/CodeResources")}
    data = entries(ROOT / runtime["addon"]["path"])
    assert all(data[name] == val for name, val in old.items() if name.startswith("GPUBundles/"))
    data.update({name: new[name] for name in changed})
    assert data["firmware/ath12k/WCN7850/hw2.0/join.txt"][1] == b"\n\n"
    if normal:
        assert JOB not in data
    else:
        previous = read(parent / "ap-settings.json")
        profile = dest / "ap-settings.json"
        if not profile.exists():
            write_json(profile, dict(ssid="caihong-" + secrets.token_hex(8), psk=secrets.token_hex(16), uuid=str(uuid.uuid4())))
        fresh = read(profile)
        for path in BASE.glob("*/ap-settings.json"):
            if path != profile:
                other = read(path)
                assert all(fresh[k] != other.get(k) for k in ("ssid", "psk", "uuid"))
        mode, body = data[JOB]
        for key in ("psk", "ssid"):
            assert body.count(previous[key].encode()) == 1
            body = body.replace(previous[key].encode(), fresh[key].encode())
        args = plistlib.loads(body)["ProgramArguments"][-1]
        assert args.index("corewlan-join-uptime") < args.index("window-open") and "iface.disassociate" not in args
        data[JOB] = mode, body
        runtime["measurement"] = "Attempt the public CoreWLAN association first, then run the desktop animation. Only live station and AP observations qualify it as connected."

    addon = dest / "addon.bin"
    ADDON["write"](addon, [(name, mode, body) for name, (mode, body) in data.items()])
    assert entries(addon) == data
    trust = dest / "owner-trust.bundle"
    previous_trust = ROOT / runtime["owner_trust"]["path"]
    hashes = [signature[key]["cdhash"] for key in ("plugin", "turnip")]
    subprocess.run([sys.executable, CORE_SCRIPTS / "trust-append-module.py", previous_trust, trust, *hashes], check=True)
    assert trust_modules(trust) == [*trust_modules(previous_trust), trust_modules(package_dir / "owner-trust.bundle")[-1]]
    runtime.update(plugin_metadata=str((package_dir / "plugin-build.json").relative_to(ROOT)),
                   addon=dict(path=str(addon.relative_to(ROOT)), sha256=sha(addon)),
                   owner_trust=dict(path=str(trust.relative_to(ROOT)), sha256=sha(trust)))
    write_json(dest / "runtime.json", runtime)
    target = dest / "kernel.macho"
    shutil.copyfile(ROOT / kernel["kernel"], target)
    assert sha(target) == kernel["kernel_sha256"]
    with target.open("rb") as binary:
        body = binary.read()
        assert b"OPD2404 A750 scoped-imports:" in body and b"country_ok=%u country_err=%u country_len=%u" in body
    del body

    image = dest / "boot.fat"
    token = secrets.randbits(64) or 1
    with tempfile.TemporaryDirectory(dir=dest) as tmp:
        stage, check = (Path(tmp) / n for n in ("stage", "readback"))
        stage.mkdir()
        check.mkdir()

        def extract(fat, directory):
            subprocess.run(["mcopy", "-s", "-i", fat, "::/EFI", directory], check=True)

        extract(parent / "boot.fat", stage)
        before = inventory(stage)
        fields = {"": "payload_kernel_sha256", ".adt": "adt_sha256",
                  ".gpuaddon": "gpu_addon_sha256", ".trustcache": "trust_cache_sha256"}
        for suffix, key in fields.items():
            assert before[PAYLOAD + suffix] == manifest["payload"][key]
        for suffix, path in (("", target), (".gpuaddon", addon), (".trustcache", trust)):
            shutil.copyfile(path, stage / (PAYLOAD + suffix))
        adt = stage / (PAYLOAD + ".adt")
        seed = struct.pack("<32sI", b"random-seed", 256)
        contents = adt.read_bytes()
        assert contents.count(seed) == 1
        offset = contents.index(seed) + len(seed)
        adt.write_bytes(contents[:offset] + secrets.token_bytes(256) + contents[offset + 256:])
        expected = inventory(stage)
        assert expected.keys() == before.keys()
        assert {p for p in expected if before[p] != expected[p]} == {PAYLOAD + s for s in fields}
        write_ufs_fat(stage, image, "UNIXNUPAD", 1024, token)
        extract(image, check)
        assert inventory(check) == expected

    marker = manifest["boot_trace"]
    with image.open("rb") as stream:
        stream.seek(marker["offset_bytes"])
        assert stream.read(marker["bytes"]) == struct.pack("<8sQ", b"PADBTINI", token) + bytes(marker["bytes"] - 16)
    marker["token"] = f"{token:016x}"
    digest = sha(image)
    for suffix, key in fields.items():
        manifest["payload"][key] = expected[PAYLOAD + suffix]
    manifest["payload"].update(kernel_sha256=kernel["kernel_sha256"], payload_sha256=digest, hardware_tested=False)
    manifest.update(base_kernel_sha256=kernel["kernel_sha256"], boot=str(image), metal_runtime=str(dest / "runtime.json"))
    write_json(dest / "kernel-build.json", dict(kernel, kernel=str(target.relative_to(ROOT))))
    write_json(dest / "payload-build.json", manifest)
    write_json(dest / "host-verification.json", dict(baseline=parent.name, boot_sha256=digest, parent_kernel_sha256=prior["kernel_sha256"],
               kernel_sha256=kernel["kernel_sha256"], scoped_driver_revision=ADRENO, native_page_bytes=16384,
               scope_owner=signature["scope_owner"], authenticated_bridge_sha256=signature["bridge"]["sha256"], strict_link=True, all_fat_entries_verified=True, boot_marker_verified=True, normal_resident_addon=normal,
               independent_wpa2_identity=not normal, unchanged_apple_trust_modules=True,
               guard_sha256=signature["upstream_guard_sha256"], turnip_sha256=signature["turnip"]["sha256"],
               metal_sha256=signature["plugin"]["sha256"], hardware_measurement=None))
    print(dest.name, digest, flush=True)


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    variants = parser.add_mutually_exclusive_group()
    variants.add_argument("--linked-quiet", action="store_true", help="Stage the linked-idle radio driver alongside the same recorded-import GPU")
    profiles = {
        "read-import-snoop": "Qualify cacheable read-only GPU imports",
        "submit-read-class": "Record CPU pin directions during submit",
        "scanout-clean": "Publish direct surfaces for read-only display DMA",
        "submit-read-worker": "Split large GPU-read-only import cleans across two threads",
        "rw-pin-snoop": "Snoop cached CPU-writable imports with read-only GPU permissions",
        "thermal-headroom": "Reduce the GPU ceiling near the cooldown threshold",
        "scanout-boundaries": "Count missed refreshes before and after programming the display",
        "upstream-gpu-shaders": "Pair the map-recovery kernel with the updated macOS shaders",
        "display-queue-cleanup": "Use the macOS timing predicate and gated queue cleanup with the same GPU package",
        "parallel-scanout-clean": "Split cache cleaning of the fenced BGRA surface before direct scanout",
        "scanout-fence-stages": "Locate the first physical refresh boundary during fenced surface preparation",
        "tsens-valid-retry": "Re-read GPU temperature sensors during a conversion and count floor triggers",
        "cp-fence-clock": "Use the command processor clock to time submitted GPU work on the sensor-retry kernel",
        "fence-workloop": "Deliver GPU fence snapshots directly to the display workloop and measure delivery latency",
        "on-demand-swap-history": "Query GPU progress for the swap history only when history is requested",
        RUNTIME_PROFILE: "Compare the updated metal2vulkan runtime on the measured A750 thermal-sensor kernel",
    }
    for name, description in profiles.items():
        variants.add_argument("--" + name, dest="gpu_profile", action="store_const", const=name, help=description)
    options = parser.parse_args()
    package_dir = OUT
    if options.linked_quiet:
        kernel = read(ROOT / "out/wifi-wcn7850/linked-quiet/kernel-build.json")
        suffix = "encode-arguments-linked-quiet"
        required = b"last_renew_ms=%llu last_ack_ms=%llu input_handed=%u input_accounted=%llu input_stalls=%u"
        if required not in (ROOT / kernel["kernel"]).read_bytes():
            raise ValueError("The selected kernel lacks the linked-radio observation")
    elif options.gpu_profile:
        suffix = options.gpu_profile
        archive = suffix
        if suffix in SHADER_PROFILES:
            package_dir = GUARDED.with_name("linux-metal-sheng-upstream-shaders")
        if suffix == RUNTIME_PROFILE:
            archive = "tsens-valid-retry"
            package_dir = GUARDED.with_name("linux-metal-sheng-runtime-779eb522")
        if suffix == "upstream-gpu-shaders":
            archive = "upstream-map-recovery"
        kernel = read(ROOT / "out/gpu-a750-inputs" / archive / "kernel-build.json")
        binary = (ROOT / kernel["kernel"]).read_bytes()
        if b"import_nc_old=%u import_wb_fresh=%u imported_read=%u read_maps=%llu" not in binary:
            raise ValueError("Kernel lacks the imported-memory cache observation")
        if (suffix != "read-import-snoop") and b"pin_ro_bytes=%llu pin_rw_bytes=%llu" not in binary:
            raise ValueError("Kernel lacks the submit pin classification")
        if (suffix not in ("read-import-snoop", "submit-read-class")) and b"scanout_clean_bytes=%llu" not in binary:
            raise ValueError("Kernel lacks the direct scanout measurement")
        if suffix == "submit-read-worker" and b"worker_bytes=%llu canceled_bytes=%llu" not in binary:
            raise ValueError("Kernel lacks the GPU read worker measurement")
        if suffix in ("rw-pin-snoop", "thermal-headroom", "scanout-boundaries") and b"rw_pin_snoop_bytes=%llu" not in binary:
            raise ValueError("Kernel lacks the writable-pin GPU read observation")
        if suffix in ("thermal-headroom", "scanout-boundaries") and b"rw_pin_snoop_bytes=%llu warm_limited=%u cooling=%u" not in binary:
            raise ValueError("Kernel lacks the cumulative thermal limit observations")
        if suffix in ("scanout-boundaries", *SHADER_PROFILES) and b"adjacent=%u before=%u after=%u both=%u" not in binary:
            raise ValueError("Kernel lacks physical refresh boundary observations")
        if suffix in ("display-queue-cleanup", *SPLIT_CLEAN_PROFILES) and b"timing_queries=%u queue_clears=%u discarded=%u" not in binary:
            raise ValueError("Kernel lacks the display queue observations")
        if suffix in SPLIT_CLEAN_PROFILES and b"clean_worker=%u clean_inline=%u clean_crossed=%u" not in binary:
            raise ValueError("Kernel lacks per-frame scanout clean observations")
        if suffix in FENCE_PROFILES and b"both=%u prep=%u,%u,%u,%u,%u" not in binary:
            raise ValueError("Kernel lacks the refresh boundary at each preparation stage")
        if suffix in THERMAL_PROFILES and b"tsens_retry_ok=%u tsens_invalid=%u busy_invalid=%u hot=%u" not in binary:
            raise ValueError("Kernel lacks GPU temperature retry and floor trigger counts")
        if suffix in CP_PROFILES and (not kernel.get("a750_cp_timestamps") or b"OPD2404 A750: CP submission timestamps enabled" not in binary):
            raise ValueError("Kernel lacks the command processor timestamp profile")
        if suffix in WORKLOOP_PROFILES and b"soft_consumed=%llu dispatch_us=%llu dispatch_crossed=%llu" not in binary:
            raise ValueError("Kernel lacks framebuffer completion dispatch observations")
        if suffix == "on-demand-swap-history" and b"history_capacity=%u history_skipped=%llu" not in binary:
            raise ValueError("Kernel lacks the on-demand swap history counters")
    else:
        kernel = read(BASE / "sheng-recorded-imports/kernel-build.json")
        suffix = "sheng-encode-arguments"
    signature = read(package_dir / "plugin-build.json")
    if suffix == RUNTIME_PROFILE:
        identity = signature["bridge"]["identity"]
        if identity["translator"] != RUNTIME_REVISION or identity["source_tree"] != RUNTIME_PATCHED_TREE:
            raise ValueError("The updated Metal bridge differs from its pinned and patched runtime")
    if suffix in SHADER_PROFILES:
        assert kernel["adreno_map_recovery_patch_sha256"] == sha(MAP_RECOVERY)
        assert signature["upstream_shader_patches"] == {p.name: sha(p) for p in (BFLOAT, *PRIMING)}
    if signature.get("scope_owner") != "recorded Vulkan command buffers" or signature.get("arm64e_indirect_calls") != "authenticated":
        raise ValueError("The desktop GPU requires import ownership tied to the actual submission")
    assert kernel["a750_scoped_imports"] and kernel["adreno_revision"] == ADRENO == signature["driver_revision"]
    assert kernel["mapping_complete"] and not (kernel["allow_missing"] or kernel["missing"] or kernel["stubbed"])
    assert kernel["selected_page_size"] == 16384 and kernel["wcn7850_stack_linked"]
    assert kernel["native_kernel_input_cpu_subtype"] == "0x80000002" and kernel["native_kernel_member_cpu_subtype"] == "0xc0000002"
    for parent, dest, normal in (("wifi-connected-window", suffix, False),
                                 ("resident-wifi-short-get", "resident-" + suffix, True)):
        compose(BASE / parent, BASE / dest, kernel, signature, normal, package_dir)


if __name__ == "__main__":
    main()
