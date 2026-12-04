#!/usr/bin/env python3
"""Read an OPD2404 boot trace from Android, recovery or a Boot partition image."""

import argparse
import base64
import binascii
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import shlex
import struct

from pad_efi_memory_audit import PROPERTY_BYTES, decode_efi_memory_audit
from prepare_pad_ufs_gpt import ROOT, PadRecoveryADB, RECOVERY_BINARY_SHA256, require, snapshot


def read_thermal_observation(text):
    observation = {}
    if match := re.search(rb"^OPD2404 thermal: (stage=[^\n]+)\n", text, re.M):
        fields = dict(re.findall(r"(\w+)=([^\s]+)", match[1].decode("ascii")))
        temperatures = {}
        for group in ("d0", "d1", "d2", "d3", "cpuss", "gpu", "modem", "other"):
            if values := re.fullmatch(r"(-|-?\d+\.\d)/(-|-?\d+\.\d)", fields.get(group, "")):
                temperatures[group] = {name: None if value == "-" else float(value)
                                       for name, value in zip(("current", "peak"), values.groups())}
        sensors = {key: int(fields[key]) for key in ("stage", "n", "busy", "invalid_sensors")
                   if fields.get(key, "").isdecimal()}
        if fields.get("sample") in ("pending", "busy", "unavailable"):
            sensors["status"] = fields["sample"]
        for key in ("valid", "over"):
            if re.fullmatch(r"[0-9a-f]+(?:,[0-9a-f]+){2}", fields.get(key, "")):
                sensors[key] = [int(mask, 16) for mask in fields[key].split(",")]
        if re.fullmatch(r"[0-9a-f]+", fields.get("incomplete", "")):
            sensors["incomplete"] = int(fields["incomplete"], 16)
        observation["sensors"] = {**sensors, "temperature_c": temperatures}
    if match := re.search(rb"^OPD2404 thermal-level: (st=[^\n]+)\n", text, re.M):
        fields = dict(re.findall(r"(\w+)=([^\s]+)", match[1].decode("ascii")))
        level = {key: int(fields[key]) for key in ("st", "high", "rounds", "chg", "stale", "invalid", "count", "list")
                 if re.fullmatch(r"-?\d+", fields.get(key, ""))}
        if value := re.fullmatch(r"(\d+)\(([a-z]+)\)", fields.get("level", "")):
            level.update(level=int(value[1]), name=value[2])
        if re.fullmatch(r"[0-9a-f]+", fields.get("missing", "")):
            level["missing"] = int(fields["missing"], 16)
        if re.fullmatch(r"\d+/\d+/\d+", fields.get("open", "")):
            level["clients"] = dict(zip(("opened", "refused", "closed"), map(int, fields["open"].split("/"))))
        level["reads_by_pid"] = {int(key[3:]): int(value) for key, value in fields.items()
                                 if key.startswith("pid") and key[3:].isdecimal() and value.isdecimal()}
        observation["pressure"] = level
    return observation


