#!/usr/bin/env python3
"""Compare three physical OPD2404 runs per arm from archived host captures.

Campaign JSON fields: mode (battery, ac, or performance), reference_fat_sha256,
candidate_fat_sha256, and pairs (three objects with reference and candidate).
Each run has manifest, trace, runtime (paths relative to the campaign), window_ms
([start, end] in tablet uptime), and conditions. Conditions must match every run:
workload, fixture_sha256, network, accessories, power_source (battery, wall, or
computer-usb), width, height, refresh_hz, panel_on, and backlight_registers
(the hexadecimal SE2 and SE6 `level` values under keys "2" and "6").

Trace files come from read_pad_boot_trace.py. Runtime receipts are the bound
device's runtime-live.json files with boot_session and observed display mode.
Performance runs also need conditions.frame_path (Direct or Copied) and a frames
object with boot_session, boot_trace_token, kernel_sha256, start, end. The latter
two paths are actual `ioreg -a -r -c NativeLegacyDisplay -d 1` captures. Capture
the registry endpoints within the declared window on the same tablet uptime.
Keep both endpoints for every run. Use separate campaigns for AC, battery, and
frame performance, and for each fixed workload. For power, pass pmic_capture
as a path to the JSON emitted by the transient collector. Prepare the script
with --emit-pmic-collector, then pipe it to `/usr/bin/osascript -l JavaScript`
over the same approved SSH connection used for runtime receipts. Keep the
collector interval and workload identical on both arms. Without pmic_capture,
the boot trace must contain every PMIC cycle in the power observation window.
Positive battery energy and charge denote discharge. Frame timings measure
software observations of fence and latch state. The report preserves histogram
resolution as percentile bounds.
"""

import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import statistics
import sys
import uuid


SERIAL = "!!!!!!!!"
PIDS = ("WindowServer", "loginwindow", "Finder", "Dock")
MAX_POLL_GAP_MS = 35_000
POLL_FIELDS = ("up", "published", "valid", "online", "status", "soc", "batt_uv", "batt_ua", "uah", "temp")
AC_FIELDS = ("usb_uv", "usb_ua", "icl_ua", "max_ua", "adapter")
FRAME_BINS = (250, 500, 1000, 2000, 4000, 6000, 8334, 10000, 12500, 16667, 25000, 33334, 50000, 100000, 250000)
FRAME_HISTOGRAMS = (
    "AcceptToFirstFenceUS", "FirstFenceToReadyObservedUS", "ReadyObservedToProgramUS", "SubmitToProgramUS",
    "ProgramToLatchObservedUS", "AcceptToLatchObservedUS", "LatchObservedGapUS",
)
OPTIONAL_FRAME_HISTOGRAMS = ("FirstFenceAttemptToKnownUS", "FenceSnapshotToGateUS")

PMIC_COLLECTOR = r"""ObjC.import('Foundation');
ObjC.bindFunction('clock_gettime_nsec_np', ['unsigned long', ['int']]);

function uptimeMS() {
    const CLOCK_UPTIME_RAW = 8;
    const uptime = Number($.clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    if (!Number.isSafeInteger(uptime) || uptime <= 0) throw Error('No valid tablet uptime');
    return Math.floor(uptime / 1000000);
}

function sysctl(name) {
    const task = $.NSTask.alloc.init;
    const pipe = $.NSPipe.pipe;
    task.executableURL = $.NSURL.fileURLWithPath('/usr/sbin/sysctl');
    task.arguments = ['-n', name];
    task.standardOutput = pipe;
    if (!task.launchAndReturnError(null)) throw Error('Cannot launch sysctl');
    const data = pipe.fileHandleForReading.readDataToEndOfFile;
    task.waitUntilExit;
    if (task.terminationStatus !== 0) throw Error('Cannot read ' + name);
    return ObjC.unwrap($.NSString.alloc.initWithDataEncoding(data, $.NSUTF8StringEncoding)).trim();
}

function run() {
    const session = sysctl('kern.bootsessionuuid').toLowerCase();
    const stop = uptimeMS() + COLLECT_SECONDS * 1000;
    const samples = [];
    for (;;) {
        const before = uptimeMS();
        const pmic = sysctl('hw.opd2404_charger_status');
        const after = uptimeMS();
        if (!pmic.startsWith('OPD2404 pmic: ') || after - before > 500)
            throw Error('PMIC snapshot missing or too slow');
        samples.push({uptime_ms: Math.floor((before + after) / 2), pmic: pmic});
        if (samples[samples.length - 1].uptime_ms >= stop) break;
        delay(2);
    }
    if (sysctl('kern.bootsessionuuid').toLowerCase() !== session) throw Error('Boot changed during sampling');
    return JSON.stringify({schema: 1, clock: 'CLOCK_UPTIME_RAW', boot_session: session, samples: samples});
}
"""


