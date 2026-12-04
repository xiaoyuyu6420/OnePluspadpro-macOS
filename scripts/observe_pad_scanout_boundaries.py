"""Locate missed refreshes on the connected OPD2404 desktop and restore its daily image."""
import os
import subprocess
import time

from run_pad_connected_imports import BASE, PROFILE, boot_on_saved_network, comp, qualify, read, receipt_matches
from select_pad_connected_desktop import qualify_pair
from desktop_phases import phase_report
from stage_pad_scoped_gpu import CP_PROFILES, FENCE_PROFILES, RUNTIME_PROFILE, SPLIT_CLEAN_PROFILES


PREVIOUS = BASE / "connected-thermal-headroom"
DAILY = BASE / "resident-thermal-headroom"
UNIT = "unixnupad-connected-thermal-headroom.service"
FENCE_RUN = BASE / "connected-scanout-fence-stages"
SENSOR_RUN = BASE / "connected-tsens-valid-retry"
CLOCK_RUN = BASE / "connected-cp-fence-clock"
WORKLOOP_RUN = BASE / "connected-fence-workloop"
HISTORY_RUN = BASE / "connected-on-demand-swap-history"
INTERIM_RUNS = (FENCE_RUN, SENSOR_RUN, CLOCK_RUN, WORKLOOP_RUN, HISTORY_RUN)


def wait_for_daily(previous, unit):
    comp.trial.record("waiting for preceding GPU observation", previous=previous.name)
    phases = {"resident readback complete"}
    if previous in INTERIM_RUNS:
        phases.update({"ready for next GPU boot in Android", "waiting for resident desktop readback"})
    while True:
        status = read(previous / "return-status.json")
        if status["phase"] in phases:
            break
        state = subprocess.check_output(["systemctl", "show", unit, "-p", "ActiveState", "--value"],
                                        text=True).strip()
        if state not in ("active", "activating", "deactivating"):
            # The preceding owner can publish its final result between the reads.
            status = read(previous / "return-status.json")
            if status["phase"] in phases:
                break
            raise RuntimeError("Daily observer stopped before collecting its hardware trace")
        time.sleep(10)
    decision = read(previous / "comparison.json")
    selected = decision["selected"]
    allowed = {DAILY.name} if previous == PREVIOUS else {
        DAILY.name, "resident-display-queue-cleanup", "resident-upstream-gpu-shaders"}
    if previous in INTERIM_RUNS:
        for driver in INTERIM_RUNS[:INTERIM_RUNS.index(previous) + 1]:
            allowed.add(driver.name.replace("connected-", "resident-", 1))
    if selected not in allowed or status.get("selected") != selected:
        raise RuntimeError("Unrecognized daily selection")
    daily = BASE / selected
    restore = previous / "restore"
    if (restore / "fallback/boot-update.json").exists():
        restore /= "fallback"
    if not receipt_matches(daily, restore / "boot-update.json"):
        raise RuntimeError("The installed daily receipt differs from the final selection")
    if status["phase"] != "resident readback complete":
        bounded = selected.replace("resident-", "connected-", 1)
        if not read(BASE / bounded / "selection.json").get("healthy_desktop"):
            raise RuntimeError("The selected driver's bounded desktop was unhealthy")
        score = qualify_pair(bounded, selected)
        if not score["qualified"]:
            raise RuntimeError("The installed driver lacks a qualified connected observation")
        if status["phase"] == "waiting for resident desktop readback":
            if not score["connected_120_fps"]:
                raise RuntimeError("Unexpected boot of a resident below the target")
        elif decision.get("ready_in_android") is not True or decision.get("normal_boot_started") is not False:
            raise RuntimeError("Previous observer has not released the bound Android tablet")
        return daily, restore / "boot-update.json"
    trace = read(restore / "xnu/boot-trace.json")
    payload = read(daily / "payload-build.json")
    if (not status.get("visible") or status.get("selected") != daily.name or trace["panic"]
            or trace["serial"] != "????????" or trace["token"] != payload["boot_trace"]["token"]
            or trace["kernel_sha256"] != payload["payload"]["payload_kernel_sha256"]
            or not trace.get("desktop_scanout", {}).get("presented_after_unlock")):
        raise RuntimeError("The selected daily desktop did not complete its own unlocked readback")
    return daily, restore / "boot-update.json"


