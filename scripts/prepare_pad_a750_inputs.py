#!/usr/bin/env python3
"""Record the OPD2404 A750 resources and original firmware layout from saved inputs."""
import json
from pathlib import Path
import re
import struct

from prepare_pad_touch_inputs import cells, digest, strings, tree


ROOT = Path(__file__).resolve().parents[1]
INPUTS = ROOT / "out/gpu-a750-inputs"
CATALOG_REVISION = "0a4a245d2786bf25a9683cfc3839d6ee5b8562e4"
CATALOG = INPUTS / f"oneplus-{CATALOG_REVISION[:8]}" / "adreno-gpulist.h"
ANDROID_GPU_OPPS = ROOT / "out/first-device-boot/opd2404-wifi-display-performance/android-gpu-opps.txt"


def select(nodes, compatible):
    compatible = compatible.encode()
    matches = [path for path, props in nodes.items()
               if compatible in props.get("compatible", b"").split(b"\0")
               and props.get("status", b"okay\0") in (b"ok\0", b"okay\0")]
    if len(matches) != 1:
        raise ValueError(f"Require one enabled {compatible.decode()} node")
    return matches[0]


def packed_integer(words):
    value = 0
    for word in words:
        value = (value << 32) | word
    return value


def describe_region(nodes, path):
    props = nodes[path]
    parent = nodes[path.rsplit("/", 1)[0] or "/"]
    address_cells, = cells(parent["#address-cells"])
    size_cells, = cells(parent["#size-cells"])
    stride = address_cells + size_cells
    words = cells(props["reg"])
    if not stride or len(words) % stride:
        raise ValueError(f"Invalid register geometry at {path}")
    regions = [{"base": packed_integer(words[i:i + address_cells]),
                "bytes": packed_integer(words[i + address_cells:i + stride])}
               for i in range(0, len(words), stride)]
    if "reg-names" in props:
        for region, name in zip(regions, strings(props["reg-names"]), strict=True):
            region["name"] = name
    return {"path": path, "regions": regions,
            "interrupts": cells(props["interrupts"]) if "interrupts" in props else [],
            "interrupt_names": strings(props["interrupt-names"]) if "interrupt-names" in props else []}


def describe_clocks(nodes, phandles, path):
    props = nodes[path]
    words = cells(props["clocks"])
    offset = 0
    clocks = []
    for name in strings(props["clock-names"]):
        provider = phandles[words[offset]]
        count, = cells(nodes[provider]["#clock-cells"])
        start = offset + 1
        offset = start + count
        clocks.append({"name": name, "provider": provider, "specifier": words[start:offset]})
    if offset != len(words):
        raise ValueError(f"Clock names and specifiers differ at {path}")
    return clocks


def parse_gmu_firmware(blob):
    blocks = []
    offset = 0
    while offset < len(blob):
        if len(blob) - offset < 16:
            raise ValueError("Truncated gen7 GMU block header")
        address, size, kind, value = struct.unpack_from("<4I", blob, offset)
        payload = offset + 16
        end = payload + size
        if end > len(blob) or size % 4 or address + size > 1 << 32:
            raise ValueError(f"Invalid gen7 GMU block at {offset:#x}")
        entry = {"file_offset": offset, "gmu_address": address, "bytes": size,
                 "type": kind, "value": value}
        if size:
            entry["payload_sha256"] = digest(blob[payload:end])
        blocks.append(entry)
        offset = end
    return blocks


def parse_zap_firmware(blob, reservation):
    if len(blob) < 52 or blob[:7] != b"\x7fELF\x01\x01\x01":
        raise ValueError("Original ZAP firmware needs a little-endian ELF32 header")
    phoff, = struct.unpack_from("<I", blob, 28)
    entry_size, count = struct.unpack_from("<HH", blob, 42)
    if entry_size != 32 or not 2 <= count <= 16 or phoff + entry_size * count > len(blob):
        raise ValueError("Original ZAP firmware has invalid program headers")
    headers = [struct.unpack_from("<8I", blob, phoff + i * entry_size) for i in range(count)]
    def is_hash(ph):
        return (ph[6] >> 24) & 7 == 2

    hash_segment, = (ph for ph in headers[1:] if is_hash(ph))
    load, = (ph for ph in headers if ph[0] == 1 and not is_hash(ph) and ph[5])
    metadata_bytes = headers[0][4] + hash_segment[4]
    load_bytes = (load[3] + load[5] + 4095) & ~4095
    if (headers[0][0] == 1 or headers[0][1] != 0 or headers[0][4] < phoff + entry_size * count or
            not 0 < metadata_bytes <= 16384 or
            hash_segment[1] + hash_segment[4] > len(blob) or headers[0][4] > len(blob) or
            load[1] + load[4] > len(blob) or load[4] > load[5] or not (load[6] & (1 << 27)) or
            load_bytes - load[3] > reservation["bytes"] or load[3] & 4095):
        raise ValueError("Original ZAP metadata and load segment exceed the board allocation")
    return {"metadata": {"header_bytes": headers[0][4], "hash_offset": hash_segment[1],
                         "hash_bytes": hash_segment[4], "bytes": metadata_bytes},
            "load": {"firmware_offset": load[1], "segment_address": load[3], "file_bytes": load[4],
                     "memory_bytes": load[5], "relocated_bytes": load_bytes - load[3]},
            "physical_base": reservation["base"], "physical_bytes": reservation["bytes"]}