def require(condition, message):
    if not condition:
        raise ValueError(message)


def integer(value, name):
    require(type(value) is int, f"Missing or invalid {name}")
    return value


def hex_digest(value, size, name):
    require(isinstance(value, str) and re.fullmatch(rf"[0-9a-f]{{{size}}}", value), f"Invalid {name}")
    return value


def read_capture(folder, name):
    raw = (folder / name).read_bytes()
    return json.loads(raw), hashlib.sha256(raw).hexdigest()


def validate_conditions(conditions, mode):
    for key in ("workload", "network", "accessories"):
        require(isinstance(conditions[key], str) and conditions[key].strip(), f"Missing fixed {key}")
    hex_digest(conditions["fixture_sha256"], 64, "workload fixture SHA256")
    for key in ("width", "height", "refresh_hz"):
        require(integer(conditions[key], key) > 0, f"Invalid {key}")
    require(type(conditions["panel_on"]) is bool, "Missing panel power state")
    registers = conditions["backlight_registers"]
    require(set(registers) == {"2", "6"}, "Require both KTZ8866 register values")
    for value in registers.values():
        require(isinstance(value, str) and re.fullmatch(r"[0-9a-f]{1,6}", value), "Invalid KTZ8866 level registers")
    expected_power = {"battery"} if mode == "battery" else {"wall", "computer-usb"}
    if mode == "performance":
        expected_power.add("battery")
        require(conditions["panel_on"] and conditions["frame_path"] in ("Direct", "Copied"),
                "Performance requires one lit Direct or Copied frame workload")
    require(conditions["power_source"] in expected_power, f"Unexpected power source for {mode}")


def sample_times(trace):
    sequence, uptime = 0, -1
    result = {}
    for row in trace["samples"]:
        current = integer(row["sequence"], "trace sequence")
        require(current > sequence, "Trace sequence is not strictly increasing")
        sequence = current
        if "uptime_ms" in row:
            stamp = integer(row["uptime_ms"], "trace uptime_ms")
            require(stamp > uptime, "Trace sample uptime is not strictly increasing")
            result[sequence] = uptime = stamp
    require(len(result) >= 2, "No usable tablet monotonic trace")
    return result