def main():
    profile = os.environ.get("UNIXNU_PAD_GPU_PROFILE", "scanout-boundaries")
    if profile not in ("scanout-boundaries", "upstream-gpu-shaders", "display-queue-cleanup", *SPLIT_CLEAN_PROFILES):
        raise ValueError(f"Unknown scanout observation profile {profile}")
    profiles = ("upstream-gpu-shaders", profile) if profile == "display-queue-cleanup" else (profile,)
    pairs = {BASE / ("connected-" + p): BASE / ("resident-" + p) for p in profiles}
    run = next(iter(pairs))
    comp.HERE = comp.trial.HERE = run
    previous, unit = PREVIOUS, UNIT
    if profile == RUNTIME_PROFILE:
        previous, unit = HISTORY_RUN, "unixnupad-swap-history-093950cd.service"
    elif profile == "on-demand-swap-history":
        previous, unit = WORKLOOP_RUN, "unixnupad-fence-workloop-8c21e6e7.service"
    elif profile == "fence-workloop":
        previous, unit = CLOCK_RUN, "unixnupad-cp-fence-clock-c814c2ee.service"
    elif profile == "cp-fence-clock":
        previous, unit = SENSOR_RUN, "unixnupad-tsens-valid-ecf1447d.service"
    elif profile == "tsens-valid-retry":
        previous, unit = FENCE_RUN, "unixnupad-scanout-fence-stages-3716ae33.service"
    elif profile in SPLIT_CLEAN_PROFILES:
        previous, unit = BASE / "connected-upstream-gpu-shaders", "unixnupad-display-queue-comparison-3b7e8c34.service"
    daily, receipt = wait_for_daily(previous, unit)
    comp.STABLE = daily
    comp.PRIOR_RESTORE = receipt
    comp.PAIRS = list(pairs.items())
    comp.SAVED_PROFILE = PROFILE
    comp.verify()
    if len(pairs) == 2 or profile in SPLIT_CLEAN_PROFILES:
        control = {"tsens-valid-retry": FENCE_RUN, "cp-fence-clock": SENSOR_RUN,
                   "fence-workloop": CLOCK_RUN, "on-demand-swap-history": WORKLOOP_RUN,
                   RUNTIME_PROFILE: SENSOR_RUN}.get(profile, BASE / "connected-display-queue-cleanup")
        controls = list(pairs) if len(pairs) == 2 else [control, run]
        inputs = [read(folder / "host-verification.json") for folder in controls]
        matching = ("metal_sha256", "turnip_sha256", "authenticated_bridge_sha256")
        if profile == RUNTIME_PROFILE:
            matching = ("kernel_sha256", "turnip_sha256", "scoped_driver_revision")
            if any(inputs[0][key] == inputs[1][key] for key in ("metal_sha256", "authenticated_bridge_sha256")):
                raise ValueError("The runtime comparison did not change the Metal bridge and plugin")
        for key in matching:
            if inputs[0][key] != inputs[1][key]:
                raise ValueError(f"The display comparison changed {key}")
    baseline = qualify_pair(daily.name.replace("resident-", "connected-", 1), daily.name)
    if not baseline["qualified"]:
        raise RuntimeError("Missing connected desktop baseline")
    if baseline["connected_120_fps"]:
        comp.trial.record("daily desktop already meets the connected 120 fps target", selected=daily.name)
        return
    last_boot = previous / "selected-daily-boot"
    if profile == "fence-workloop" and (last_boot / "return-status.json").is_file():
        boot = read(last_boot / "device/result.json")
        if boot["serial"] != "????????" or not boot["bootloader_accepted"]:
            raise RuntimeError("Selected daily boot identity differs")
        comp.trial.record("waiting for bound Android after the normal desktop", selected=daily.name)
        comp.run.ready()
        comp.run.match_installed(daily)
        comp.run.capture(daily, last_boot / "xnu")
    else:
        comp.trial.expect_android()
    comp.run.match_installed(daily)
    comp.wifi.with_local_ap = boot_on_saved_network
    base_measure = comp.measure

    def measure(folder):
        result = base_measure(folder, seconds=430, qualify=qualify)
        result["use_candidate"] = False
        if result["healthy_desktop"] and result.get("candidate", {}).get("qualified"):
            rated = qualify_pair(folder.name, pairs[folder].name)
            result["connected_desktop_qualified"] = rated["qualified"]
            if rated["qualified"]:
                phases = phase_report(folder)
                comp.save(folder / "animation-phases.json", phases)
                result["physical_refresh_boundaries"] = phases["phases"]["open"].get(
                    "panel_cadence", {}).get("missed_refresh_by_programming_time")
                result["connected_120_fps"] = rated["connected_120_fps"]
                if folder.name == "connected-display-queue-cleanup" or profile in SPLIT_CLEAN_PROFILES:
                    result["family_queue_events"] = phases["phases"]["open"].get("swap_queue", {}).get("family_queue_events")
                improved = (profile != "scanout-boundaries" and rated["full"]["fps"] > baseline["full"]["fps"]
                            and rated["best30"]["fps"] >= baseline["best30"]["fps"])
                result["use_candidate"] = bool((rated["connected_120_fps"] or improved) and result["physical_refresh_boundaries"])
                if profile in SPLIT_CLEAN_PROFILES:
                    clean = phases["phases"]["open"].get("direct_clean", {})
                    result["direct_clean"] = clean
                    result["use_candidate"] &= (clean.get("clean_worker", 0) > 0 and
                        abs(clean["clean_worker"] + clean["clean_inline"] - clean["direct_frames"]) <= 1)
                if profile in FENCE_PROFILES:
                    result["first_preprogram_boundary"] = phases["phases"]["open"].get(
                        "panel_cadence", {}).get("first_preprogram_boundary")
                if profile == "tsens-valid-retry":
                    result["thermal_limits"] = phases["phases"]["open"].get("thermal_limits", {})
                    readings = result["thermal_limits"].get("readings", {})
                    result["use_candidate"] &= readings.get("tsens_retry_ok", 0) > 0
                if profile in CP_PROFILES:
                    result["job_timing"] = phases["phases"]["open"].get("job_timing")
                    jobs = (result["job_timing"] or {}).get("retired_jobs", {})
                    result["all_job_times_from_cp"] = bool(jobs.get("timed") and jobs.get("cp_stamped") == jobs["timed"])
                    if profile == "cp-fence-clock":
                        result["use_candidate"] = False
                    else:
                        dispatch = phases["phases"]["open"].get("fence_dispatch", {})
                        result["fence_dispatch"] = dispatch
                        if profile == "fence-workloop":
                            result["use_candidate"] &= bool(dispatch.get("soft_consumed") and result["all_job_times_from_cp"])
                if profile == "on-demand-swap-history":
                    history = phases["phases"]["open"].get("swap_queue", {}).get("history", {})
                    result["swap_history"] = history
                    result["use_candidate"] &= history.get("max_capacity") == 0 and history.get("notes_without_history_query", 0) > 0
                if rated["connected_120_fps"]:
                    result["use_candidate"] = True
                if profile == RUNTIME_PROFILE:
                    reference = phase_report(SENSOR_RUN)["phases"]
                    result["runtime_comparison"] = {}
                    for label, sample in (("installed_runtime", reference), ("updated_runtime", phases["phases"])):
                        window = sample["open"]
                        jobs = window.get("job_timing", {})
                        result["runtime_comparison"][label] = {
                            "scanout": window["scanout"],
                            "submissions": jobs.get("timed_submissions"),
                            "retirements": jobs.get("retired_jobs", {}).get("timed"),
                            "memory": window.get("gpu_memory"),
                            "post_close_memory": sample["after"].get("gpu_memory"),
                        }
                    observed = result["runtime_comparison"]["updated_runtime"]
                    memory = observed["memory"] or {}
                    result["use_candidate"] &= bool(observed["submissions"] and observed["retirements"]
                        and memory.get("allocation_failures") == 0 and memory.get("import_failures") == 0)
        comp.save(folder / "selection.json", result)
        return result

    comp.measure = measure
    comp.main(initially_installed=daily, keep_android_between_rounds=profile in SPLIT_CLEAN_PROFILES)


if __name__ == "__main__":
    os.umask(0o077)
    try:
        main()
    except Exception as error:
        comp.trial.record("stopped", reason=str(error))
        raise
