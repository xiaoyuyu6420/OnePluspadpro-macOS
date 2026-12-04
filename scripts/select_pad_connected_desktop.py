#!/usr/bin/env python3
"""Rank actual connected OPD2404 presentations and pair them with daily images."""
from pathlib import Path

from run_pad_associated_tiles import BASE, comp, qualify, read
from stage_pad_scoped_gpu import ROOT, sha

PAIRS = (
    ("connected-guarded-router", "resident-wifi-cache-ranges"),
    ("connected-encode-arguments", "resident-sheng-encode-arguments"),
    ("connected-read-import-snoop", "resident-read-import-snoop"),
)


def complete_board_memory(folder, trace):
    memory = trace["ram_latest"]
    stock = read(ROOT / "evidence/opd2404-full-cpu-ram.json")["ram"]
    expected_outside = stock["outside_eligible_bytes"]
    power = ROOT / "evidence/charger-opd2404.json"
    if power.exists():
        handoff = read(power)["late_firmware_handoff"]
        if read(folder / "device/result.json")["image_sha256"] == handoff["firmware_sha256"]:
            expected_outside = read(ROOT / handoff["xnu"])["ram_latest"]["outside_eligible_bytes"]
    return (memory["page_bytes"] == stock["page_bytes"] and memory["outside_refused_pages"] == 0
            and memory["outside_eligible_bytes"] == memory["outside_adopted_pages"] * memory["page_bytes"] == expected_outside
            and memory["actual_bytes"] == memory["max_bytes"] == stock["primary_bytes"] + expected_outside)


def qualify_pair(name, resident):
    bounded, daily = BASE / name, BASE / resident
    trace = read(bounded / "xnu/boot-trace.json")
    result = comp.run.decision(BASE / "gpu-cp-switch", bounded)
    qualify(result, bounded)
    frame = result["candidate"]
    if not (frame["qualified"] and result["guest_ipv4_before_and_after"] and
            result["association_during_animation"]["verified"]):
        return {"qualified": False, "reason": frame.get("reason", "Wi-Fi interval incomplete")}
    memory = trace["ram_latest"]
    if not complete_board_memory(bounded, trace):
        return {"qualified": False, "reason": "Usable RAM differs"}
    measured = read(bounded / "payload-build.json")
    normal = read(daily / "payload-build.json")
    verification = read(daily / "host-verification.json")
    paired_fields = ("payload_kernel_sha256", "trust_cache_sha256")
    if (not verification["normal_resident_addon"] or
            any(measured["payload"][key] != normal["payload"][key] for key in paired_fields) or
            normal["payload"]["payload_sha256"] != verification["boot_sha256"] or
            read(Path(measured["metal_runtime"]))["plugin_metadata"] != read(Path(normal["metal_runtime"]))["plugin_metadata"]):
        raise ValueError(f"Daily image differs from the physically qualified driver in {name}")
    return dict(qualified=True, daily=resident, full=frame["full"], best30=frame["best30"],
                ipv4_gateway_before_and_after=True, association=result["association_during_animation"],
                kernel_sha256=trace["kernel_sha256"], usable_memory_bytes=memory["actual_bytes"],
                cpu_count=trace["cpu_latest"]["user_online"], page_bytes=memory["page_bytes"],
                token=trace["token"], connected_120_fps=all(
                    frame[key]["latched"] + 1 >= .12 * frame[key]["ms"] for key in ("full", "best30")))


def select():
    candidates = {}
    for name, resident in PAIRS:
        try:
            candidates[name] = qualify_pair(name, resident)
        except (FileNotFoundError, KeyError, IndexError, StopIteration) as exc:
            candidates[name] = dict(qualified=False, reason=f"Incomplete observation: {exc}")
    available = [v for v in candidates.values() if v["qualified"]]
    if not available:
        raise ValueError("No complete connected desktop observation")
    best = max(available, key=lambda v: (v["full"]["fps"], v["best30"]["fps"]))
    daily = BASE / best["daily"]
    if sha(daily / "boot.fat") != read(daily / "host-verification.json")["boot_sha256"]:
        raise ValueError("Selected resident payload changed")
    return {"selected": daily.name, "candidates": candidates}


if __name__ == "__main__":
    import json
    print(json.dumps(select(), indent=2))