def gpu_operating_points(table):
    return [dict(hz=hz, arc_level=level, ddr_index=ddr, acd=acd) for hz, level, ddr, acd in sorted(table)]


def match_android_gpu_levels(tables, observation, expected_digest):
    if observation is None or not observation.exists():
        return None
    raw = observation.read_bytes()
    # Recorded from KGSL and devfreq on the bound OPD2404 running Android.
    if digest(raw) != expected_digest:
        raise ValueError("Review the changed bound-tablet GPU frequency capture")
    frequencies, kgsl_max, devfreq_max, count = raw.decode().splitlines()
    active = [int(hz) for hz in frequencies.split()]
    if (len(active) != int(count) or active != sorted(set(active), reverse=True)
            or active[0] != int(kgsl_max) or active[0] != int(devfreq_max)):
        raise ValueError("The stock Android GPU frequency observations disagree")
    matches = {name: table for name, table in tables.items()
               if sorted((opp[0] for opp in table), reverse=True) == active}
    if not matches or len(set(matches.values())) != 1:
        raise ValueError("The active Android frequencies do not identify one electrical GPU profile")
    return dict(source=observation.relative_to(ROOT).as_posix(), sha256=digest(raw), bins=sorted(matches),
                points=gpu_operating_points(next(iter(matches.values()))))


