"""Align physical scanout and GPU counters to the AppKit window's lifetime."""
import argparse
import json
from pathlib import Path
from read_pad_boot_trace import desktop_charging_intervals


def records(rows):
    return {row["sample"]: row.get("fields", row) for row in rows}


def delta(rows, start, end, key):
    result = int(rows[end][key]) - int(rows[start][key])
    if result < 0:
        raise ValueError(f"{key} went backwards during samples {start}..{end}")
    return result


def phase_report(run):
    boot = json.loads((run / "xnu/boot-trace.json").read_text())
    app = json.loads((run / "data-observation.json").read_text())
    written = json.loads((run / "boot-update.json").read_text())
    payload = json.loads((run / "payload-build.json").read_text())
    if (any(item["serial"] != "????????" for item in (boot, app, written))
            or not written["readback_verified"] or written["target"] != "/dev/block/sda15"
            or written["sha256"] != payload["payload"]["payload_sha256"]
            or boot["kernel_sha256"] != written["kernel_sha256"]
            or boot["kernel_sha256"] != payload["payload"]["payload_kernel_sha256"]
            or boot["token"] != payload["boot_trace"]["token"]):
        raise ValueError("Device, installed image or boot trace identity mismatch")
    tokens = [entry for entry in app.get("corewlan", []) if entry.startswith("corewlan-boot-token-")]
    if tokens and tokens != ["corewlan-boot-token-" + boot["token"]]:
        raise ValueError("Guest animation log belongs to another boot")
    lines = app["animation_output"]
    if not ("window-open" in lines and "closed" in lines and app["temporary_job_removed"]):
        raise ValueError("Missing native window lifecycle")
    opened, ended = (next(float(x.split()[1]) * 1000 for x in lines if x.startswith(marker))
                     for marker in ("uptime-start ", "uptime-end "))
    return animation_phases(boot, opened, ended)