def stable_desktop_and_backlight(trace, timestamps, start, end, conditions):
    sessions = [(timestamps[row["sample"]], row["pids"]) for row in trace["desktop_sessions"]]
    require(all(later[0] > earlier[0] for earlier, later in zip(sessions, sessions[1:])),
            "Desktop markers are not monotonic")
    earlier = [pids for stamp, pids in sessions if stamp <= start]
    require(earlier and all(integer(earlier[-1][pid], pid) > 0 for pid in PIDS)
            and not any(earlier[-1].get(pid) for pid in ("SetupAssistant", "UserAccountUpdater")),
            "No complete desktop session at window start")
    require(all(pids == earlier[-1] for stamp, pids in sessions if start < stamp <= end)
            and not any(start < timestamps[row["sample"]] <= end for row in trace.get("desktop_exits", [])),
            "Desktop session changed or exited during measurement")

    for engine, expected in conditions["backlight_registers"].items():
        entries = [(timestamps[row["sample"]], row) for row in trace["backlight_transitions"] if row["se"] == engine]
        earlier = [row for stamp, row in entries if stamp <= start]
        require(earlier, f"No KTZ8866 SE{engine} reading before the window")
        seen = [earlier[-1], *(row for stamp, row in entries if start < stamp <= end)]
        fields = ("on", "level", "sleeps", "wakes", "sets")
        state = tuple(seen[0][key] for key in fields)
        require(state[0] == str(int(conditions["panel_on"])) and int(state[1], 16) == int(expected, 16)
                and all(tuple(row[key] for key in fields) == state and row["result"] == "0"
                        and row["pending"] == "0" and int(row["failure"], 16) == 0 for row in seen),
                f"KTZ8866 SE{engine} brightness, power, or validity changed")
    display_states = [(timestamps[row["sample"]], row["fields"]) for row in trace["display_power"]]
    earlier = [state for stamp, state in display_states if stamp <= start]
    require(earlier, "No display power observation before the workload")
    state = earlier[-1]
    fields = ("off", "on", "other", "stage", "controller", "panel", "active_seat", "login_done", "screen_locked", "io_locked")
    require(state["panel"] == str(int(conditions["panel_on"])) and state["active_seat"] == state["login_done"] == "1"
            and state["screen_locked"] == state["io_locked"] == "0"
            and all(all(later[key] == state[key] for key in fields) for stamp, later in display_states if start < stamp <= end),
            "Display power, seat, or lock state changed during the workload")
    if conditions["panel_on"]:
        panel = trace["panel_mode"]
        hz = conditions["refresh_hz"]
        require(panel["mode_hz"] == hz and len(panel["measured_hz"]) == 2
                and all(abs(integer(value, "measured panel rate") - hz) <= 2 for value in panel["measured_hz"]),
                "The trace does not qualify both panel links at the requested refresh rate")


def trace_pmic_rows(trace, timestamps):
    rows = trace["charging"]["pmic"]
    require(all(row["uptime_ms"] == timestamps[row["sample"]] for row in rows), "PMIC timestamp differs from trace")
    return rows


def parse_pmic_snapshot(text):
    prefix = "OPD2404 pmic: "
    require(text.startswith(prefix), "Missing raw PMIC sysctl reading")
    pairs = [field.split("=", 1) for field in text.removeprefix(prefix).split()]
    fields = dict(pairs)
    require(len(fields) == len(pairs) and "uptime_ms" not in fields, "Repeated or reserved PMIC field")
    return {key: int(value, 16 if key == "valid" else 10) for key, value in fields.items()}


def observed_pmic(folder, run, session, rows, start, end):
    capture, digest = read_capture(folder, run["pmic_capture"])
    require(capture["schema"] == 1 and capture["clock"] == "CLOCK_UPTIME_RAW"
            and str(uuid.UUID(capture["boot_session"])) == session, "PMIC sampler is from a different session or clock")
    raw = [{**parse_pmic_snapshot(row["pmic"]), "uptime_ms": integer(row["uptime_ms"], "PMIC capture uptime")}
           for row in capture["samples"]]
    require(raw and raw[0]["uptime_ms"] <= start + 5000 and raw[-1]["uptime_ms"] >= end - 5000
            and all(0 < b["uptime_ms"] - a["uptime_ms"] <= 5000 for a, b in zip(raw, raw[1:])),
            "Live PMIC capture has a sampling gap or missing boundary coverage")
    by_cycle = {row["cycles"]: row for row in raw if start <= row["uptime_ms"] <= end}
    coincident = [row for row in rows if row["cycles"] in by_cycle and start <= row["uptime_ms"] <= end]
    fields = (*POLL_FIELDS, *AC_FIELDS)
    require(coincident and all(all(by_cycle[row["cycles"]][key] == row[key] for key in fields) for row in coincident),
            "Live PMIC data lacks matching boot trace poll evidence")
    return raw, digest


