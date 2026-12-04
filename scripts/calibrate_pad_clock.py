#!/usr/bin/env python3
"""Calibrate this tablet's PMK8550 seconds counter against its stock Android clock."""
import collections
import hashlib
import json
from pathlib import Path
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]


def main():
    device = json.loads((ROOT / "device.json").read_text())
    adb = ["adb", "-s", device["adb_serial"], "shell"]
    if subprocess.check_output([*adb, "getprop ro.product.model"], text=True).strip() != device["label"]:
        raise SystemExit("The connected model differs from device.json")
    samples = []
    for _ in range(16):
        start = time.time()
        output = subprocess.check_output([*adb, "su -c 'date -u +%s; cat /sys/class/rtc/rtc0/since_epoch; date -u +%s'"], text=True)
        finish = time.time()
        before, counter, after = map(int, output.split())
        if before == after and start - 2 <= before <= finish + 2 and counter > 0:
            samples.append((before, counter))
        time.sleep(0.12)
    offsets = collections.Counter(utc - counter for utc, counter in samples)
    if not offsets or max(offsets.values()) < 6 or max(offsets) - min(offsets) > 1 or len({r for _, r in samples}) < 2:
        raise SystemExit("No consistent clock calibration")
    offset = offsets.most_common(1)[0][0]
    utc, counter = next((utc, raw) for utc, raw in reversed(samples) if utc - raw == offset)
    report = dict(model=device["label"], serial=device["adb_serial"], rtc="PMK8550 rtc@6100", epoch_offset=offset,
                  reference_counter=counter, reference_unix_time=utc, samples=len(samples),
                  matching_samples=offsets[offset], stock_fdt_sha256=hashlib.sha256((ROOT / "out/root-diagnosis/stock-fdt.bin").read_bytes()).hexdigest())
    path = ROOT / "evidence/opd2404-clock-calibration.json"
    path.with_suffix(".tmp").write_text(json.dumps(report, indent=2) + "\n")
    path.with_suffix(".tmp").replace(path)


if __name__ == "__main__":
    main()