def animation_phases(boot, opened, ended):
    """Align counters from a verified boot with its animation's monotonic times in ms."""
    if not 0 <= opened < ended:
        raise ValueError("Invalid AppKit animation interval")
    clock = {v["sequence"]: v["uptime_ms"] for v in boot["samples"]}
    flip = records(boot["page_flips"])
    timing = records(boot.get("presentation_time", []))
    gpu = boot.get("a750_phases", {})
    all_memory = records(gpu.get("memory", []))
    memory = {i: row for i, row in all_memory.items()
              if all(row.get(k, "").isdigit() for k in ("read_import_kib", "write_import_kib"))}
    dvfs = {i: row for i, row in records(gpu.get("dvfs", [])).items() if row.get("gx_samples", "").isdigit()}
    queue = records(gpu.get("swap-queue", []))
    clean = records(gpu.get("display-wake", []))
    cadence = records(boot.get("direct_cadence", []))
    jobs = records(gpu.get("job-time", []))
    submit = records(gpu.get("submit-time", []))
    ranges = records(gpu.get("cache-ranges", []))
    retire_groups = records(gpu.get("retire-groups", []))
    fence = {i: dict(retired=row["fence"].split(":")[1]) for i, row in
             records(gpu.get("graphics-progress", [])).items() if row.get("known_fence") == "1"}

    def physical(first, last):
        frames = delta(flip, first, last, "latched")
        if frames != delta(flip, first, last, "direct"):
            raise ValueError("Mixed presentation paths")
        span = clock[last] - clock[first]
        return {"samples": [first, last], "uptime_ms": [clock[first], clock[last]],
                "elapsed_ms": span, "direct_frames": frames, "fps": round(frames * 1000 / span, 3)}

    phases = {}
    for name, begin, end in (("before", opened - 15000, opened), ("open", opened, ended),
                             ("after", ended, ended + 30000)):
        ids = sorted(i for i in flip if begin < clock[i] < end)
        report = {"scanout": None, "matched_counters": None, "swap_queue": None}
        phases[name] = report
        memory_ids = sorted(i for i, row in all_memory.items() if begin < clock[i] < end and
                            all(row.get(k, "").isdigit() for k in ("live_mib", "alloc_failed", "import_failed")))
        if memory_ids:
            first, last = memory_ids[0], memory_ids[-1]
            live = [int(all_memory[i]["live_mib"]) for i in memory_ids]
            report["gpu_memory"] = {
                "samples": len(live), "uptime_ms": [clock[first], clock[last]],
                "first_live_mib": live[0], "last_live_mib": live[-1], "max_live_mib": max(live),
                "allocation_failures": delta(all_memory, first, last, "alloc_failed") if first != last else None,
                "import_failures": delta(all_memory, first, last, "import_failed") if first != last else None,
            }
        if len(ids) < 2:
            continue
        if name != "open":
            total = delta(flip, ids[0], ids[-1], "latched")
            direct = delta(flip, ids[0], ids[-1], "direct")
            if total != direct:
                # A display sleep/blank after the app closes can legitimately
                # switch paths. Preserve the counters without assigning a rate.
                report["mixed_scanout"] = {"samples": [ids[0], ids[-1]], "latched": total, "direct": direct}
                continue
        report["scanout"] = physical(ids[0], ids[-1])
        aligned = [i for i in ids if i in clean and {"clean_worker", "clean_inline", "clean_crossed"} <= clean[i].keys()]
        if len(aligned) >= 2:
            a, b = aligned[0], aligned[-1]
            report["direct_clean"] = {**physical(a, b), **{
                key: delta(clean, a, b, key) for key in ("clean_worker", "clean_inline", "clean_crossed")}}
        dispatch_keys = ("consumed", "soft_consumed", "dispatch_us", "dispatch_crossed")
        aligned = [i for i in ids if i in clean and set(dispatch_keys) <= clean[i].keys()]
        if len(aligned) >= 2:
            a, b = aligned[0], aligned[-1]
            counts = {key: delta(clean, a, b, key) for key in dispatch_keys}
            if all({"gate_ready", "gate_retry"} <= clean[i].keys() for i in (a, b)):
                counts.update({key: delta(clean, a, b, key) for key in ("gate_ready", "gate_retry")})
            report["fence_dispatch"] = {**physical(a, b), **counts,
                "mean_dispatch_us": round(counts["dispatch_us"] / counts["consumed"], 2) if counts["consumed"] else None}
        thermal = [dvfs[i] for i in ids if i in dvfs and
                   all(k in dvfs[i] for k in ("level", "temp_deci_c"))]
        if thermal:
            temperatures = [int(row["temp_deci_c"]) for row in thermal]
            levels = [int(row["level"]) for row in thermal]
            report["thermal_samples"] = {"count": len(thermal),
                "hottest_sensor_range_deci_c": [min(temperatures), max(temperatures)],
                "requested_level_range": [min(levels), max(levels)],
                "samples_at_231_mhz_floor": levels.count(1)}
        limits = [i for i in ids if i in ranges and {"warm_limited", "cooling"} <= ranges[i].keys()]
        if len(limits) >= 2:
            a, b = limits[0], limits[-1]
            report["thermal_limits"] = {**physical(a, b),
                "governor_decisions_limited_in_warm_band": delta(ranges, a, b, "warm_limited"),
                "governor_samples_at_cooldown_floor": delta(ranges, a, b, "cooling")}
            reasons = ("tsens_retry_ok", "tsens_invalid", "busy_invalid", "hot")
            if all(set(reasons) <= ranges[i].keys() for i in (a, b)):
                report["thermal_limits"]["readings"] = {key: delta(ranges, a, b, key) for key in reasons}
        aligned = sorted(set(ids) & cadence.keys())
        stages = ("before_fence_query", "until_fence_ready", "surface_setup", "clean_to_program", "unobserved")
        # UFS reads while the gate is running. Use complete counter snapshots
        # when the new per-presentation breakdown is available.
        aligned = [i for i in aligned if stages[0] not in cadence[i] or
                   sum(int(cadence[i][key]) for key in stages) == int(cadence[i]["before"]) + int(cadence[i]["both"])]
        if len(aligned) >= 2:
            a, b = aligned[0], aligned[-1]
            scan = physical(a, b)
            frames = scan["direct_frames"]
            adjacent = delta(cadence, a, b, "adjacent")
            if adjacent > frames:
                raise ValueError("More adjacent refresh deliveries than physical frames")
            report["panel_cadence"] = {**scan, "both_links_advanced_once": adjacent,
                "percent_of_frames_on_next_refresh": round(100 * adjacent / frames, 2) if frames else None}
            fields = ("before", "after", "both")
            if all(set(fields) <= cadence[i].keys() for i in (a, b)):
                missed = {key: delta(cadence, a, b, key) for key in fields}
                unpaired = frames - adjacent - sum(missed.values())
                if unpaired < 0:
                    raise ValueError("Classified refreshes exceed physical presentations")
                report["panel_cadence"]["missed_refresh_by_programming_time"] = {
                    **missed, "unpaired": unpaired}
                if all(stages[0] in cadence[i] for i in (a, b)):
                    report["panel_cadence"]["first_preprogram_boundary"] = {
                        key: delta(cadence, a, b, key) for key in stages}
        aligned = sorted(set(ids) & timing.keys() & memory.keys() & dvfs.keys())
        if len(aligned) >= 2:
            a, b = aligned[0], aligned[-1]
            measured = physical(a, b)
            frames = measured["direct_frames"]
            waits = delta(timing, a, b, "waits")
            busy = delta(dvfs, a, b, "gx_samples")
            measured.update({
                "waited_frames": waits, "waits_ge_8ms": delta(timing, a, b, "over_8ms"),
                "mean_ms_per_wait": round(delta(timing, a, b, "fence_us") / (1000 * waits), 3) if waits else None,
                "qualified_gx_samples": busy,
                "qualified_gx_samples_per_second": round(busy * 1000 / measured["elapsed_ms"], 2),
            })
            if frames:
                for key in ("fence_us", "flush_us", "latch_us"):
                    measured[key.removesuffix("_us") + "_ms_per_frame"] = round(delta(timing, a, b, key) / (1000 * frames), 3)
                for key in ("read_import_kib", "write_import_kib"):
                    measured[key.removesuffix("_kib") + "_mib_per_frame"] = round(delta(memory, a, b, key) / (1024 * frames), 3)
            report["matched_counters"] = measured
        aligned = [i for i in ids if i in submit and {"pin_ro_bytes", "pin_rw_bytes"} <= submit[i].keys()]
        if len(aligned) >= 2:
            a, b = aligned[0], aligned[-1]
            scan = physical(a, b)
            ro = delta(submit, a, b, "pin_ro_bytes")
            rw = delta(submit, a, b, "pin_rw_bytes")
            report["read_import_pins"] = {**scan, "cpu_read_only_bytes": ro, "cpu_writable_bytes": rw,
                "cpu_writable_percent": round(100 * rw / (ro + rw), 2) if ro + rw else None}
        aligned = sorted(set(ids) & timing.keys() & jobs.keys() & submit.keys())
        if len(aligned) >= 2:
            a, b = aligned[0], aligned[-1]
            submissions = delta(submit, a, b, "count")
            durations = {k: delta(submit, a, b, k) for k in (
                "validate_us", "audit_us", "mappings_us", "log_us", "ring_us", "total_us")}
            report["job_timing"] = {
                **physical(a, b),
                "retired_jobs": {k: delta(jobs, a, b, k) for k in (
                    "timed", "cp_stamped", "over_8ms", "over_16ms", "over_33ms", "over_100ms")},
                "timed_submissions": submissions,
                "mean_us_per_submission": {
                    k: round(v / submissions, 2) if submissions else None for k, v in durations.items()},
                "display_fence_wait_us": delta(timing, a, b, "fence_us"),
            }
            if all(key in jobs[i] for i in (a, b) for key in ("observed_ms", "busy_ms")):
                observed, busy = [(int(jobs[b][k]) - int(jobs[a][k])) % (1 << 32)
                                  for k in ("observed_ms", "busy_ms")]
                report["job_timing"]["hardware_busy"] = {
                    "observed_ms": observed, "busy_ms": busy,
                    "percent_of_valid_time": round(100 * busy / observed, 2) if observed else None}
        aligned = sorted(set(ids) & ranges.keys() & fence.keys())
        if len(aligned) >= 2:
            a, b = aligned[0], aligned[-1]
            sample = physical(a, b)
            frames = sample["direct_frames"]
            retired = delta(fence, a, b, "retired")
            usec = delta(ranges, a, b, "elapsed_us")
            size = delta(ranges, a, b, "bytes")
            report["cache_and_retirement"] = {
                **sample, "retired_fence_delta": retired, "maintained_bytes": size, "range_elapsed_us": usec,
                "retirements_per_frame": round(retired / frames, 3) if frames else None,
                "range_ms_per_retirement": round(usec / (1000 * retired), 3) if retired else None,
                "range_ms_per_frame": round(usec / (1000 * frames), 3) if frames else None,
            }
            if all({"worker_bytes", "canceled_bytes"} <= ranges[i].keys() for i in (a, b)):
                executed = delta(ranges, a, b, "worker_bytes")
                canceled = delta(ranges, a, b, "canceled_bytes")
                report["cache_and_retirement"]["read_clean_worker"] = {
                    "completed_on_worker_bytes": executed, "completed_by_submitter_after_cancel_bytes": canceled,
                    "worker_percent_of_assigned_bytes": round(100 * executed / (executed + canceled), 2)
                    if executed + canceled else None}
        aligned = sorted(set(ids) & retire_groups.keys())
        if len(aligned) >= 2:
            a, b = aligned[0], aligned[-1]
            count = delta(retire_groups, a, b, "jobs")
            acquires = delta(retire_groups, a, b, "vm_acquires")
            if acquires > count:
                raise ValueError("VM acquisitions exceed covered completed jobs")
            report["retire_groups"] = {**physical(a, b), "completed_jobs": count,
                "full_vm_acquires": acquires, "redundant_acquires_avoided": count - acquires}
        aligned = sorted(set(ids) & queue.keys())
        if len(aligned) >= 2:
            a, b = aligned[0], aligned[-1]
            count = delta(queue, a, b, "sampled")
            early = delta(queue, a, b, "overlapping")
            if early > count:
                raise ValueError("Overlap exceeds sampled submissions")
            late = count - early
            lateness_us = delta(queue, a, b, "after_latch_us")
            report["swap_queue"] = {**physical(a, b), "validated_submissions": count,
                "validated_before_or_at_previous_latch": early,
                "validated_after_previous_latch": late,
                "positive_lateness_ms_per_submission": round(lateness_us / (1000 * count), 3) if count else None,
                "mean_late_validation_ms_after_latch":
                    round(lateness_us / (1000 * late), 3) if late else None,
                "mean_validation_to_submit_ms":
                    round(delta(queue, a, b, "validated_to_submit_us") / (1000 * count), 3) if count else None}
            cleanup = ("timing_queries", "queue_clears", "discarded")
            if all(set(cleanup) <= queue[i].keys() for i in (a, b)):
                report["swap_queue"]["family_queue_events"] = {key: delta(queue, a, b, key) for key in cleanup}
            overlap = ("committed", "next_queued", "current_changed")
            if all(set(overlap) <= queue[i].keys() for i in (a, b)):
                report["swap_queue"]["in_flight_events"] = {key: delta(queue, a, b, key) for key in overlap}
            if all({"history_capacity", "history_skipped"} <= queue[i].keys() for i in aligned):
                report["swap_queue"]["history"] = {
                    "max_capacity": max(int(queue[i]["history_capacity"]) for i in aligned),
                    "notes_without_history_query": delta(queue, a, b, "history_skipped")}
            # Arrival is counted at submit, adjacency at the physical latch.
            # Use identical sample boundaries and keep the two populations separate.
            if a in cadence and b in cadence:
                frames = report["swap_queue"]["direct_frames"]
                consecutive = delta(cadence, a, b, "adjacent")
                if consecutive <= frames:
                    report["swap_queue"].update(both_links_next_refresh=consecutive,
                                                other_direct_latches=frames - consecutive)
    capture = boot.get("desktop_scanout", {})
    result = {"kernel_sha256": boot["kernel_sha256"], "window_markers_uptime_ms": [opened, ended],
              "captured_console_state": capture.get("console_state", "unknown"),
              "captured_after_unlock": capture.get("presented_after_unlock"), "phases": phases}
    if polls := boot.get("charging", {}).get("pmic"):
        result["charging_during_animation"] = desktop_charging_intervals(
            polls, boot.get("desktop_sessions", []), window_ms=(opened, ended))
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    print(json.dumps(phase_report(parser.parse_args().run), indent=2))