def power_samples(source_rows, start, end, online, require_complete=True):
    rows, previous, previous_time = [], None, -1
    fields = (*POLL_FIELDS, *AC_FIELDS) if online else POLL_FIELDS
    required = (0x3FF | (1 << 10) | (1 << 12) | (1 << 16)) if online else 0xFF
    for row in source_rows:
        stamp = integer(row["uptime_ms"], "PMIC uptime_ms")
        require(stamp > previous_time, "PMIC timestamps are not monotonic")
        previous_time = stamp
        cycle = integer(row["cycles"], "PMIC poll cycle")
        if stamp > end:
            break
        if start <= stamp:
            for name in fields:
                integer(row[name], f"PMIC {name}")
            require(cycle > 0 and row["up"] == row["published"] == 1 and row["valid"] & required == required
                    and row["online"] == int(online) and row["batt_uv"] > 0 and row["uah"] >= 0
                    and 0 <= row["soc"] <= 10_000, "Incomplete or mixed-power PMIC window")
            if previous and cycle == previous["cycles"]:
                require(all(row[name] == previous[name] for name in fields), "PMIC reading changed within a single cycle")
        if start <= stamp and (previous is None or cycle != previous["cycles"]):
            rows.append(row)
        previous = row
    require(len(rows) >= 3 and rows[0]["uptime_ms"] - start <= MAX_POLL_GAP_MS
            and end - rows[-1]["uptime_ms"] <= MAX_POLL_GAP_MS,
            "Too few completed PMIC polls or missing boundary coverage")
    max_cycle_gap_ms = 20_000 if require_complete else MAX_POLL_GAP_MS
    for a, b in zip(rows, rows[1:]):
        step = b["cycles"] - a["cycles"]
        require(step > 0 and (step == 1 or not require_complete) and b["uptime_ms"] - a["uptime_ms"] <= max_cycle_gap_ms,
                "Missing or reset PMIC cycles inside the window")
    if online:
        require(all(row["adapter"] == rows[0]["adapter"] and row["usb_uv"] > 0 and row["usb_ua"] >= 0 for row in rows),
                "Missing USB input measurement or changed adapter contract")
    return rows


def integrate(rows, value):
    return sum((value(a) + value(b)) * (b["uptime_ms"] - a["uptime_ms"]) / 2
               for a, b in zip(rows, rows[1:])) / 3_600_000


def summarize_power(rows, minimum_ms, online):
    first, last = rows[0], rows[-1]
    duration = last["uptime_ms"] - first["uptime_ms"]
    require(duration >= minimum_ms, "The actual PMIC integration interval is shorter than the minimum duration")
    signed_energy = integrate(rows, lambda row: row["batt_uv"] * row["batt_ua"] / 1e9)
    gauge_used = first["uah"] - last["uah"]
    result = {"start_ms": first["uptime_ms"], "end_ms": last["uptime_ms"], "duration_ms": duration, "polls": len(rows),
              "battery_discharge_mwh_signed": signed_energy, "mean_battery_discharge_mw_signed": signed_energy * 3_600_000 / duration,
              "integrated_battery_discharge_uah_signed": integrate(rows, lambda row: row["batt_ua"]),
              "gauge_discharge_uah_signed": gauge_used, "gauge_mean_battery_discharge_ua_signed": gauge_used * 3_600_000 / duration,
              "start_soc_centi_percent": first["soc"], "start_temp_centi_c": first["temp"],
              "end_soc_centi_percent": last["soc"], "end_temp_centi_c": last["temp"]}
    if online:
        input_energy = integrate(rows, lambda row: row["usb_uv"] * row["usb_ua"] / 1e9)
        result.update(adapter_id=first["adapter"], usb_input_mwh=input_energy, mean_usb_input_mw=input_energy * 3_600_000 / duration,
                      sustained_net_charge=all(row["status"] == 1 and row["batt_ua"] < 0 for row in rows) and gauge_used < 0,
                      icl_ua_range=[min(row["icl_ua"] for row in rows), max(row["icl_ua"] for row in rows)],
                      usb_max_ua_range=[min(row["max_ua"] for row in rows), max(row["max_ua"] for row in rows)])
    else:
        require(all(row["batt_ua"] > 0 for row in rows) and gauge_used > 0,
                "Battery window lacks sustained discharge confirmed by the gauge")
    return result