def main():
    serial = json.loads((ROOT / "device.json").read_text())["adb_serial"]
    if serial == "!!!!!!!!":
        layout = json.loads((ROOT / "evidence/caihong-12g-layout.json").read_text())
        local = ROOT / "out/caihong-12g"
        firmware = json.loads((local / "gpu-firmware.json").read_text())
        if any((r["model"], r["serial"]) != ("OPD2404", serial) for r in (layout, firmware)):
            raise ValueError("GPU or FDT capture belongs to another tablet")
        original = dict(file="private/caihong-12g/stock-fdt.dtb", bytes=1131291, sha256=layout["fdt_sha256"])
        stock_digests = {name: record["sha256"] for name, record in firmware["assets"].items()}
        output = local / "a750-platform-inputs.json"
        observation = None
        observation_hash = None
    elif serial == "????????":
        capture = json.loads((ROOT / "evidence/root-access.json").read_text())
        if (capture["device"], capture["adb_serial"]) != ("OPD2404", serial):
            raise ValueError("FDT capture belongs to another tablet")
        original = capture["captures"]["stock-fdt"]
        stock_digests = {}
        for line in (INPUTS / "stock-sha256.txt").read_text().splitlines():
            checksum, device_path = line.split()
            stock_digests[Path(device_path).name] = checksum
        output = ROOT / "evidence/a750-platform-inputs.json"
        observation = ANDROID_GPU_OPPS
        observation_hash = "8cec928fc8ce51c9802d85e2ded0fb4dc5b13ba8eed24e4679a9c9b28bb4446d"
    else:
        raise ValueError("No GPU input profile for the bound serial")
    fdt = (ROOT / original["file"]).read_bytes()
    if len(fdt) != original["bytes"] or digest(fdt) != original["sha256"]:
        raise ValueError("Stock FDT differs from the bound capture")
    nodes = tree(fdt)
    gpu = select(nodes, "qcom,adreno-gpu-gen7-9-1")
    gmu = select(nodes, "qcom,gen7-gmu")
    smmu = select(nodes, "qcom,adreno-smmu")
    gpucc = select(nodes, "qcom,pineapple-gpucc")
    gcc = select(nodes, "qcom,pineapple-gcc")
    chip_id, = cells(nodes[gpu]["qcom,chipid"])
    gpu_model, = strings(nodes[gpu]["qcom,gpu-model"])
    if (chip_id, gpu_model) != (0x43051401, "Adreno750v2"):
        raise ValueError("The stock GPU is not the selected A750 revision")

    phandle, = cells(nodes[smmu]["phandle"])
    contexts = [path for path, props in nodes.items()
                if props.get("compatible") == b"qcom,smmu-kgsl-cb\0"]
    streams = {}
    for path in [*contexts, gmu]:
        provider, stream, mask = cells(nodes[path]["iommus"])
        if provider != phandle:
            raise ValueError(f"Unexpected SMMU phandle at {path}")
        streams[path] = {"stream_id": stream, "mask": mask}

    phandles = {cells(props["phandle"])[0]: path for path, props in nodes.items()
                if "phandle" in props}
    zap_id, = cells(nodes[f"{gpu}/zap-shader"]["memory-region"])
    zap = phandles[zap_id]
    if not zap.startswith("/reserved-memory/") or "no-map" not in nodes[zap]:
        raise ValueError("Require a single stock ZAP memory reservation")
    cx_id, = cells(nodes[gmu]["vddcx-supply"])
    gx_id, = cells(nodes[gmu]["vdd-supply"])
    cx, gx = phandles[cx_id], phandles[gx_id]
    cx_status_id, = cells(nodes[cx]["hw-ctrl-addr"])
    parent_id, = cells(nodes[cx]["parent-supply"])
    cx_parent = phandles[parent_id]
    arc = cx_parent.rsplit("/", 1)[0]
    drv = arc.rsplit("/", 1)[0]
    rsc = drv.rsplit("/", 1)[0]
    drv_id, = cells(nodes[drv]["qcom,drv-id"])
    rsc_resource = describe_region(nodes, rsc)["regions"][drv_id]
    cmd_db = select(nodes, "qcom,cmd-db")
    gmu_freq = cells(nodes[gmu]["qcom,gmu-freq-table"])
    gmu_levels = [{"hz": frequency, "arc_level": level}
                  for frequency, level in zip(gmu_freq[::2], gmu_freq[1::2], strict=True)]
    gpu_ddr = cells(nodes[gpu]["qcom,bus-table-ddr"])
    power_bins = f"{gpu}/qcom,gpu-pwrlevel-bins/"
    boot_levels = []
    power_tables = {}
    for path, props in nodes.items():
        if not path.startswith(power_bins) or "/" in path[len(power_bins):]:
            continue
        initial, = cells(props["qcom,initial-pwrlevel"])
        table = [entry for name, entry in nodes.items()
                 if name.rpartition("/")[0] == path and "qcom,gpu-freq" in entry]
        power_tables[path[len(power_bins):]] = frozenset(tuple(cells(entry[key])[0] for key in
                                   ("qcom,gpu-freq", "qcom,level", "qcom,bus-freq")) +
                             (cells(entry["qcom,acd-level"])[0] if "qcom,acd-level" in entry else None,)
                             for entry in table)
        levels = [entry for entry in table if cells(entry["reg"]) == [initial]]
        if len(levels) != 1:
            raise ValueError(f"Could not identify the stock initial GPU level at {path}")
        freq, = cells(levels[0]["qcom,gpu-freq"])
        level, = cells(levels[0]["qcom,level"])
        bus_index, = cells(levels[0]["qcom,bus-freq"])
        boot_levels.append({"bin": path[len(power_bins):], "index": initial,
                            "hz": freq, "arc_level": level, "ddr_index": bus_index})
    if not boot_levels or len({(item["hz"], item["arc_level"], item["ddr_index"]) for item in boot_levels}) != 1:
        raise ValueError("The captured GPU bins do not agree on their initial performance level")
    common_opps = gpu_operating_points(frozenset.intersection(*power_tables.values()))
    active_opps = match_android_gpu_levels(power_tables, observation, observation_hash)
    gpu_thermal = []
    for index in range(8):
        zone = f"/soc/thermal-zones/gpuss-{index}"
        phandle, sensor = cells(nodes[zone]["thermal-sensors"])
        controller = phandles[phandle]
        trip, = cells(nodes[zone + "/trips/tj_cfg"]["temperature"])
        hysteresis, = cells(nodes[zone + "/trips/tj_cfg"]["hysteresis"])
        gpu_thermal.append(dict(zone=zone, controller=controller, registers=describe_region(nodes, controller)["regions"],
                                sensor=sensor, trip_millicelsius=trip, hysteresis_millicelsius=hysteresis))
    smmu_actlr = cells(nodes[smmu]["qcom,actlr"])
    global_irq_count, = cells(nodes[smmu]["#global-interrupts"])
    if smmu_actlr != [0, 0x3ff, 0x32b] or global_irq_count != 1:
        raise ValueError("The tablet's GPU SMMU context policy differs")

    catalog = CATALOG.read_bytes()
    if digest(catalog) != "08293f60e0be8b3a16ec0b800588d700f54b34d2e9e32e64aac115f05548c8f3":
        raise ValueError("Source catalog differs from the pinned OnePlus revision")
    profile = re.search(rb"adreno_gpu_core_gen7_9_1 = \{(.*?)\n\};", catalog, re.DOTALL)
    if not profile or b'qcom,adreno-gpu-gen7-9-1' not in profile[1]:
        raise ValueError("Original OEM module catalog lacks this board's GPU revision")
    fields = dict(re.findall(rb'\.(aqefw_name|sqefw_name|gmufw_name|zap_name) = "([^\"]+)"', profile[1]))
    if len(fields) != 4:
        raise ValueError("Incomplete stock firmware catalog record")
    hub = re.search(rb"\.gmu_hub_clk_freq = (\d+),", profile[1])
    if not hub:
        raise ValueError("Original OEM GPU catalog lacks the selected HUB frequency")
    gpucc_supplies = {}
    for prop in ("vdd_cx-supply", "vdd_mx-supply", "vdd_mxc-supply"):
        source, = cells(nodes[gpucc][prop])
        regulator = phandles[source]
        resource, = strings(nodes[regulator.rsplit("/", 1)[0]]["qcom,resource-name"])
        proxy, = cells(nodes[regulator]["qcom,init-voltage-level"])
        gpucc_supplies[prop] = {"regulator": regulator, "arc_resource": resource, "proxy_level": proxy}
    assets = {}
    for name in [*fields.values(), b"msm_kgsl.ko"]:
        path = INPUTS / name.decode()
        blob = path.read_bytes()
        checksum = digest(blob)
        if len(blob) < 16 or stock_digests.get(path.name) != checksum:
            raise ValueError(f"Original input differs from the tablet readback for {path.name}")
        assets[path.name] = {"path": path.relative_to(ROOT).as_posix(), "bytes": len(blob), "sha256": checksum}

    scheduler = re.search(rb"\.gpudev = &(\w+)\.base", profile[1])
    if not scheduler:
        raise ValueError("Original GPU scheduling implementation is absent")
    zap_reservation, = describe_region(nodes, zap)["regions"]
    record = dict(serial=serial, model=gpu_model, chip_id=hex(chip_id),
                  stock_fdt=original, vendor_revision=CATALOG_REVISION, vendor_catalog_sha256=digest(catalog),
                  vendor_scheduler=scheduler[1].decode(),
                  resources={key: describe_region(nodes, path) for key, path in
                             dict(gpu=gpu, gmu=gmu, smmu=smmu, gpucc=gpucc, gcc=gcc, zap=zap,
                                  cx_gdsc=cx, cx_hardware=phandles[cx_status_id], gx_gdsc=gx, command_db=cmd_db).items()},
                  cx_parent={"regulator": cx_parent, "arc_resource": strings(nodes[arc]["qcom,resource-name"])[0],
                             "rsc": rsc_resource, "drv_id": drv_id,
                             "tcs_offset": cells(nodes[drv]["qcom,tcs-offset"])[0],
                             "tcs_config": cells(nodes[f"{drv}/channel@0"]["qcom,tcs-config"]),
                             "proxy_level": cells(nodes[cx_parent]["qcom,init-voltage-level"])[0]},
                  clocks={key: describe_clocks(nodes, phandles, path)
                          for key, path in dict(gmu=gmu, smmu=smmu, gpucc=gpucc).items()},
                  gpucc_supplies=gpucc_supplies, gmu_levels=gmu_levels, hub_clock_hz=int(hub[1]),
                  gpu_boot_levels=boot_levels, gpu_common_opps=common_opps,
                  gpu_android_opps=active_opps, gpu_thermal_zones=gpu_thermal,
                  gpu_ddr_kbps=gpu_ddr,
                  smmu_context_policy={"stream_id": smmu_actlr[0], "stream_mask": smmu_actlr[1],
                                       "actlr": smmu_actlr[2], "global_irq_count": global_irq_count,
                                       "dma_coherent": "dma-coherent" in nodes[smmu]},
                  streams=streams, assets=assets,
                  gmu_blocks=parse_gmu_firmware((INPUTS / fields[b"gmufw_name"].decode()).read_bytes()),
                  zap_layout=parse_zap_firmware((INPUTS / fields[b"zap_name"].decode()).read_bytes(), zap_reservation),
                  hardware_probe_performed=False, xnu_driver_qualified=False, metal_qualified=False)
    output.write_text(json.dumps(record, indent=2) + "\n")
    print(f"Recorded {gpu_model} {chip_id:#x} and {len(record['gmu_blocks'])} GMU blocks in {output}")


if __name__ == "__main__":
    main()
