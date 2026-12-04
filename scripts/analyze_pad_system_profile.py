#!/usr/bin/env python3
"""Summarize a bounded OPD2404 desktop profile with its matching kernel trace."""
import argparse
import collections
import json
from pathlib import Path
import re


def summarize(folder):
    log = (folder / "system-profile.log").read_text()
    trace = json.loads((folder / "xnu/boot-trace.json").read_bytes())
    if log.splitlines()[0] != "BOOT " + trace["token"]:
        raise ValueError("The process log and physical kernel trace belong to different boots")
    rows = []
    previous = {}
    for stamp, sample in re.findall(r"^SAMPLE (\d+)\n(.*?)^END$", log, re.M | re.S):
        now, delta = {}, collections.Counter()
        for pid, times, name in re.findall(r"^\s*(\d+)\s+((?:\d+:)+\d+\.\d+)\s+([^\n]+)$", sample, re.M):
            name = name.strip()
            secs = 0
            for part in times.split(":"):
                secs = 60 * secs + float(part)
            key = (pid, name)
            now[key] = secs
            if key in previous and secs >= previous[key]:
                delta[name] += secs - previous[key]
        header = re.search(r"^[ \t]*KB/t\s+tps\s+MB/s[^\n]*", sample, re.M)
        readings = []
        if header:
            columns = len(header[0].split())
            for line in sample[header.end():].splitlines():
                fields = line.split()
                if len(fields) == columns and all(re.fullmatch(r"[0-9]+(?:\.[0-9]+)?", v) for v in fields):
                    readings.append(fields)
                if len(readings) == 2: break
        if len(readings) != 2:
            raise ValueError("Missing second iostat interval")
        values = readings[1]
        free = int(re.search(r"^Pages free:\s+(\d+)\.$", sample, re.M)[1])
        swap = re.search(r"^vm.swapusage:.*?used = ([0-9.]+[A-Z])", sample, re.M)
        vm = {name: int(value) for name, value in re.findall(r"^([A-Za-z -]+):\s+(\d+)\.$", sample, re.M)}
        row = dict(wired_pages=vm.get("Pages wired down"), compressed_pages=vm.get("Pages occupied by compressor"),
                   pages_out=vm.get("Pageouts"), unix_time=int(stamp), process_count=len(now), free_pages=free, swap_used=swap[1] if swap else None,
                   disk0_tps=int(values[1]), disk0_mib_s=float(values[2]), cpu_user_system_idle_pct=list(map(int, values[-6:-3])),
                   load1=float(values[-3]), blth_present="BLTH present" in sample)
        if rows:
            row["wall_interval_seconds"] = int(stamp) - rows[-1]["unix_time"]
            row["largest_process_cpu_deltas_seconds"] = {k: round(v, 2) for k, v in delta.most_common(6)}
            power = {k for k in now if k[1] == "PerfPowerService"}
            if power and power == {k for k in previous if k[1] == "PerfPowerService"}:
                row["perf_power_cpu_seconds"] = round(delta["PerfPowerService"], 2)
        rows.append(row)
        previous = now
    if len(rows) < 2:
        raise ValueError("Incomplete system profile")
    hci = re.search(r"^HCI version reply hci=(\d+) manufacturer=(\d+)$", log, re.M)
    scan = re.search(r"^LE passive scan reports=(\d+) stopped=([01])$", log, re.M)
    profiler = re.search(r"^System Profiler Bluetooth controller=([01]) state=(On|Off|unknown)$", log, re.M)
    framework = re.search(r"^Bluetooth framework power (absent|[01])$", log, re.M)
    keys = re.search(r"^SMC finite keys=(true|false) end=(-?\d+)$", log, re.M)
    gauge = {k: int(v) for k, v in re.findall(r"^SMC (#KEY|B0AV|CHCE) value=(\d+)$", log, re.M)}
    bluetooth = dict(
        hci_version=int(hci[1]) if hci else None, manufacturer=int(hci[2]) if hci else None,
        passive_advertising_events=int(scan[1]) if scan else None,
        passive_scan_stopped=bool(int(scan[2])) if scan else None,
        profiler_controller=bool(int(profiler[1])) if profiler else None,
        profiler_state=profiler[2] if profiler else None, framework_power=framework[1] if framework else None,
        chipset_match_error="Couldn't find a platform / chipset / firmware combination" in log)
    address = re.search(r"^HCI local address sha256=([0-9a-f]{64})$", log, re.M)
    if address:
        bluetooth["controller_address_sha256"] = address[1]
    for label in ("identity", "connectable"):
        match = re.search(rf"^LE wired cover {label}=([01])$", log, re.M)
        if match:
            bluetooth.setdefault("cover_link", {})[label] = bool(int(match[1]))
    for peer, service in (("host", "gap_service"), ("cover", "hid_service")):
        link = re.search(rf"^LE {peer} link connected=([01]) {service}=([01]) disconnected=([01])$", log, re.M)
        if link:
            bluetooth.setdefault(peer + "_link", {}).update(zip(("connected", service, "disconnected"),
                      (bool(int(value)) for value in link.groups())))
        for label, field in (("create status", "create_status"), ("complete status", "complete_status"),
                             ("ATT error", "att_error")):
            match = re.search(rf"^LE {peer} {label}=(\d+)$", log, re.M)
            if match:
                bluetooth.setdefault(peer + "_link", {})[field] = int(match[1])
    for label, field in (("user agent bootstrap", "user_agent_bootstrap"),
                         ("preference before", "user_power_before"), ("preference after", "user_power_after")):
        match = re.search(r"^Bluetooth " + label + r"=(\d+)$", log, re.M)
        if match:
            bluetooth[field] = int(match[1])
    if "Bluetooth power call started" in log:
        bluetooth["power_call_returned"] = "Bluetooth power call returned" in log
    for label, values, field in (("late system power", "On|Off", "late_profiler_state"),
                                 ("system transport", "UART|USB|PCIe", "profiler_transport"),
                                 ("serial owner", "bluetoothd|BlueTool", "native_serial_owner")):
        match = re.search(r"^Bluetooth " + label + r"=(" + values + r")$", log, re.M)
        if match:
            bluetooth[field] = match[1]
    cpus = trace.get("cpu_latest")
    scheduler = re.search(r"^kern\.sched:\s*([A-Za-z0-9_-]+)$", log, re.M)
    if cpus and scheduler:
        cpus = dict(cpus, scheduler=scheduler[1])
    return dict(token=trace["token"], kernel_sha256=trace["kernel_sha256"],
                cpus=cpus, memory=trace.get("ram_latest"), panic=trace.get("panic"),
                bluetooth_userspace=bluetooth, smc=dict(readings=gauge,
                ordered_keys=(keys[1] == "true") if keys else None, end_status=int(keys[2]) if keys else None),
                rtc_first=next(iter(trace.get("rtc", [])), None), bluetooth_last=(trace.get("bluetooth") or [None])[-1],
                storage_last=(trace.get("storage-wait") or [None])[-1], samples=rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    args = parser.parse_args()
    print(json.dumps(summarize(args.folder), indent=2))