def frame_capture(path):
    registry = plistlib.loads(path.read_bytes())
    require(isinstance(registry, list), "Expected the IORegistry archive from ioreg -a")
    reports = [node["CaihongFrameTiming"] for node in registry if "CaihongFrameTiming" in node]
    require(len(reports) == 1, "Exactly one NativeLegacyDisplay frame timing provider is required")
    report = reports[0]
    require(report["Version"] == 1 and tuple(report["BinUpperUS"]) == FRAME_BINS, "Unsupported frame timing histogram schema")
    return report


def quantile_bound(bins, percent):
    count = sum(bins)
    if not count:
        return None
    target = (count * percent + 99) // 100
    cumulative = 0
    for index, size in enumerate(bins):
        cumulative += size
        if cumulative >= target:
            return {"lower_us": FRAME_BINS[index - 1] if index else 0, "lower_inclusive": index == 0,
                    "upper_inclusive_us": FRAME_BINS[index] if index < len(FRAME_BINS) else None}
    raise ValueError("Malformed histogram counts")


def fraction_above(bins, limit_us):
    total = sum(bins)
    require(total > 0, "No cadence observations for the threshold")
    lower_bounds = (0,) + FRAME_BINS
    upper_bounds = FRAME_BINS + (float("inf"),)
    lower = sum(count for count, bound in zip(bins, lower_bounds) if bound >= limit_us)
    upper = sum(count for count, bound in zip(bins, upper_bounds) if bound > limit_us)
    return {"lower": lower / total, "upper": upper / total}


def summarize_frames(folder, frames, runtime, conditions, start, end, minimum_ms):
    for name in ("boot_session", "boot_trace_token", "kernel_sha256"):
        require(frames[name] == runtime[name], f"Frame snapshot {name} differs from the run receipt")
    earlier, later = (frame_capture(folder / frames[name]) for name in ("start", "end"))
    first, last = (integer(row["UptimeNS"], "frame counter uptime_ns") for row in (earlier, later))
    window_start, window_end = (integer(earlier[key], key) for key in ("StartedUptimeNS", "WindowEndUptimeNS"))
    require(window_start > 0 and window_start <= first < last <= window_end
            and later["StartedUptimeNS"] == window_start and later["WindowEndUptimeNS"] == window_end,
            "Frame snapshots do not share one active instrumentation window")
    duration = (last - first) / 1e6
    require(start * 1e6 <= first < last <= end * 1e6 and duration >= minimum_ms,
            "Frame histogram endpoints are out of the declared monotonic workload window or too short")
    require(first / 1e6 - start <= 2000 and end - last / 1e6 <= 2000,
            "Frame endpoint observations do not cover the declared workload boundaries")
    path = conditions["frame_path"]
    counters = ("Programmed", "Latched", "Aborted")
    result = {"start_ns": first, "end_ns": last, "duration_ms": duration, "path": path, "mode_counters": {}}
    for mode in ("Direct", "Copied"):
        count = {key: integer(later[mode][key], key) - integer(earlier[mode][key], key) for key in counters}
        require(all(value >= 0 for value in count.values()), f"{mode} counter reset in the measurement window")
        result["mode_counters"][mode] = count
        if mode != path:
            require(not any(count.values()), f"{mode} frames contaminate the selected {path} path")
    latched = result["mode_counters"][path]["Latched"]
    require(latched > 0, "No latched frames in the selected workload")
    result["observed_latches_per_second"] = latched * 1000 / duration
    histograms = {}
    extra_histograms = tuple(key for key in OPTIONAL_FRAME_HISTOGRAMS if key in earlier[path] or key in later[path])
    for key in FRAME_HISTOGRAMS + extra_histograms:
        require(key in earlier[path] and key in later[path], f"Missing endpoint histogram for {key}")
        old, new = earlier[path][key], later[path][key]
        require(len(old) == len(new) == len(FRAME_BINS) + 1, f"Missing bins for {key}")
        delta = [integer(b, key) - integer(a, key) for a, b in zip(old, new)]
        require(all(value >= 0 for value in delta), f"Histogram reset for {key}")
        require(sum(delta) <= latched, f"Histogram contains more observations than latches for {key}")
        histograms[key] = {"count": sum(delta), "bin_deltas": delta,
                           "p50_us_bound": quantile_bound(delta, 50), "p95_us_bound": quantile_bound(delta, 95)}
    require(histograms["ProgramToLatchObservedUS"]["count"] == latched and histograms["LatchObservedGapUS"]["count"] > 0,
            "Missing program-to-latch timing or cadence intervals in the workload")
    result["histograms"] = histograms
    ready_fields = ("ReadyFrameObservations", "FirstRefreshAfterReadyObserved")
    if any(key in row[path] for key in ready_fields for row in (earlier, later)):
        ready, first_eligible = (integer(later[path][key], key) - integer(earlier[path][key], key) for key in ready_fields)
        require(0 <= first_eligible <= ready <= latched, "Invalid first-refresh observations")
        result["first_refresh_after_observed_gpu_ready"] = {
            "observations": ready, "on_first": first_eligible,
            "observed_fraction": first_eligible / ready if ready else None,
            "observation_coverage": ready / latched,
        }
    cadence = histograms["LatchObservedGapUS"]["bin_deltas"]
    result["gap_over_33ms_fraction_bounds"] = fraction_above(cadence, 33000)
    result["gap_over_two_refresh_fraction_bounds"] = fraction_above(cadence, 2_000_000 / conditions["refresh_hz"])
    return result