def desktop_charging_intervals(polls, sessions, *, window_ms=None, usb_online=True):
    """Summarize complete PM8550 polls under one power source and macOS session."""
    # USB_ADAP_TYPE names come from the OnePlus Pad Pro oplus_hal_sm8450 driver.
    adapters = {**dict(enumerate(("Unknown", "SDP", "DCP", "CDP", "ACA", "C",
                                  "PD", "PD_DRP", "PD_PPS", "BrickID"))),
                0x80: "HVDCP", 0x81: "HVDCP_3", 0x82: "HVDCP_3P5"}
    # Offline readings need the battery fields and USB online bit, but no VBUS or IBUS.
    required = (0x3ff | (1 << 16)) if usb_online else 0xff
    groups = []
    active = None
    last_poll = None
    for row in polls:
        session = next((s for s in reversed(sessions) if s["sample"] <= row["sample"]), None)
        if (not session or not all(session["pids"].get(k) for k in ("WindowServer", "loginwindow", "Finder", "Dock"))
                or not row.get("up") or row.get("published") != 1 or row.get("valid", 0) & required != required
                or not isinstance(row.get("uptime_ms"), int) or row.get("online") != int(usb_online)
                or row.get("cycles", 0) <= 0 or (usb_online and row.get("usb_uv", 0) <= 0)
                or (not usb_online and (row.get("batt_uv", 0) <= 0
                    or not isinstance(row.get("batt_ua"), int) or not isinstance(row.get("uah"), int)))):
            active = None
            last_poll = row.get("cycles")
            continue
        if row["cycles"] == last_poll:
            continue
        last_poll = row["cycles"]
        # Filter only after identifying the first stored observation of a
        # completed poll. A repeated sample may straddle an AppKit marker.
        if window_ms is not None and not window_ms[0] <= row["uptime_ms"] <= window_ms[1]:
            active = None
            continue
        key = (session["sample"], row["adapter"] if usb_online else None)
        # The kernel polls at least every 10 s. Split gaps over 35 s rather
        # than attribute an unobserved cable change to either source.
        if (active is None or active[0] != key or row["cycles"] <= active[1][-1]["cycles"]
                or not 0 < row["uptime_ms"] - active[1][-1]["uptime_ms"] <= 35000):
            active = (key, [])
            groups.append(active)
        active[1].append(row)
    intervals = []
    for (_, adapter), rows in groups:
        first, last = rows[0], rows[-1]
        duration = last["uptime_ms"] - first["uptime_ms"]
        change = last["uah"] - first["uah"]
        if not usb_online:
            if len(rows) < 2:
                continue
            # Positive current and power mean discharge at the battery terminals.
            power_mw = [r["batt_uv"] * r["batt_ua"] // 10**9 for r in rows]
            intervals.append(dict(first_ms=first["uptime_ms"], last_ms=last["uptime_ms"],
                duration_ms=duration, polls=len(rows), battery_power_mw_range=[min(power_mw), max(power_mw)],
                battery_current_ua_range=[min(r["batt_ua"] for r in rows), max(r["batt_ua"] for r in rows)],
                charge_counter_delta_uah=change,
                sustained_net_discharge=(duration >= 60000 and len(rows) >= 3 and change < 0
                                         and all(r["batt_ua"] > 0 for r in rows))))
            continue
        intervals.append(dict(
            adapter_id=adapter, adapter=adapters.get(adapter, "unclassified"),
            first_ms=first["uptime_ms"], last_ms=last["uptime_ms"], duration_ms=duration, polls=len(rows),
            usb_input_mw_range=[f(r["usb_uv"] * r["usb_ua"] // 10**9 for r in rows) for f in (min, max)],
            battery_current_ua_range=[f(r["batt_ua"] for r in rows) for f in (min, max)],
            charge_counter_delta_uah=change,
            sustained_net_charge=(duration >= 60000 and len(rows) >= 3 and change > 0
                                  and all(r["status"] == 1 and r["batt_ua"] < 0 for r in rows))))
    return intervals


def read_scanout(raw, token, output, first_sector=231, image="scanout.ppm"):
    offset = first_sector * 4096
    magic = raw[offset:offset + 8]
    if magic not in (b"PADBTFB1", b"PADBTFB2"):
        return None
    header = struct.Struct("<8sQIHHHHIQII" if magic == b"PADBTFB2" else "<8sQIHHHHI")
    _, sample_token, generation, index, count, width, height, frame, *metadata = header.unpack_from(raw, offset)
    bytes_needed = width * height * 2
    block_size = 4096 - header.size
    if (sample_token != token or index or not frame or
            width != 256 or not height or not 1 <= count <= 24 or
            count != (bytes_needed + block_size - 1) // block_size):
        return None
    if metadata:
        elapsed_ms, state, after_unlock = metadata
        if state not in (0, 1, 2, 3) or after_unlock not in (0, 1) or (after_unlock and state != 2):
            return None
    chunks = []
    for index in range(count):
        start = offset + index * 4096
        if header.unpack_from(raw, start) != (magic, token, generation, index, count, width, height, frame, *metadata):
            return None
        chunks.append(raw[start + header.size:start + 4096])
    pixels = bytearray()
    non_black_pixels = 0
    for (word,) in struct.iter_unpack("<H", b"".join(chunks)[:bytes_needed]):
        non_black_pixels += word != 0
        red, green, blue = word >> 11, (word >> 5) & 63, word & 31
        pixels.extend(((red << 3) | (red >> 2), (green << 2) | (green >> 4), (blue << 3) | (blue >> 2)))
    (output / image).write_bytes(f"P6\n{width} {height}\n255\n".encode("ascii") + pixels)
    result = {"image": image, "sample": generation, "frame": frame, "width": width, "height": height,
              "non_black_pixels": non_black_pixels}
    if metadata:
        result.update(elapsed_ms=elapsed_ms, console_state={0: "unknown", 1: "locked", 2: "unlocked",
                      3: "asleep"}[state], presented_after_unlock=bool(after_unlock))
    return result


def read_live_trace(args, hardware_serial, offset, size):
    adb = PadRecoveryADB(hardware_serial)
    if args.host:
        from pad_remote_boot import connect
        adb = connect(args.host, None)
    if args.recovery_plan:
        plan = json.loads((args.recovery_plan / "plan.json").read_text())
        info = plan["identity"]
        require(adb.run("get-state", capture_output=True, text=True).stdout.strip() == "recovery"
                and adb.shell("getprop ro.boot.serialno") == hardware_serial == info["hardware_serial"]
                and adb.shell("sha256sum /system/bin/recovery").split()[0] == RECOVERY_BINARY_SHA256
                and info["disk"] == "/dev/block/sda" and info["sector"] == 4096,
                "wrong device, recovery or plan for Boot trace")
        current = snapshot(adb, info)
        require(current.primary == (args.recovery_plan / "gpt-primary.after").read_bytes()
                and current.backup == (args.recovery_plan / "gpt-backup.after").read_bytes(),
                "on-device GPT differs from the installed trace partition plan")
        part = next(p for p in current.entries if p["index"] == 15)
        require(part["name"] == "unixnu-boot" and (part["end"] - part["start"] + 1) * info["sector"] == 1 << 30,
                "unexpected Boot partition")
        start = part["start"] * info["sector"] // 512
        system_check = '[ "$(getprop ro.orangefox.boot)" = 1 ]'
    else:
        start = adb.shell("su -c 'cat /sys/class/block/sda15/start'").strip()
        require(start.isdecimal(), "unexpected Boot partition start")
        system_check = '[ "$(getprop ro.product.model)" = OPD2404 ] && [ "$(getprop sys.boot_completed)" = 1 ]'
    command = f"""set -e
set -o pipefail
{system_check} || exit 1
[ "$(getprop ro.serialno)" = {shlex.quote(hardware_serial)} ]
[ "$(readlink -f /dev/block/by-name/unixnu-boot)" = /dev/block/sda15 ]
[ "$(cat /sys/class/block/sda15/start)" = {start} ]
[ "$(blockdev --getsize64 /dev/block/sda15)" = 1073741824 ]
dd if=/dev/block/sda15 bs=4096 skip={offset // 4096} count={size // 4096} status=none | base64
"""
    reader = "sh" if args.recovery_plan else "su"
    # Root may still translate LF even when adb disables its own PTY.
    encoded = adb.run("shell", "-T", shlex.join([reader, "-c", command]),
                      capture_output=True, timeout=15).stdout
    try:
        return base64.b64decode(encoded.replace(b"\r", b"").replace(b"\n", b""), validate=True)
    except binascii.Error as error:
        raise ValueError("The tablet returned an invalid base64 trace") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--checkpoint", choices=("boot-trace", "graphics-console-trace"), default="boot-trace")
    parser.add_argument("--manifest", type=Path, help="Saved payload build manifest for the Boot image")
    transport = parser.add_mutually_exclusive_group()
    transport.add_argument("--host", help="Read the bound tablet over its paired Android Wi-Fi connection")
    transport.add_argument("--recovery-plan", type=Path,
                           help="Read the 12 GB tablet's Boot partition against its installed GPT")
    transport.add_argument("--image", type=Path, help="Read a complete 1 GiB Boot partition backup offline")
    args = parser.parse_args()

    manifest_path = args.manifest or ROOT / f"evidence/direct-ufs-{args.checkpoint}-build.json"
    manifest = json.loads(manifest_path.read_text())
    trace = manifest["boot_trace"]
    offset, size = (1023 << 20), (1 << 20)
    require(manifest.get("checkpoint") == args.checkpoint and trace["offset_bytes"] == offset
            and trace["bytes"] == size, "Unexpected OPD2404 trace geometry in the manifest")
    token = int(trace["token"], 16)
    require(0 < token < 1 << 64, "Invalid OPD2404 boot trace token")
    hardware_serial = "!!!!!!!!"
    if args.image:
        with args.image.open("rb") as image:
            require(image.seek(0, 2) == offset + size, "Expected a complete 1 GiB Boot partition image")
            image.seek(offset)
            raw = image.read(size)
    else:
        raw = read_live_trace(args, hardware_serial, offset, size)
    require(len(raw) == size, f"Expected {size} boot trace bytes, received {len(raw)}")
    require(struct.unpack_from("<8sQ", raw) == (b"PADBTINI", token), "The Boot trace belongs to another image")
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / "boot-trace.bin").write_bytes(raw)

    header = struct.Struct("<8sQIIII")
    records = []
    a750 = {}
    a750_phases = {}
    gop_progress = []
    latest_irq = None
    latest_cpu = None
    latest_ram = None
    latest_vnodes = None
    peak_vnodes = 0
    desktop_sessions = []
    desktop_exits = {}
    authd_peer_lookups = {}
    live_tcr = set()
    library_errors = {}
    panel_registers = {}
    dsi_hosts = {}
    dsi_lp_hosts = {}
    flips = []
    gop_source_cache = []
    touch_transport = []
    touch_wire = []
    power_button = []
    charger_samples = {"charger-link": [], "pmic": []}
    backlight_handoff = {}
    backlight_transitions = []
    backlight_windows = []
    display_power = []
    pogo_keyboard = []
    iris33 = []
    iris33_boot = []
    iris33_video = []
    iris33_vtpv = []
    iris_samples = {None: iris33, b"-boot": iris33_boot, b"-video": iris33_video, b"-vtpv": iris33_vtpv}
    iris33_first_failures = {}
    gop_copy_timing = []
    changing = ("GMU-DMA-phase", "CP-phase", "graphics-progress", "scanout-formats", "memory", "dvfs",
                "coherence", "table-switch", "display-wake", "swap-queue", "cache-ranges", "job-time", "submit-time", "retire-groups", "scoped-imports")
    a750_line = re.compile(
        rb"^OPD2404 A750 (clocks|RPMh|CX|SMMU-clock|SMMU|DMA-routes|DMA-banks|GMU-clock|GMU-DMA|"
        rb"GMU-DMA-phase|GMU-firmware|HFI|GX|GPU-DMA|CP|CP-phase|ZAP|BO|client-VM|graphics|graphics-progress|"
        rb"scanout-formats|memory|dvfs|coherence|system-cache|table-switch|display-wake|swap-queue|cache-ranges|"
        rb"job-time|submit-time|retire-groups|scoped-imports): ([^\n]+)$",
        re.MULTILINE,
    )
    gop_line = re.compile(rb"^OPD2404 GOP: ([^\n]+)$", re.MULTILINE)
    swap_geometry = []
    swap_geometry_line = re.compile(
        rb"^OPD2404 IOMFB geometry: (first|latest) count=(\d+) gates=([0-9a-f]+)"
        rb" expected=(\d+,\d+) request=(\d+,\d+) rect0=(\d+,\d+,\d+,\d+)"
        rb" rect1=(\d+,\d+,\d+,\d+) options=([0-9a-f]+,[0-9a-f]+(?:,[0-9a-f]+)?)"
        rb"(?: intent=([0-9a-f]+))?$", re.MULTILINE)
    dpu_retirement = []
    dpu_recovery = []
    gop_copy_line = re.compile(rb"^OPD2404 GOP copy: last_us=(\d+)(?: parallel=(\d+) inline_tail=(\d+)"
                               rb"(?: bgra_parallel=(\d+) bgra_inline_tail=(\d+))?)?$", re.MULTILINE)
    panel_line = re.compile(rb"^OPD2404 panel registers: sample=(\d+) (phase=[^\n]+)$", re.MULTILINE)
    panel_timings = {}
    timing_line = re.compile(rb"^OPD2404 timing: (link=[^\n]+)$", re.MULTILINE)
    panel_vfp = None
    panel_vfp_line = re.compile(
        rb"^OPD2404 VFP: stage=(?P<stage>[1-3]) lines=(?P<lines>\d+) first=(?P<first>\d+)"
        rb" attempts=(?P<attempts>\d+) valid=(?P<valid>\d+) rejected=(?P<rejected>\d+)"
        rb" common=(?P<common>\d+) common_frames=(?P<common_frames>\d+) max_skew=(?P<max_skew>\d+)"
        rb" max_read_ns=(?P<max_read_ns>\d+) common_span_ns=(?P<common_span_ns>\d+)\n", re.MULTILINE)
    panel_ahb_cbcr = None
    panel_ahb_line = re.compile(rb"^OPD2404 panel AHB: samples=([12]) before=([0-9a-f]{8}) after=([0-9a-f]{8})$",
                                re.MULTILINE)
    panel_mode = None
    panel_mode_line = re.compile(rb"^OPD2404 panel mode: stage=(\d+) hz=(\d+) counters=(\d+),(\d+)$", re.MULTILINE)
    wifi_power = None
    cpu_clocks = []
    cpu_load = []
    cpu_frame_policy = []
    thermal = []
    efi_memory_chunks = {}
    efi_memory_unavailable = False
    system_rows = {name: [] for name in ("rtc", "bluetooth", "hci-close", "storage-wait", "surface-cache", "sleep")}
    system_hex_fields = {
        "bluetooth": {"fw", "mode", "status", "dfs", "lines", "product", "soc", "rom", "patch"},
        "sleep": {"pdc", "gic"},
    }
    cadence = []
    presentation_time = []
    display_interrupts = []
    vblank = []
    fence_queries = []
    radio_messages = {}
    radio_message = re.compile(rb"^OPD2404 radio log (\d+) ([^\n]*)$", re.MULTILINE)
    cadence_line = re.compile(rb"^OPD2404 direct cadence: consecutive=(\d+) longest=(\d+) adjacent=(\d+)"
                              rb"(?: before=(\d+) after=(\d+) both=(\d+)"
                              rb"(?: prep=(\d+),(\d+),(\d+),(\d+),(\d+))?)?$", re.MULTILINE)
    refresh = None
    clock_line = re.compile(rb"^OPD2404 EPSS: running_khz=([0-9,]+) vote_khz=([0-9,]+)$", re.MULTILINE)
    cpu_load_line = re.compile(rb"^OPD2404 CPU load: window_ms=(\d+) busy_permille=(\d+(?:,\d+){7})$", re.MULTILINE)
    cpu_frame_policy_line = re.compile(rb"^OPD2404 CPU frame policy: ([a-z0-9_= ]+)$", re.MULTILINE)
    efi_memory_line = re.compile(rb"^OPD2404 EFI memory audit: offset=(\d+) hex=([0-9a-f]+)$", re.MULTILINE)
    refresh_line = re.compile(rb"^OPD2404 IOMFB mode: [^\n]+ hz=(\d+) refresh_calls=(\d+) published=(\d+)$", re.MULTILINE)
    wifi_power_line = re.compile(rb"^OPD2404 WiFi power: (step=[^\n]+)$", re.MULTILINE)
    ath12k = []
    ath12k_line = re.compile(rb"^OPD2404 ath12k: (stage=[^\n]+)\nOPD2404 ath12k startup: ([^\n]*)", re.MULTILINE)
    wifi_pcie = None
    wifi_line = re.compile(rb"^OPD2404 WiFi PCIe: (stage=[^\n]+)$", re.MULTILINE)
    dpu_domain = None
    dpu_domain_line = re.compile(rb"^OPD2404 DPU domain: (stage=[^\n]+)$", re.MULTILINE)
    dsi_host_line = re.compile(rb"^OPD2404 DSI host: sample=(\d+) link=(\d+) (ctrl=[^\n]+)$", re.MULTILINE)
    dsi_lp_line = re.compile(rb"^OPD2404 DSI LP: link=([01]) (hw=[^\n]+ split=[0-9a-f]{8})$", re.MULTILINE)
    flip_line = re.compile(rb"^OPD2404 flip: stage=(\d+) submitted=(\d+) latched=(\d+) slow=(\d+) latch_us=(\d+)"
                           rb"(?: views=(\d+):(\d+))?(?: map_us=(\d+) flush_us=(\d+))?(?: direct=(\d+))?"
                           rb"(?: polls=(\d+) scanline_waits=(\d+))?$", re.MULTILINE)
    touch_wire_line = re.compile(rb"^OPD2404 touch-wire: (stage=[^\n]+)$", re.MULTILINE)
    touch_line = re.compile(rb"^OPD2404 touch: (stage=[^\n]+)$", re.MULTILINE)
    irq_line = re.compile(rb"^OPD2404 IRQ totals: ([^\n]+)$", re.MULTILINE)
    cpu_line = re.compile(rb"^OPD2404 CPU online: ([^\n]+)$", re.MULTILINE)
    ram_line = re.compile(
        rb"^OPD2404 RAM: actual=(\d+) maximum=(\d+) outside_pages=(\d+) "
        rb"outside_refused=(\d+) page_bytes=(\d+)(?: eligible_outside=(\d+))?(?: shared_va=(\d+))?$", re.MULTILINE,
    )
    vnode_line = re.compile(rb"^OPD2404 vnodes: desired=(\d+) allocated=(\d+) free=(\d+) dead=(\d+)$",
                            re.MULTILINE)
    authd_peer_line = re.compile(
        rb"^OPD2404 authd peer: kind=(\d+) caller=(\d+) target=(-?\d+) op=(\d+) detail=(\d+) result=(-?\d+)$",
        re.MULTILINE,
    )
    session_line = re.compile(rb"^OPD2404 session: ([^\n]+)$", re.MULTILINE)
    desktop_exit = re.compile(
        rb"^OPD2404 desktop exit: (WindowServer|loginwindow|authd|SecurityAgent|UserAccountUpdat)"
        rb" pid=(\d+) status=(\w+) reason=(\d+):(\d+)$",
        re.MULTILINE,
    )
    tcr_line = re.compile(rb"^OPD2404 trace TCR_EL1=(0x[0-9a-f]+)$", re.MULTILINE)
    elapsed_line = re.compile(rb"^OPD2404 trace elapsed_ms=(\d+)(?: uptime_ms=(\d+))?$", re.MULTILINE)
    library_error = re.compile(
        rb"OPD2404 WindowServer Metal library pid=(\d+) payload_bytes=(\d+)"
        rb"(?:: ([^\n]*)| copy_error=(\d+))\n"
    )
    latest = b""
    panic_sector = size // 4096 - 1
    for sequence in range(1, panic_sector):
        start = sequence * 4096
        magic, sample_token, recorded, length, display, ufs = header.unpack_from(raw, start)
        if ((magic, sample_token, recorded) != (b"PADBTR01", token, sequence)
                or length > 4096 - header.size):
            continue
        latest = raw[start + header.size:start + header.size + length]
        records.append({"sequence": sequence, "text_bytes": length, "display_stage": display, "ufs_step": ufs})
        if elapsed := elapsed_line.search(latest):
            records[-1]["elapsed_ms"] = int(elapsed[1])
            if elapsed[2]:
                records[-1]["uptime_ms"] = int(elapsed[2])
        for name, rows in charger_samples.items():
            match = re.search(rb"^OPD2404 " + name.encode() + rb": ([^\n]+)$", latest, re.MULTILINE)
            if match:
                row = {"sample": sequence, "uptime_ms": records[-1].get("uptime_ms")}
                for field in match[1].decode("ascii").split():
                    key, value = field.split("=", 1)
                    if key == "fifo":
                        row[key] = [int(index) for index in value.split(",")]
                    else:
                        row[key] = int(value, 16 if key in ("items", "valid") else 10)
                rows.append(row)
        gop = gop_line.search(latest)
        if gop:
            fields = dict(word.split("=", 1) for word in gop[1].decode("ascii").split())
            if not gop_progress or gop_progress[-1]["fields"] != fields:
                gop_progress.append({"sample": sequence, "fields": fields})
            if timing := gop_copy_line.search(latest):
                copies = int(fields["copies"])
                if not gop_copy_timing or gop_copy_timing[-1]["copies"] != copies:
                    row = {"sample": sequence, "copies": copies, "last_us": int(timing[1])}
                    if timing[2] is not None:
                        row.update(parallel=int(timing[2]), inline_tail=int(timing[3]))
                    if timing[4] is not None:
                        row.update(bgra_parallel=int(timing[4]), bgra_inline_tail=int(timing[5]))
                    gop_copy_timing.append(row)
        for geometry in swap_geometry_line.finditer(latest):
            gates = int(geometry[3], 16)
            intent = geometry[9]
            gate_names = ("display_size", "rect0", "rect1", "request_size", "option0", "option1",
                          "intent" if intent is not None else "option2")
            row = {"sample": sequence, "which": geometry[1].decode("ascii"), "count": int(geometry[2]),
                   "gates": gates, "failed": [name for i, name in enumerate(gate_names) if gates & (1 << i)]}
            for name, value in zip(("expected", "request", "rect0", "rect1", "options"), geometry.groups()[3:8]):
                row[name] = [int(n, 16 if name == "options" else 10) for n in value.split(b",")]
            if intent is not None:
                row["intent"] = int(intent, 16)
            swap_geometry.append(row)
        if match := re.search(rb"^OPD2404 DPU retire: deferred=(\d+) recovered=(\d+) slow=(\d+)$", latest, re.M):
            dpu_retirement.append({"sample": sequence,
                                   **dict(zip(("deferred", "recovered", "slow"), map(int, match.groups())))})
        if match := re.search(rb"^OPD2404 DPU recovery: queued=(\d+) switched=(\d+) late=(\d+) pinned=(\d+)$", latest, re.M):
            dpu_recovery.append({"sample": sequence,
                                 **dict(zip(("queued", "switched", "late", "pinned"), map(int, match.groups())))})
        for panel in panel_line.finditer(latest):
            fields = dict(word.split("=", 1) for word in panel[2].decode("ascii").split())
            index = int(panel[1])
            if index not in panel_registers or panel_registers[index]["fields"] != fields:
                panel_registers[index] = {"panel_sample": index, "sample": sequence, "fields": fields}
                if "elapsed_ms" in records[-1]:
                    panel_registers[index]["recorded_at_ms"] = records[-1]["elapsed_ms"]
        if match := timing_line.search(latest):
            seen = dict(word.split("=", 1) for word in match[1].decode().split())
            panel_timings[seen["link"]] = seen
        if panel_vfp is None and (match := panel_vfp_line.search(latest)):
            fields = {name: int(value) for name, value in match.groupdict().items()}
            panel_vfp = {"sample": sequence, "recorded_at_ms": records[-1].get("elapsed_ms"), "fields": fields}
        if match := panel_ahb_line.search(latest):
            panel_ahb_cbcr = {
                "sample": sequence,
                "before": f"0x{match[2].decode('ascii')}",
                "after": f"0x{match[3].decode('ascii')}" if match[1] == b"2" else None,
            }
        if match := panel_mode_line.search(latest):
            stage, hz, left, right = map(int, match.groups())
            panel_mode = {"sample": sequence, "stage": stage, "mode_hz": hz, "measured_hz": [left, right]}
        if match := wifi_power_line.search(latest):
            wifi_power = {"sample": sequence, "fields": dict(word.split("=", 1) for word in match[1].decode().split())}
        for name, observations in system_rows.items():
            match = re.search(rb"^OPD2404 " + name.encode() + rb": ([-=a-z0-9_ ]+)$", latest, re.MULTILINE)
            if match:
                hex_fields = system_hex_fields.get(name, ())
                row = {"sample": sequence, "uptime_ms": records[-1].get("uptime_ms")}
                for word in match[1].decode().split():
                    key, value = word.split("=", 1)
                    row[key] = int(value, 16 if key in hex_fields else 10)
                observations.append(row)
        if match := clock_line.search(latest):
            current, vote = ([int(n) for n in group.split(b",")] for group in match.groups())
            cpu_clocks.append({"sample": sequence, "running_khz": current, "vote_khz": vote})
        if match := cpu_load_line.search(latest):
            cpu_load.append({"sample": sequence, "uptime_ms": records[-1].get("uptime_ms"),
                             "window_ms": int(match[1]), "busy_permille": [int(n) for n in match[2].split(b",")]})
        if match := cpu_frame_policy_line.search(latest):
            fields = dict(field.split("=", 1) for field in match[1].decode("ascii").split())
            cpu_frame_policy.append({"sample": sequence, "uptime_ms": records[-1].get("uptime_ms"),
                                     **{key: int(value) for key, value in fields.items()}})
        if b"OPD2404 thermal:" in latest:
            if observation := read_thermal_observation(latest):
                thermal.append({"sample": sequence, "uptime_ms": records[-1].get("uptime_ms"), **observation})
        if match := efi_memory_line.search(latest):
            offset = int(match[1])
            if (offset == (sequence - 1) * 128 and offset < PROPERTY_BYTES and
                    len(match[2]) == 2 * min(128, PROPERTY_BYTES - offset)):
                efi_memory_chunks[offset] = bytes.fromhex(match[2].decode("ascii"))
        if b"OPD2404 EFI memory audit: unavailable\n" in latest:
            efi_memory_unavailable = True
        for match in radio_message.finditer(latest):
            radio_messages[int(match[1])] = match[2].decode(errors="replace")
        if match := cadence_line.search(latest):
            fields = ("consecutive", "longest", "adjacent", "before", "after", "both",
                      "before_fence_query", "until_fence_ready", "surface_setup", "clean_to_program", "unobserved")
            cadence.append({"sample": sequence, **{key: int(value) for key, value in zip(fields, match.groups())
                                                   if value is not None}})
        if match := re.search(rb"^OPD2404 display IRQ: enable=([0-9a-f]+) status=([0-9a-f]+) enable2=([0-9a-f]+) underrun_pixels=(\d+),(\d+)$", latest, re.M):
            pixels = [int(match[4]), int(match[5])]
            display_interrupts.append({"sample": sequence, "enable": int(match[1], 16),
                                       "status": int(match[2], 16), "enable2": int(match[3], 16),
                                       "max_underrun_pixels": [value if value != 0xffffffff else None for value in pixels]})
        if match := re.search(rb"^OPD2404 vblank: stage=(\d+) irqs=(\d+) callbacks=(\d+) notifications=(\d+) stray=(\d+) timer=(\d+)$", latest, re.M):
            names = ("stage", "irqs", "callbacks", "notifications", "stray", "timer")
            vblank.append({"sample": sequence, **dict(zip(names, map(int, match.groups())))})
        if match := re.search(rb"^OPD2404 fence queries: unavailable=(\d+) busy_lock=(\d+) sampled=(\d+) unknown=(\d+)$", latest, re.M):
            names = ("unavailable", "busy_lock", "sampled", "unknown")
            fence_queries.append({"sample": sequence, **dict(zip(names, map(int, match.groups())))})
        if match := re.search(rb"^OPD2404 presentation time: flush_us=(\d+) latch_us=(\d+) fence_us=(\d+) waits=(\d+) over_8ms=(\d+)(?: scanout_clean_bytes=(\d+))?$", latest, re.M):
            names = ("flush_us", "latch_us", "fence_us", "waits", "over_8ms", "scanout_clean_bytes")
            values = {name: int(value) for name, value in zip(names, match.groups()) if value is not None}
            presentation_time.append({"sample": sequence, **values})
        if match := refresh_line.search(latest):
            hz, calls, published = map(int, match.groups())
            refresh = {"sample": sequence, "hz": hz, "attribute_queries": calls, "published": bool(published)}
        if match := ath12k_line.search(latest):
            fields = dict(word.split("=", 1) for word in match[1].decode().split())
            message = match[2].decode(errors="replace")
            if not ath12k or (fields, message) != (ath12k[-1]["fields"], ath12k[-1]["startup"]):
                ath12k.append({"sample": sequence, "fields": fields, "startup": message})
        if wifi_pcie is None and (match := wifi_line.search(latest)):
            wifi_pcie = {"sample": sequence, "fields": dict(word.split("=", 1) for word in match[1].decode().split())}
        if dpu_domain is None and (match := dpu_domain_line.search(latest)):
            dpu_domain = {"sample": sequence, "fields": dict(word.split("=", 1)
                          for word in match[1].decode("ascii").split())}
        for host in dsi_host_line.finditer(latest):
            index, link = int(host[1]), int(host[2])
            fields = dict(word.split("=", 1) for word in host[3].decode("ascii").split())
            dsi_hosts.setdefault((index, link), {"panel_sample": index, "link": link, "sample": sequence,
                                                  "recorded_at_ms": records[-1].get("elapsed_ms"), "fields": fields})
        if host := dsi_lp_line.search(latest):
            link = int(host[1])
            fields = dict(word.split("=", 1) for word in host[2].decode("ascii").split())
            dsi_lp_hosts.setdefault(link, {"link": link, "sample": sequence,
                                           "recorded_at_ms": records[-1].get("elapsed_ms"), "fields": fields})
        if flip := flip_line.search(latest):
            keys = ("stage", "submitted", "latched", "slow", "latch_us", "view_hits", "view_misses", "map_us", "flush_us",
                    "direct", "polls", "scanline_waits")
            values = {key: int(value) for key, value in zip(keys, flip.groups()) if value is not None}
            if not flips or any(flips[-1].get(key) != value for key, value in values.items()):
                flips.append({"sample": sequence, "elapsed_ms": records[-1].get("elapsed_ms"), **values})
        if match := re.search(rb"^OPD2404 GOP source cache: bulk=(\d+) legacy=(\d+) declined=(\d+) bytes=(\d+) total_us=(\d+)$", latest, re.M):
            names = ("bulk", "legacy", "declined", "requested_bytes", "total_us")
            gop_source_cache.append({"sample": sequence, **dict(zip(names, map(int, match.groups())))})
        if irq := irq_line.search(latest):
            fields = dict(word.split("=", 1) for word in irq[1].decode("ascii").split())
            latest_irq = {"sample": sequence, "signals_sent": int(fields["sent"]),
                          "timer": [int(value) for value in fields["timer"].split(",")],
                          "ipi": [int(value) for value in fields["ipi"].split(",")]}
            if "typer" in fields:
                latest_irq.update(gicd_typer=hex(int(fields["typer"], 16)),
                                  secondary_requested=int(fields["secondary_requested"]),
                                  secondary_running=int(fields["secondary_running"]))
            if "spi_config" in fields:
                latest_irq["ipi_spi_config"] = hex(int(fields["spi_config"], 16))
        if cpu := cpu_line.search(latest):
            fields = dict(word.split("=", 1) for word in cpu[1].decode("ascii").split())
            latest_cpu = {"sample": sequence, "online": int(fields["count"]),
                          "registered": int(fields["registered"]),
                          "stages": [int(value) for value in fields["stage"].split(",")],
                          "failures": [int(value) for value in fields["fail"].split(",")],
                          "psci_results": [int(value) for value in fields["psci"].split(",")]}
            if "user" in fields:
                latest_cpu["user_online"] = int(fields["user"])
            if "driver_done" in fields:
                latest_cpu["driver_startup_complete"] = bool(int(fields["driver_done"]))
                latest_cpu["scheduler_startup_complete"] = bool(int(fields["sched_done"]))
        if ram := ram_line.search(latest):
            actual, maximum, outside, refused, page_bytes = map(int, ram.groups()[:5])
            latest_ram = {"sample": sequence, "actual_bytes": actual, "max_bytes": maximum,
                          "outside_adopted_pages": outside, "outside_refused_pages": refused,
                          "page_bytes": page_bytes}
            if ram[6] is not None:
                latest_ram["outside_eligible_bytes"] = int(ram[6])
            if ram[7] is not None:
                latest_ram["shared_kernel_va_bytes"] = int(ram[7])
        if vnodes := vnode_line.search(latest):
            desired, allocated, free, dead = map(int, vnodes.groups())
            latest_vnodes = {"sample": sequence, "desired": desired, "allocated": allocated,
                             "free": free, "dead": dead}
            peak_vnodes = max(peak_vnodes, allocated)
        for peer in authd_peer_line.finditer(latest):
            kind, caller, target, operation, detail, error = map(int, peer.groups())
            authd_peer_lookups.setdefault(peer[0], {"sample": sequence, "kind": kind, "caller": caller,
                                                   "target": target, "operation": operation,
                                                   "detail": detail, "error": error})
        if session := session_line.search(latest):
            fields = (word.split("=", 1) for word in session[1].decode("ascii").split())
            pids = {name: int(pid) for name, pid in fields}
            if not desktop_sessions or desktop_sessions[-1]["pids"] != pids:
                desktop_sessions.append({"sample": sequence, "pids": pids})
        if tcr := tcr_line.search(latest):
            live_tcr.add(int(tcr[1], 16))
        for exit_line in desktop_exit.finditer(latest):
            desktop_exits.setdefault(exit_line[0], {
                "sample": sequence, "process": exit_line[1].decode("ascii"), "pid": int(exit_line[2]),
                "status": int(exit_line[3], 0), "namespace": int(exit_line[4]), "reason": int(exit_line[5]),
            })
        for error in library_error.finditer(latest):
            pid, payload_bytes = int(error[1]), int(error[2])
            fields = {"sample": sequence, "pid": pid, "payload_bytes": payload_bytes}
            if error[4]:
                fields["copy_error"] = int(error[4])
            else:
                fields["description"] = error[3].decode("ascii")
            library_errors.setdefault(error.group(0), fields)
        power = re.search(rb"^OPD2404 power-key: stage=(\d+) samples=(\d+) errors=(\d+) presses=(\d+) wakes=(\d+)"
                          rb"(?: hid_down=(\d+) hid_up=(\d+))?$",
                          latest, re.MULTILINE)
        if power:
            keys = ("stage", "samples", "errors", "presses", "wake_requests", "hid_down", "hid_up")
            row = {key: int(value) for key, value in zip(keys, power.groups()) if value is not None}
            power_button.append({"sample": sequence, **row})
        elif buttons := re.search(rb"^OPD2404 buttons: stage=(\d+) pon_apid=0x[0-9a-f]+ vd_apid=0x[0-9a-f]+ "
                                  rb"mask=0x[0-9a-f]+ samples=(\d+) errors=(\d+) pwr=(\d+) wakes=(\d+) "
                                  rb"hid=(\d+)/(\d+) vol_up=(\d+) vol_down=(\d+) vol_hid=(\d+) vol_err=(\d+)$",
                                  latest, re.MULTILINE):
            keys = ("stage", "samples", "errors", "presses", "wake_requests", "hid_down", "hid_up",
                    "volume_up", "volume_down", "volume_hid", "volume_errors")
            power_button.append({"sample": sequence, **dict(zip(keys, map(int, buttons.groups())))})
        for video in re.finditer(rb"^OPD2404 iris33(-boot|-video|-vtpv)?: ([^\n\x00]+)$", latest, re.MULTILINE):
            report = video[2].partition(b" log=")[0]
            fields = {key.decode("ascii"): int(value, 16 if value.startswith(b"0x") else 10)
                      for key, value in re.findall(rb"(\w+)=(0x[0-9a-f]+|-?\d+)(?=[\s)]|$)", report)}
            samples = iris_samples[video[1]]
            if fields and (not samples or samples[-1]["fields"] != fields):
                samples.append({"sample": sequence, "fields": fields})
        for failure in re.finditer(rb"^OPD2404 iris33-first-failure: path=(firmware|cleanup|remote) step=([a-z0-9-]+) "
                                   rb"rc=(-?\d+) svc=(0x[0-9a-f]+|0) cmd=(0x[0-9a-f]+|0) "
                                   rb"transport=(-?\d+) result=(0x[0-9a-f]+|0)$", latest, re.MULTILINE):
            path, step = (part.decode("ascii") for part in failure.groups()[:2])
            fields = {key: int(value, 0) for key, value in
                      zip(("rc", "service", "command", "transport", "result"), failure.groups()[2:])}
            iris33_first_failures.setdefault(path, {"sample": sequence, "step": step, **fields})
        if pogo := re.search(rb"^OPD2404 pogo: (stage=[^\n]+)$", latest, re.MULTILINE):
            fields = {}
            for word in pogo[1].decode("ascii").split():
                key, value = word.split("=", 1)
                if key == "batt":
                    valid, level = value.removesuffix("%").split(":")
                    fields["batt_valid"], fields["batt_level"] = int(valid), int(level)
                else:
                    fields[key] = int(value, 16 if key in ("fw", "if", "status", "raw", "batt_sub") else 10)
            if not pogo_keyboard or pogo_keyboard[-1]["fields"] != fields:
                pogo_keyboard.append({"sample": sequence, "fields": fields})
        backlights = {}
        for engine in re.finditer(rb"^OPD2404 backlight: (se=[^\n]+)$", latest, re.MULTILINE):
            fields = dict(word.split("=", 1) for word in engine[1].decode("ascii").split())
            if "on" in fields and backlight_handoff.get(fields["se"]) != fields:
                backlight_transitions.append({"sample": sequence, **fields})
            backlight_handoff[fields["se"]] = fields
            backlights[fields["se"]] = fields
        if set(backlights) == {"2", "6"} and "uptime_ms" in records[-1]:
            pair = [backlights[n] for n in ("6", "2")]
            state = [(r.get("on"), r.get("sleeps"), r.get("wakes")) for r in pair]
            if state[0] == state[1] and state[0][0] in ("0", "1"):
                on = state[0][0] == "1"
                verified = all(r["result"] == "0" and int(r["original"], 16) > 0
                               and int(r["level"], 16) == (int(r["original"], 16) if on else 0)
                               and r["pending"] == ("0" if on else "1") for r in pair)
                key = (state[0], verified)
                uptime = records[-1]["uptime_ms"]
                if not backlight_windows or backlight_windows[-1][0] != key:
                    backlight_windows.append([key, uptime, uptime])
                else:
                    backlight_windows[-1][2] = uptime
        if power_state := re.search(rb"^OPD2404 display-power: (off=[^\n]+)$", latest, re.MULTILINE):
            fields = dict(word.split("=", 1) for word in power_state[1].decode("ascii").split())
            if not display_power or display_power[-1]["fields"] != fields:
                display_power.append({"sample": sequence, "fields": fields})
        match = touch_wire_line.search(latest)
        if match:
            fields = dict(word.split("=", 1) for word in match[1].decode("ascii").split() if "=" in word)
            if not touch_wire or touch_wire[-1]["fields"] != fields:
                touch_wire.append({"sample": sequence, "fields": fields})
        match = touch_line.search(latest)
        if match:
            fields = dict(word.split("=", 1) for word in match[1].decode("ascii").split())
            if not touch_transport or fields != touch_transport[-1]["fields"]:
                row = {"sample": sequence, "fields": fields}
                if fields.get("gpi_read") == "1":
                    contexts = fields["gpi_ctx"].split(",")
                    if len(contexts) == 3:
                        row["gpi0_state_codes"] = {
                            name: (int(value, 16) >> 20) & 15
                            for name, value in zip(("tx", "rx", "event"), contexts)
                        }
                if fields.get("stream_scanned") == "1":
                    matches = int(fields["sid_b6_matches"])
                    if matches == 0:
                        row["gpi_stream_match"] = "absent"
                    elif matches > 1:
                        row["gpi_stream_match"] = "multiple"
                    else:
                        row["gpi_stream_match"] = (
                            "exact" if int(fields["smr"], 16) == 0x800000B6 else "masked"
                        )
                touch_transport.append(row)
        for match in a750_line.finditer(latest):
            kind = match[1].decode("ascii")
            if b"=" not in match[2] or (kind in a750 and kind not in changing):
                continue
            fields = dict(word.split("=", 1) for word in match[2].decode("ascii").split() if "=" in word)
            a750.setdefault(kind, {"first_sample": sequence, "fields": fields})
            if kind in changing:
                history = a750_phases.setdefault(kind, [])
                if not history or history[-1]["fields"] != fields:
                    history.append({"sample": sequence, "fields": fields})

    if records:
        (args.output / "xnu-boot.log").write_bytes(latest)
    start = panic_sector * 4096
    magic, sample_token, recorded, length, display, ufs = header.unpack_from(raw, start)
    panic = None
    if ((magic, sample_token, recorded) == (b"PADBTPAN", token, panic_sector)
            and 0 < length < 4096 - header.size):
        (args.output / "xnu-panic.log").write_bytes(raw[start + header.size:start + header.size + length])
        panic = {"text_bytes": length, "display_stage": display, "ufs_step": ufs}
    result = {"utc": datetime.now(timezone.utc).isoformat(), "serial": hardware_serial,
              "kernel_sha256": manifest["base_kernel_sha256"], "token": trace["token"],
              "samples": records, "panic": panic}
    if a750:
        result["a750"] = a750
    if a750_phases:
        result["a750_phases"] = a750_phases
    if gop_progress:
        result["gop_progress"] = gop_progress
    if gop_copy_timing:
        result["gop_copy_timing"] = gop_copy_timing
    if swap_geometry:
        result["display_swap_geometry"] = swap_geometry
    if dpu_retirement:
        result["dpu_retirement"] = dpu_retirement
    if dpu_recovery:
        result["dpu_recovery"] = dpu_recovery
    if touch_wire:
        result["touch_wire"] = touch_wire
    if touch_transport:
        result["touch_transport"] = touch_transport
    if any(charger_samples.values()):
        result["charging"] = charger_samples
        if charger_samples.get("pmic"):
            result["charging"]["desktop_intervals"] = desktop_charging_intervals(charger_samples["pmic"], desktop_sessions)
            battery_intervals = desktop_charging_intervals(charger_samples["pmic"], desktop_sessions, usb_online=False)
            if battery_intervals:
                result["charging"]["desktop_battery_intervals"] = battery_intervals
    if power_button:
        result["power_button"] = power_button
    if pogo_keyboard:
        result["pogo_keyboard"] = pogo_keyboard
    if iris33:
        result["iris33"] = iris33
    if iris33_boot:
        result["iris33_boot"] = iris33_boot
    if iris33_video:
        result["iris33_video"] = iris33_video
    if iris33_vtpv:
        result["iris33_vtpv"] = iris33_vtpv
    if iris33_first_failures:
        result["iris33_first_failures"] = iris33_first_failures
    if backlight_windows and charger_samples["pmic"]:
        windows = []
        battery_windows = []
        uptime = {r["sequence"]: r["uptime_ms"] for r in records if "uptime_ms" in r}
        for ((on, sleeps, wakes), verified), first, last in backlight_windows:
            if verified and first < last:
                windows.append(dict(on=on == "1", sleeps=int(sleeps), wakes=int(wakes),
                    first_ms=first, last_ms=last, intervals=desktop_charging_intervals(
                        charger_samples["pmic"], desktop_sessions, window_ms=(first, last))))
                if not charger_samples.get("desktop_battery_intervals"):
                    continue
                intervals = desktop_charging_intervals(charger_samples["pmic"], desktop_sessions,
                                                       window_ms=(first, last), usb_online=False)
                if not intervals:
                    continue
                levels = {}
                for engine in ("6", "2"):
                    events = [(uptime[r["sample"]], (r.get("on"), r.get("level"), r.get("sets")))
                              for r in backlight_transitions if r["se"] == engine and r["sample"] in uptime]
                    prior = [state for at, state in events if at <= first]
                    if not prior or prior[-1][0] != on or None in prior[-1]:
                        break
                    level = prior[-1]
                    if any(state != level for at, state in events if first < at <= last):
                        break
                    levels[engine] = int(level[1], 16)
                if len(levels) == 2:
                    battery_windows.append(dict(on=on == "1", raw_levels=levels,
                                                first_ms=first, last_ms=last, intervals=intervals))
        result["charging"]["verified_backlight_windows"] = windows
        if battery_windows:
            result["charging"]["verified_battery_backlight_windows"] = battery_windows
    if backlight_transitions:
        result["backlight_transitions"] = backlight_transitions
    if backlight_handoff:
        result["backlight_handoff"] = backlight_handoff
    if display_power:
        result["display_power"] = display_power
    if panel_registers:
        result["panel_registers"] = [panel_registers[index] for index in sorted(panel_registers)]
    if dsi_hosts:
        result["dsi_hosts"] = list(dsi_hosts.values())
    if dsi_lp_hosts:
        result["dsi_lp_hosts"] = [dsi_lp_hosts[link] for link in sorted(dsi_lp_hosts)]
    if flips:
        result["page_flips"] = flips
    if gop_source_cache:
        result["gop_source_cache"] = gop_source_cache
    if latest_irq:
        result["irq_latest"] = latest_irq
    if latest_cpu:
        result["cpu_latest"] = latest_cpu
    result.update({name: rows for name, rows in system_rows.items() if rows})
    if cpu_clocks:
        result["epss"] = cpu_clocks
    if cpu_load:
        result["cpu_load"] = cpu_load
    if cpu_frame_policy:
        result["cpu_frame_policy"] = cpu_frame_policy
    if thermal:
        result["thermal"] = thermal
    if efi_memory_chunks:
        if all(offset in efi_memory_chunks for offset in range(0, PROPERTY_BYTES, 128)):
            raw_audit = b"".join(efi_memory_chunks[offset] for offset in range(0, PROPERTY_BYTES, 128))
            (args.output / "efi-memory-audit.bin").write_bytes(raw_audit)
            try:
                result["efi_memory_audit"] = {"status": "decoded", **decode_efi_memory_audit(raw_audit)}
            except ValueError as error:
                result["efi_memory_audit"] = {"status": "invalid", "error": str(error)}
        else:
            result["efi_memory_audit"] = {"status": "incomplete_trace", "chunks": len(efi_memory_chunks)}
    elif efi_memory_unavailable:
        result["efi_memory_audit"] = {"status": "loader_data_unavailable"}
    if cadence:
        result["direct_cadence"] = cadence
    if presentation_time:
        result["presentation_time"] = presentation_time
    if display_interrupts:
        result["display_interrupts"] = display_interrupts
    if vblank:
        result["vblank"] = vblank
    if fence_queries:
        result["fence_queries"] = fence_queries
    if radio_messages:
        result["radio_startup"] = [radio_messages[k] for k in sorted(radio_messages)]
    if refresh:
        result["compositor_refresh"] = refresh
    if latest_ram:
        result["ram_latest"] = latest_ram
    if latest_vnodes:
        result["vnodes"] = {**latest_vnodes, "peak_allocated": peak_vnodes}
    if authd_peer_lookups:
        result["authd_peer_lookups"] = list(authd_peer_lookups.values())
    if panel_timings:
        result["panel_timings"] = panel_timings
    if panel_vfp is not None:
        result["panel_vfp"] = panel_vfp
    if panel_ahb_cbcr is not None:
        result["panel_ahb_cbcr"] = panel_ahb_cbcr
    if panel_mode is not None:
        result["panel_mode"] = panel_mode
    if wifi_power is not None:
        result["wifi_power"] = wifi_power
    if ath12k:
        result["ath12k"] = ath12k
    if wifi_pcie is not None:
        result["wifi_pcie"] = wifi_pcie
    if dpu_domain is not None:
        result["display_smmu_domain"] = dpu_domain
    if desktop_sessions:
        result["desktop_sessions"] = desktop_sessions
    if desktop_exits:
        result["desktop_exits"] = list(desktop_exits.values())
    if live_tcr:
        result["translation_granules"] = [
            {"tcr_el1": hex(value), "tg0": (value >> 14) & 3, "tg1": (value >> 30) & 3}
            for value in sorted(live_tcr)
        ]
    if library_errors:
        result["windowserver_library_errors"] = list(library_errors.values())
    for key, sector in (("scanout", 231), ("desktop_scanout", 207)):
        if scanout := read_scanout(raw, token, args.output, sector, f"{key}.ppm"):
            sample = next((sample for sample in records if sample["sequence"] == scanout["sample"]), None)
            if "elapsed_ms" not in scanout and sample and "elapsed_ms" in sample:
                reused_status_sector = scanout["sample"] == 206 and b"desktop_keepalive=1\n" in latest
                scanout["elapsed_ms_upper_bound" if reused_status_sector else "elapsed_ms"] = sample["elapsed_ms"]
            result[key] = scanout
    (args.output / "boot-trace.json").write_text(json.dumps(result, indent=2) + "\n")
    print(f"Read {len(records)} OPD2404 kernel trace samples and {int(panic is not None)} panic records")


if __name__ == "__main__":
    main()
