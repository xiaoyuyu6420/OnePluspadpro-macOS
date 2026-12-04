#!/usr/bin/env python3
"""Resolve the OPD2404 CNSS supplies and PCIe0 PHY sequence from its stock FDT."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess

from pad_12g_memory import LIVE_FDT


ROOT = Path(__file__).resolve().parents[1]
FDT = LIVE_FDT
RADIO = "/soc/qcom,cnss-kiwi@b0000000"
PCIE = "/soc/qcom,pcie@1c00000"
RSC = "/soc/rsc@17a00000/drv@2"


def prop(node, name, kind="u"):
    value = subprocess.check_output(["fdtget", "-t", kind, FDT, node, name], text=True).split()
    return [int(v) for v in value] if kind == "u" else value


def children(node):
    return subprocess.check_output(["fdtget", "-l", FDT, node], text=True).split()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--output", type=Path, default=ROOT / "out/wifi-wcn7850")
    out = ap.parse_args().output
    if prop(RADIO, "supported-ids") != [0x1107] or prop(RADIO, "qcom,wlan-rc-num") != [0]:
        raise ValueError("Expected the WCN7850 on OPD2404 PCIe0")
    supplies = ["vdd-wlan-io", "vdd-wlan-io12", "vdd-wlan", "vdd-wlan-aon",
                "vdd-wlan-dig", "vdd-wlan-rfa1", "vdd-wlan-rfa2"]
    labels = {tuple(prop(RADIO, s + "-supply")): s for s in supplies}
    regulators = {}
    for parent in children(RSC):
        if not parent.startswith("rpmh-regulator-"):
            continue
        path = RSC + "/" + parent
        for child in children(path):
            node = path + "/" + child
            if "phandle" not in subprocess.check_output(["fdtget", "-p", FDT, node], text=True).split():
                continue
            handle = tuple(prop(node, "phandle"))
            if handle in labels:
                supply = labels[handle]
                name, = prop(path, "qcom,resource-name", "s")
                low, high, *_ = prop(RADIO, "qcom," + supply + "-config")
                if not re.fullmatch("[a-z0-9]{1,8}", name) or low != high or low % 1000 or not 0 < low <= 2000000:
                    raise ValueError(f"Invalid CNSS supply {supply}")
                regulators[supply] = dict(resource=name, millivolts=low // 1000)
    pins = {name: prop(node, name)[-2] for node, name in [(RADIO, "wlan-en-gpio"), (RADIO, "qcom,bt-en-gpio"),
            (RADIO, "qcom,sw-ctrl-gpio"), (RADIO, "qcom,wlan-sw-ctrl-gpio"), (PCIE, "perst-gpio"), (PCIE, "wake-gpio")]}
    pins["clkreq"] = prop(PCIE, "qcom,pcie-clkreq-gpio")[0]
    raw = prop(PCIE, "qcom,phy-sequence")
    if len(raw) % 3 or len(regulators) != len(supplies):
        raise ValueError("Incomplete radio resources")
    sequence = [raw[i:i + 3] for i in range(0, len(raw), 3)]
    if any(a % 4 or a >= 0x2000 or wait > 1000 for a, v, wait in sequence):
        raise ValueError("Invalid stock PCIe0 PHY program")
    out.mkdir(parents=True, exist_ok=True)
    profile = dict(fdt_sha256=hashlib.sha256(FDT.read_bytes()).hexdigest(), pci_id="17cb:1107",
                   supplies=[dict(supply=s, **regulators[s]) for s in supplies], pins=pins, phy_sequence=sequence)
    (out / "board-inputs.json").write_text(json.dumps(profile, indent=2) + "\n")
    lines = ["// Generated from the bound OPD2404 stock FDT.", "static constexpr PadWifiRail padWifiRails[] = {"]
    lines += ['    {"%s", %d},' % (regulators[s]["resource"], regulators[s]["millivolts"]) for s in supplies]
    lines += ["};", "static constexpr PadWifiPhyWord padWifiPhySequence[] = {"]
    lines += ["    {0x%x, 0x%x, %d}," % tuple(step) for step in sequence]
    lines += ["};"]
    header = out / "PadWifiProfile.inc"
    body = "\n".join(lines) + "\n"
    if not header.exists() or header.read_text() != body:
        header.write_text(body)


if __name__ == "__main__":
    main()