def load_run(folder, run, mode, expected_fat, minimum_ms):
    conditions = run["conditions"]
    validate_conditions(conditions, mode)
    manifest, _ = read_capture(folder, run["manifest"])
    runtime, runtime_digest = read_capture(folder, run["runtime"])
    trace, trace_digest = read_capture(folder, run["trace"])
    require(manifest["serial"] == runtime["serial"] == trace["serial"] == SERIAL and runtime["macos_desktop_observed"] is True,
            "A capture is not the bound tablet's observed desktop")
    require(not trace["panic"], "A panic interrupted this boot")
    session = str(uuid.UUID(runtime["boot_session"]))
    require(expected_fat == runtime["boot_volume_sha256"] == manifest["payload"]["payload_sha256"], "Boot FAT differs from the selected arm")
    kernel = hex_digest(trace["kernel_sha256"], 64, "kernel SHA256")
    token = hex_digest(trace["token"], 16, "trace token")
    require(kernel == manifest["base_kernel_sha256"] == runtime["kernel_sha256"]
            and token == manifest["boot_trace"]["token"] == runtime["boot_trace_token"], "Kernel or token differs between the captures")
    require(all(runtime["display"][key] == conditions[key] for key in ("width", "height", "refresh_hz")),
            "Observed runtime display mode differs from the fixed workload")
    start, end = (integer(value, "window_ms") for value in run["window_ms"])
    timestamps = sample_times(trace)
    require(min(timestamps.values()) <= start < end <= max(timestamps.values()) and end - start >= minimum_ms,
            "Declared uptime window is not covered by the boot trace or is too short")
    stable_desktop_and_backlight(trace, timestamps, start, end, conditions)
    online = conditions["power_source"] != "battery"
    rows = trace_pmic_rows(trace, timestamps)
    power_method, capture_digest = "boot-trace", None
    if "pmic_capture" in run:
        rows, capture_digest = observed_pmic(folder, run, session, rows, start, end)
        power_method = "live-sysctl"
    polls = power_samples(rows, start, end, online, require_complete=mode != "performance" or capture_digest is not None)
    if mode == "performance":
        result = summarize_frames(folder, run["frames"], runtime, conditions, start, end, minimum_ms)
        if online:
            result["adapter_id"] = polls[0]["adapter"]
    else:
        result = summarize_power(polls, minimum_ms, online)
    return {"boot_session": session, "boot_trace_token": token, "kernel_sha256": kernel, "fat_sha256": expected_fat,
            "trace_capture_sha256": trace_digest, "runtime_capture_sha256": runtime_digest,
            "pmic_method": power_method, "pmic_capture_sha256": capture_digest, **result}


def pair_comparison(reference, candidate, mode, conditions):
    require(abs(candidate["duration_ms"] - reference["duration_ms"]) <= max(2000, reference["duration_ms"] * .05),
            "Paired observed durations differ by more than 5% (minimum tolerance 2 seconds)")
    if mode == "performance":
        metric = "observed_latches_per_second"
        path = conditions["frame_path"]
        require(candidate.get("adapter_id") == reference.get("adapter_id"), "Paired frame workloads have different adapter types")
        reference_slow = reference["gap_over_33ms_fraction_bounds"]
        candidate_slow = candidate["gap_over_33ms_fraction_bounds"]
        slow_reduction = 1 - candidate_slow["upper"] / reference_slow["lower"] if reference_slow["lower"] else None
        cadence = candidate["gap_over_two_refresh_fraction_bounds"]
        return {"candidate_minus_reference_latches_per_second": candidate[metric] - reference[metric],
                "candidate_minus_reference_aborts": candidate["mode_counters"][path]["Aborted"] - reference["mode_counters"][path]["Aborted"],
                "candidate_proven_within_two_refresh_95pct": cadence["upper"] <= .05,
                "candidate_proven_slower_than_two_refresh_95pct": cadence["lower"] > .05,
                "long_gap_reduction_lower_bound": slow_reduction,
                "latch_gap_p95_us_bounds": {name: run["histograms"]["LatchObservedGapUS"]["p95_us_bound"]
                                            for name, run in (("reference", reference), ("candidate", candidate))}}
    for field, tolerance in (("start_soc_centi_percent", 500), ("start_temp_centi_c", 200)):
        require(abs(candidate[field] - reference[field]) <= tolerance, f"Paired {field} differs beyond tolerance")
    result = {"reference_minus_candidate_battery_discharge_mw": reference["mean_battery_discharge_mw_signed"] - candidate["mean_battery_discharge_mw_signed"],
              "reference_minus_candidate_gauge_discharge_ua": reference["gauge_mean_battery_discharge_ua_signed"] - candidate["gauge_mean_battery_discharge_ua_signed"]}
    if mode == "ac":
        result["candidate_minus_reference_usb_input_mw"] = candidate["mean_usb_input_mw"] - reference["mean_usb_input_mw"]
    return result


def report(path, minimum_seconds):
    study, campaign_digest = read_capture(path.parent, path.name)
    mode = study["mode"]
    require(mode in ("battery", "ac", "performance"), "Select battery, ac, or performance in the campaign")
    require(len(study["pairs"]) == 3, "Exactly three complete pairs are required")
    default_seconds = 30 if mode == "performance" else 300
    minimum_ms = 1000 * (minimum_seconds if minimum_seconds is not None else default_seconds)
    require(minimum_ms >= (30_000 if mode == "performance" else 60_000), "The observation duration is too short for this mode")
    fats = {arm: hex_digest(study[f"{arm}_fat_sha256"], 64, f"{arm} Boot FAT SHA256") for arm in ("reference", "candidate")}
    require(fats["reference"] != fats["candidate"], "Reference and candidate must identify different configurations")
    conditions = study["pairs"][0]["reference"]["conditions"]
    seen_sessions, seen_traces, methods = set(), set(), set()
    pairs = []
    for index, pair in enumerate(study["pairs"], 1):
        measured = {}
        for arm, expected in fats.items():
            try:
                run = pair[arm]
                require(run["conditions"] == conditions, "Workload, fixture, panel, power, network or accessories changed")
                entry = load_run(path.parent, run, mode, expected, minimum_ms)
                require(entry["boot_session"] not in seen_sessions and entry["trace_capture_sha256"] not in seen_traces,
                        "A physical boot or trace was reused between paired windows")
                seen_sessions.add(entry["boot_session"])
                seen_traces.add(entry["trace_capture_sha256"])
                methods.add(entry["pmic_method"])
                measured[arm] = entry
            except (KeyError, OSError, TypeError, ValueError) as error:
                raise ValueError(f"Pair {index} {arm}: {error}") from error
        try:
            comparison = pair_comparison(measured["reference"], measured["candidate"], mode, conditions)
        except ValueError as error:
            raise ValueError(f"Pair {index}: {error}") from error
        pairs.append({**measured, "comparison": comparison})
    require(len(methods) == 1, "PMIC collection methods differ among paired windows")
    result = {"mode": mode, "serial": SERIAL, "conditions": conditions, "minimum_observed_duration_ms": minimum_ms,
              "campaign_sha256": campaign_digest, "pairs": pairs}
    if mode == "battery":
        benefit = [row["comparison"]["reference_minus_candidate_battery_discharge_mw"] for row in pairs]
        gauge = [row["comparison"]["reference_minus_candidate_gauge_discharge_ua"] for row in pairs]
        fraction = [gain / row["reference"]["mean_battery_discharge_mw_signed"] for row, gain in zip(pairs, benefit)]
        spread = max(max(values) - min(values) for values in ([row[arm]["mean_battery_discharge_mw_signed"] for row in pairs]
                                                             for arm in fats))
        median_gain = statistics.median(benefit)
        median_fraction = statistics.median(fraction)
        consistent = min(benefit) > 0 and min(gauge) > 0 and median_gain > spread
        result["battery_comparison"] = {"median_reference_minus_candidate_mw": median_gain, "maximum_within_arm_range_mw": spread,
                                        "median_battery_discharge_reduction_fraction": median_fraction,
                                        "consistent_energy_and_gauge_improvement": consistent,
                                        "ten_percent_reduction_target_met": consistent and median_fraction >= .10}
    elif mode == "ac":
        result["ac_comparison"] = {
            "median_candidate_minus_reference_usb_input_mw": statistics.median(
                row["comparison"]["candidate_minus_reference_usb_input_mw"] for row in pairs),
            "median_reference_minus_candidate_battery_discharge_mw": statistics.median(
                row["comparison"]["reference_minus_candidate_battery_discharge_mw"] for row in pairs),
            "sustained_net_charge_windows": {arm: sum(row[arm]["sustained_net_charge"] for row in pairs) for arm in fats},
        }
    else:
        result["performance_comparison"] = {
            "median_candidate_minus_reference_latches_per_second": statistics.median(
                row["comparison"]["candidate_minus_reference_latches_per_second"] for row in pairs),
        }
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("campaign", type=Path, nargs="?", help="Saved paired campaign JSON")
    parser.add_argument("--min-seconds", type=int, help="Minimum actual observation time for every arm (default 300 power, 30 frames)")
    parser.add_argument("--emit-pmic-collector", action="store_true", help="Print a transient, read-only macOS collector")
    parser.add_argument("--collect-seconds", type=int, default=330, help="Collector duration in seconds, from 60 to 600")
    args = parser.parse_args()
    if args.emit_pmic_collector:
        if args.campaign or args.min_seconds is not None or not 60 <= args.collect_seconds <= 600:
            parser.error("Collector requires 60 to 600 seconds and no campaign options")
        print(f"const COLLECT_SECONDS = {args.collect_seconds};\n{PMIC_COLLECTOR}", end="")
        return
    if args.campaign is None:
        parser.error("A paired campaign JSON file is required")
    try:
        result = report(args.campaign, args.min_seconds)
    except (KeyError, OSError, TypeError, ValueError, plistlib.InvalidFileException) as error:
        parser.exit(2, f"{parser.prog}: {error}\n")
    json.dump(result, sys.stdout, indent=2, allow_nan=False)
    print()


if __name__ == "__main__":
    main()
