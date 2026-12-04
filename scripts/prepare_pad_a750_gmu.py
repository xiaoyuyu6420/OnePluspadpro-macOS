#!/usr/bin/env python3
"""Generate the OPD2404 inputs for UniXNU's shared A7xx GMU loader."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parents[1]
INPUT = ROOT / "out/gpu-a750-inputs"
SOURCES = {
    "linux-v7.0/a6xx.xml": "9a69fa69b00af4ded7172e69266b89e5f5b5845f924a1794723534353f53a899",
    "linux-v7.0/a6xx_gmu.xml": "725d1b5ac8b5189f602e6ac60505993083aca88d48460944ab669cd5b3f33e66",
    "linux-v7.0/a6xx_gmu.c": "40c30298d88bf413849225fbe2c9e6a06f5e93e284eb05d5924adf4e9301151a",
    "linux-v7.0-adreno-catalog.c": "3f7d10139a5e53e082c40b60828162f1971f0d491b02aecc9c09f60f69083d91",
    "oneplus-0a4a245d/adreno_hfi.h": "03fe8212d1a75148999f67df2044133a047501e91a234d0c1176d264428f713c",
    "oneplus-0a4a245d/adreno_gen7_hfi.c": "74997233ed73dd0a09740e1c8b76f17a65302af729d774a845cd00e3e222832a",
    "oneplus-0a4a245d/adreno_gen7_gmu.c": "776f894dc59a95b485ff7538755be274e8cd944bbfa29931e026f58c43cb0851",
    "oneplus-0a4a245d/kgsl_gmu_core.c": "95dd53181960f3553a96adc1428cadd8fdec73982c772f5e46a42c2e6ca2d1fb",
}
XML = {"r": "http://nouveau.freedesktop.org/"}


def write_vote_inputs(out, board, profile):
    """Generate the GMU voltage and bus votes for the tablet's stock GPU levels."""
    gpu = board["gpu_boot_levels"]
    bandwidths = board["gpu_ddr_kbps"]
    gmu = board["gmu_levels"]
    boot, = {(point["hz"], point["arc_level"], point["ddr_index"]) for point in gpu}
    hz, level, bandwidth = boot
    if not 0 < bandwidth < len(bandwidths) <= 16 or bandwidths[0] != 0 or len(gmu) != 2:
        raise ValueError("Unsupported OPD2404 startup OPP layout")
    active = board.get("gpu_android_opps")
    points = active["points"] if active else board["gpu_common_opps"]
    if ([p["hz"] for p in points[:4]] != [hz, 310_000_000, 366_000_000, 422_000_000] or
            not 4 < len(points) < 16 or any(not 0 < p["ddr_index"] < len(bandwidths) for p in points)):
        raise ValueError("Unexpected stock A750 operating points")
    gpu_opps = [(0, 0, 0)] + [(entry["hz"], entry["arc_level"], bandwidths[entry["ddr_index"]])
                              for entry in points]
    zones = board["gpu_thermal_zones"]
    policy = {(z["controller"], z["registers"][0]["base"], z["trip_millicelsius"], z["hysteresis_millicelsius"])
              for z in zones}
    (_, thermal_base, trip, hysteresis), = policy
    if [z["sensor"] for z in zones] != list(range(1, 9)):
        raise ValueError("Unexpected A750 thermal sensors")
    (out / "PadA750DcvsSource.h").write_text(
        f"static constexpr uint64_t padGpuThermalBase = {thermal_base:#x};\n"
        f"static constexpr int padGpuTrip = {trip // 100}, padGpuHysteresis = {hysteresis // 100};\n"
        "static constexpr unsigned padGpuMHz[] = {0, " +
        ", ".join(str(entry["hz"] // 1_000_000) for entry in points) + "};\n" +
        "static constexpr unsigned padGpuDdrKbps[] = {" + ", ".join(map(str, bandwidths)) + "};\n")

    gmu_opps = [(0, 0, 0)] + [(point["hz"], point["arc_level"], 0) for point in gmu]
    bcm_entries = re.findall(r'\{\s*\.name = "([A-Z0-9]+)",([^{}]+)\}', profile)
    if [name for name, _ in bcm_entries] != ["SH0", "MC0", "ACV"]:
        raise ValueError("The A750 BCM sequence differs")
    policies = []
    for name, entry in bcm_entries:
        if name == "ACV":
            fixed = re.fullmatch(r"\s*\.fixed = true,\s*\.perfmode = BIT\((\d+)\),\s*\.perfmode_bw = (\d+),\s*", entry)
            if not fixed or int(fixed[1]) >= 14:
                raise ValueError("The A750 fixed BCM policy differs")
            policies.append((0, 1, 1 << int(fixed[1]), int(fixed[2])))
        else:
            width = re.fullmatch(r"\s*\.buswidth = (\d+)\s*", entry)
            if not width or not int(width[1]):
                raise ValueError(f"No valid A750 bus width for {name}")
            policies.append((int(width[1]), 0, 0, 0))
    vote_header = out / "ShengGmuVotesSource.h"
    lines = ["#include <stdint.h>", f"#define SHENG_GMU_VOTES_CHIP_ID {board['chip_id']}u",
             "typedef struct { uint64_t hz; uint32_t level, kbps, acd_present, acd; } ShengGmuOpp;"]
    for kind, entries in (("gpu", gpu_opps), ("gmu", gmu_opps)):
        lines.extend([f"#define SHENG_{kind.upper()}_OPPS {len(entries)}u",
                      f"static const ShengGmuOpp sheng_{kind}_opps[] = {{"])
        lines.extend(f"    {{{hz}, {level}, {kbps}, 0, 0}}," for hz, level, kbps in entries)
        lines.append("};")
    lines += [f"#define SHENG_GPU_BANDWIDTHS {len(bandwidths)}u",
              f"static const uint32_t sheng_gpu_bandwidths[] = {{{', '.join(map(str, bandwidths))}}};",
              "static const AdrenoHfiBcm sheng_bcm_policy[3] = {"]
    lines.extend(f"    {{.buswidth = {width}, .fixed = {fixed}, .perfmode = {mode}, .perfmode_kbps = {kbps}}},"
                 for width, fixed, mode, kbps in policies)
    vote_header.write_text("\n".join([*lines, "};", ""]))
    db, = board["resources"]["command_db"]["regions"]
    db_header = out / "ShengGmuCommandDbSource.h"
    db_header.write_text(f"#define SHENG_GMU_COMMAND_DB_BASE UINT64_C({db['base']:#x})\n"
                         f"#define SHENG_GMU_COMMAND_DB_BYTES {db['bytes']}u\n")
    return {"gpu_initial_opp": {"hz": hz, "arc_level": level, "ddr_index": bandwidth},
            "gpu_operating_points": points, "android_gpu_profile": active["bins"] if active else None,
            "gmu_opps": gmu, "bandwidths_kbps": bandwidths,
            "bcm_policies": {name: {"buswidth": width, "fixed": bool(fixed), "perfmode": mode, "perfmode_kbps": kbps}
                             for (name, _), (width, fixed, mode, kbps) in zip(bcm_entries, policies, strict=True)},
            "command_db": db, "header_sha256": hashlib.sha256(vote_header.read_bytes()).hexdigest()}


def write_hfi_inputs(out, header, driver):
    def constant(name):
        return int(re.search(rb"^#define " + name.encode() + rb"\s+(\d+)$", header, re.M)[1])

    enabled = constant("HFI_QUEUE_DEFAULT_CNT")
    reserved = enabled + constant("HFI_QUEUE_DISPATCH_MAX_CNT")
    priorities = [constant(f"HFI_{name}_PRI") for name in ("CMD", "MSG", "DBG")]
    words = 6 + reserved * 12
    ring_start = (words * 4 + 15) & ~15
    if (enabled != 3 or ring_start + 4096 * enabled > 16384 or
            b"sizeof(struct hfi_queue_table) >> 2" not in driver or
            b"ALIGN(sizeof(struct hfi_queue_table), SZ_16)" not in header):
        raise ValueError("The A750 HFI queue layout differs from the original driver")
    (out / "PadA750HfiSource.h").write_text("\n".join([
        f"#define PAD_HFI_TABLE_DWORDS {words}u",
        f"#define PAD_HFI_RING_DWORD_OFFSET {ring_start // 4}u",
        "#define PAD_HFI_QUEUE_TYPE(queue) \\",
        f"    (((queue) == 2 ? {priorities[2]}u : {priorities[0]}u) << 8 | (queue))", "",
    ]))
    if priorities[0] != priorities[1]:
        raise ValueError("The shared command and response priority differs")
    return {"enabled": enabled, "reserved_headers": reserved, "table_dwords": words,
            "first_ring_byte": ring_start, "priorities": priorities}


def write_cp_inputs(out, profile, catalog, xml):
    domain = next(section for section in xml.findall("r:domain", XML) if section.get("name") == "A6XX")

    def offset(name):
        entry, = (node for node in domain if node.get("name") == name and
                  node.get("variants") in (None, "A6XX-A7XX", "A7XX"))
        return int(entry.attrib["offset"], 0)

    if ".protect = &a730_protect" not in profile or ".pwrup_reglist = &a7xx_pwrup_reglist" not in profile:
        raise ValueError("A750 CP protection or power-up profile differs")
    registers = ("GBIF_HALT", "GBIF_SCACHE_CNTL0", "GBIF_SCACHE_CNTL1",
                 "RBBM_GBIF_HALT", "RBBM_INT_0_MASK", "RBBM_INT_0_STATUS",
                 "RBBM_GBIF_CLIENT_QOS_CNTL", "RBBM_PERFCTR_GPU_BUSY_MASKED", "RBBM_PERFCTR_CNTL",
                 "RBBM_INTERFACE_HANG_INT_CNTL", "RBBM_STATUS", "RBBM_STATUS3", "UCHE_GBIF_GX_CONFIG",
                 "UCHE_TRAP_BASE", "UCHE_WRITE_THRU_BASE", "UCHE_GMEM_RANGE_MIN", "UCHE_GMEM_RANGE_MAX",
                 "UCHE_CACHE_WAYS", "UCHE_CMDQ_CONFIG", "UCHE_CLIENT_PF", "CP_AHB_CNTL", "CP_APRIV_CNTL",
                 "CP_BV_APRIV_CNTL", "CP_PROTECT", "CP_PROTECT_CNTL", "CP_SQE_INSTR_BASE", "CP_SQE_CNTL",
                 "CP_BV_RB_RPTR_ADDR", "CP_RB_RPTR", "CP_RB_WPTR", "CP_HW_FAULT", "CP_PROTECT_STATUS",
                 "RB_CMP_DBG_ECO_CNTL", "TPL1_DBG_ECO_CNTL1",
                 "RBBM_CLOCK_CNTL_GLOBAL", "RBBM_CGC_GLOBAL_LOAD_CMD", "RBBM_CGC_P2S_TRIG_CMD",
                 "RBBM_CGC_P2S_STATUS", "RBBM_INT_CLEAR_CMD", "RBBM_SW_RESET_CMD",
                 "CP_APERTURE_CNTL_HOST", "RB_NC_MODE_CNTL", "TPL1_NC_MODE_CNTL", "SP_NC_MODE_CNTL",
                 "GRAS_NC_MODE_CNTL", "UCHE_MODE_CNTL", "RBBM_NC_MODE_CNTL")
    offsets = {name: offset(name) for name in registers}
    clock_mode = int(re.search(r"\.gmu_cgc_mode = (0x[0-9a-f]+),", profile)[1], 16)
    irq_names = ("CP_AHB_ERROR", "RBBM_ATB_ASYNCFIFO_OVERFLOW", "RBBM_GPC_ERROR", "CP_SW", "CP_HW_ERROR",
                 "PM4CPINTERRUPT", "CP_RB_DONE_TS", "CP_CACHE_FLUSH_TS", "RBBM_ATB_BUS_OVERFLOW", "RBBM_HANG_DETECT",
                 "UCHE_OOB_ACCESS", "UCHE_TRAP_INTR", "TSBWRITEERROR", "SWFUSEVIOLATION")
    irq_fields = next(entry for entry in domain if entry.get("name") == "A6XX_RBBM_INT_0_MASK" and
                      entry.tag.endswith("bitset"))
    irq_bits = {field.get("name"): int(field.attrib["pos"]) for field in irq_fields if field.get("name") in irq_names}
    if irq_bits.keys() != set(irq_names):
        raise ValueError("The A750 graphics IRQ profile differs")
    irq_mask = sum(1 << bit for bit in irq_bits.values())
    pwrup = re.search(r"a7xx_pwrup_reglist_regs\[\] = \{(.*?)\};", catalog, re.S)[1]
    saves = []
    for item in pwrup.strip().splitlines():
        name, high = re.fullmatch(r"REG_A6XX_(\w+)( \+ 1)?,", item.strip()).groups()
        saves.append(offset(name) + bool(high))
    protect = re.search(r"a730_protect_regs\[\] = \{(.*?)\};", catalog, re.S)[1]
    protect = re.sub(r"/\*.*?\*/", "", protect, flags=re.S)
    protection = []
    for entry in protect.strip().splitlines():
        entry = entry.strip()
        if not entry or entry == "0,":
            if entry:
                protection.append(0)
            continue
        access, base, length = re.fullmatch(r"A6XX_PROTECT_(NORDWR|RDONLY)\((0x\w+), (0x\w+)\),", entry).groups()
        protection.append((int(access == "NORDWR") << 31) | (int(length, 16) << 18) | int(base, 16))
    if len(protection) != 48 or len(saves) != 16:
        raise ValueError("The A750 CP power-up or protection list has changed")
    lines = ["/* Generated from the target A750 profile and A7xx XML. */", "#pragma once", "#include <stdint.h>"]
    lines.extend(f"#define PAD_CP_{name} {value:#x}u" for name, value in offsets.items())
    lines.append(f"#define PAD_CP_A750_GMU_CGC_MODE {clock_mode:#x}u")
    lines.append(f"#define PAD_CP_A750_GPU_IRQ_MASK {irq_mask:#x}u")
    lines.append("static const uint32_t pad_a750_cp_powerup[] = { " + ", ".join(map(hex, saves)) + " };")
    lines.append("static const uint32_t pad_a750_cp_protect[] = {")
    lines.extend(f"    {value:#010x}," for value in protection)
    (out / "PadA750CpSource.h").write_text("\n".join([*lines, "};", ""]))
    return {"registers": offsets, "powerup_regs": saves, "protect_entries": len(protection),
            "gmu_cgc_mode": clock_mode}


def write_zap_inputs(out, board):
    asset = board["assets"]["gen70900_zap.mbn"]
    original = (ROOT / asset["path"]).read_bytes()
    if len(original) != asset["bytes"] or hashlib.sha256(original).hexdigest() != asset["sha256"]:
        raise SystemExit("The signed ZAP firmware differs from the bound tablet's readback")
    layout = board["zap_layout"]
    reservation, = board["resources"]["zap"]["regions"]
    if (layout["physical_base"], layout["physical_bytes"]) != (reservation["base"], reservation["bytes"]):
        raise ValueError("The signed ZAP image has a different stock reservation")
    meta = layout["metadata"]
    load = layout["load"]
    if (meta["header_bytes"] + meta["hash_bytes"] != meta["bytes"] or
            meta["hash_offset"] + meta["hash_bytes"] > len(original) or
            load["firmware_offset"] + load["file_bytes"] > len(original) or
            not load["file_bytes"] <= load["memory_bytes"] <= load["relocated_bytes"] <= reservation["bytes"]):
        raise ValueError("The signed ZAP image extents exceed their backing storage")
    values = {
        "IMAGE_BYTES": len(original), "PHYSICAL_BASE": reservation["base"], "PHYSICAL_BYTES": reservation["bytes"],
        "METADATA_BYTES": meta["bytes"], "ELF_HEADER_BYTES": meta["header_bytes"],
        "HASH_OFFSET": meta["hash_offset"], "HASH_BYTES": meta["hash_bytes"],
        "LOAD_OFFSET": load["firmware_offset"], "LOAD_FILE_BYTES": load["file_bytes"],
        "LOAD_MEMORY_BYTES": load["memory_bytes"], "RELOCATED_BYTES": load["relocated_bytes"],
    }
    digest = ", ".join(f"0x{byte:02x}" for byte in bytes.fromhex(asset["sha256"]))
    (out / "PadA750ZapSource.h").write_text("\n".join([
        "#pragma once", "#include <stdint.h>",
        *(f"#define PAD_ZAP_{name} UINT64_C({value:#x})" for name, value in values.items()),
        f"static const uint8_t pad_a750_zap_sha256[32] = {{{digest}}};", "",
    ]))
    return {"asset": asset, "layout": layout}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    out = parser.parse_args().output
    source = {}
    for name, expected in SOURCES.items():
        data = (INPUT / name).read_bytes()
        if hashlib.sha256(data).hexdigest() != expected:
            raise SystemExit(f"Pinned GMU source differs at {name}")
        source[name] = data

    serial = json.loads((ROOT / "device.json").read_text())["adb_serial"]
    profiles = {"????????": "evidence/a750-platform-inputs.json",
                "!!!!!!!!": "out/caihong-12g/a750-platform-inputs.json"}
    if serial not in profiles:
        raise SystemExit("No GMU profile for the bound serial")
    board = json.loads((ROOT / profiles[serial]).read_text())
    if (board["serial"], board["chip_id"]) != (serial, "0x43051401"):
        raise SystemExit("The GMU profile requires the captured OPD2404 A750 revision")
    firmware = board["assets"]["gmu_gen70900.bin"]
    path = ROOT / firmware["path"]
    data = path.read_bytes()
    if len(data) != firmware["bytes"] or hashlib.sha256(data).hexdigest() != firmware["sha256"]:
        raise SystemExit("The GMU firmware differs from the bound tablet's readback")
    sqe = board["assets"]["gen70900_sqe.fw"]
    sqe_data = (ROOT / sqe["path"]).read_bytes()
    if len(sqe_data) != sqe["bytes"] or hashlib.sha256(sqe_data).hexdigest() != sqe["sha256"]:
        raise SystemExit("The SQE firmware differs from the bound tablet's readback")
    # The OEM version reader uses these DTCM words. Resolve the addresses
    # through the checked firmware block layout, not file offsets.
    versions = {}
    for offset, name in enumerate(("core", "core_dev", "pwr", "pwr_dev", "hfi"), start=0xff8):
        address = 0x10004000 + offset * 4
        matches = [block for block in board["gmu_blocks"]
                   if block["gmu_address"] <= address and address + 4 <= block["gmu_address"] + block["bytes"]]
        if len(matches) != 1:
            raise ValueError(f"No unique original GMU firmware version word for {name}")
        block, = matches
        file_offset = block["file_offset"] + 16 + address - block["gmu_address"]
        versions[name] = f"{struct.unpack_from('<I', data, file_offset)[0]:#010x}"

    ranges = {r["name"]: r for node in ("gpu", "gmu") for r in board["resources"][node]["regions"]}
    windows = [ranges[name] for name in ("gmu", "rscc", "gmu_pdc", "kgsl_3d0_reg_memory", "cx_misc")]
    trees = [ET.fromstring(source[f"linux-v7.0/{name}"]) for name in ("a6xx.xml", "a6xx_gmu.xml")]
    regs = {}

    def reg(name, domain="A6XX", variants=None):
        matches = [node for tree in trees for section in tree.findall("r:domain", XML)
                   if section.get("name") == domain for node in section.findall("r:reg32", XML)
                   if node.get("name") == name and (variants is None or node.get("variants") == variants)]
        if len(matches) != 1:
            raise ValueError(f"Ambiguous or missing A750 GMU register {name}")
        regs["REG_" + name] = int(matches[0].attrib["offset"], 0)
        return matches[0]

    core = ("GMU_CM3_ITCM_START", "GMU_CM3_DTCM_START", "GMU_CM3_SYSRESET", "GMU_CM3_BOOT_CONFIG",
            "GMU_CM3_FW_INIT_RESULT", "GMU_CM3_CFG", "GMU_HFI_QTBL_ADDR", "GMU_HFI_QTBL_INFO", "GMU_HFI_CTRL_INIT",
            "GMU_HFI_CTRL_STATUS", "GMU_HOST2GMU_INTR_SET", "GMU_GMU2HOST_INTR_CLR", "GMU_AO_AHB_FENCE_CTRL",
            "GMU_AHB_FENCE_STATUS",
            "GMU_SYS_BUS_CONFIG", "GMU_ICACHE_CONFIG",
            "GMU_DCACHE_CONFIG", "GMU_AHB_FENCE_RANGE_0",
            "GPU_GMU_AO_GMU_CGC_MODE_CNTL", "GPU_GMU_AO_GMU_CGC_DELAY_CNTL", "GPU_GMU_AO_GMU_CGC_HYST_CNTL")
    for name in core:
        reg(name)
    for name in ("GPU_GMU_CX_GMU_CX_FALNEXT_INTF", "GPU_GMU_CX_GMU_CX_FAL_INTF"):
        reg(name, variants="A6XX")
    for number in (8, 9, 10):
        reg(f"GMU_GENERAL_{number}", variants="A7XX")
    for name in ("GPU_RSCC_RSC_STATUS0_DRV0", "RSCC_PDC_SLAVE_ID_DRV0", "RSCC_HIDDEN_TCS_CMD0_ADDR",
                 "RSCC_HIDDEN_TCS_CMD0_DATA", "RSCC_OVERRIDE_START_ADDR", "RSCC_PDC_SEQ_START_ADDR",
                 "RSCC_PDC_MATCH_VALUE_LO", "RSCC_PDC_MATCH_VALUE_HI", "RSCC_SEQ_BUSY_DRV0", "RSCC_SEQ_MEM_0_DRV0"):
        reg(name)
    reg("CX_MISC_TCM_RET_CNTL", "A6XX_CX_MISC", "A7XX-")
    for name in ("GBIF_QSB_SIDE0", "GBIF_HALT", "GBIF_HALT_ACK"):
        reg(name)
    for name in ("RBBM_STATUS", "RBBM_STATUS3", "CP_SQE_CNTL"):
        reg(name, variants="A6XX-A7XX")
    for name in ("GPU_SEQ_START_ADDR", "GPU_ENABLE_PDC"):
        node = reg(name, "A6XX_PDC")
        regs["REG_PDC_" + name] = int(node.attrib["offset"], 0)

    def mask(reg_name, *names):
        fields = {node.get("name"): int(node.attrib["pos"]) for node in reg(reg_name).findall("r:bitfield", XML)
                  if node.get("name") in names}
        if fields.keys() != set(names):
            raise ValueError(f"Incomplete fatal-status fields for {reg_name}")
        return sum(1 << fields[name] for name in names)

    fatal = mask("GMU_AO_HOST_INTERRUPT_STATUS", "WDOG_BITE", "FENCE_ERR", "HOST_AHB_BUS_ERROR")
    reg("GMU_GMU2HOST_INTR_INFO")
    vendor_hfi = source["oneplus-0a4a245d/adreno_hfi.h"]
    cm3 = 1 << int(re.search(rb"^#define HFI_IRQ_CM3_FAULT_MASK\s+BIT\((\d+)\)$", vendor_hfi, re.M)[1])
    vendor_gmu = source["oneplus-0a4a245d/adreno_gen7_gmu.c"]
    deadlines = {int(value) for value in re.findall(
        rb"gmu_core_timed_poll_check\(device, GEN7_GMU_(?:CM3_FW_INIT_RESULT|HFI_CTRL_STATUS),\s*BIT\([08]\), (\d+),",
        vendor_gmu)}
    poll_ms, = deadlines
    if poll_ms != 100 or b"timeout_ms * 1000" not in source["oneplus-0a4a245d/kgsl_gmu_core.c"]:
        raise ValueError("The A750 stock readiness deadline differs")

    def number(expression):
        term = expression.strip()
        if term == "adreno_is_a740_family(adreno_gpu) ? 0x80000021 : 0x80000000":
            return 0x80000000
        bit = re.fullmatch(r"BIT\((\d+)\)", term)
        if bit:
            return 1 << int(bit[1])
        if "+" in term:
            return sum(number(part) for part in term.split("+"))
        if term == "seqmem0_drv0_reg":
            return regs["REG_RSCC_SEQ_MEM_0_DRV0"]
        if term.startswith("REG_A6XX_"):
            return regs[term.replace("REG_A6XX_", "REG_", 1)]
        return int(term, 0)

    init_source = source["linux-v7.0/a6xx_gmu.c"].decode()
    init = init_source.split("static void a6xx_gmu_rpmh_init(", 1)[1].split("/*\n * The lowest 16 bits", 1)[0]
    prefix = init.split("/* Disable SDE clock gating */", 1)[1].split("/* The second spin", 1)[0]
    first_sequence = init[init.index("gmu_write_rscc(gmu, seqmem0_drv0_reg,"):].split("} else {", 1)[0]
    setup = []
    for register, value in re.findall(r"gmu_write_rscc\(gmu,\s*([^,]+),\s*([^;]+)\);", prefix + first_sequence):
        setup.append((1, 4 * number(register), number(value)))
    for register, value in re.findall(r"pdc_write\(pdcptr,\s*([^,]+),\s*([^;]+)\);", init.split("setup_pdc:", 1)[1]):
        setup.append((2, 4 * number(register), number(value)))
    if len(setup) != 19 or any(offset + 4 > windows[index]["bytes"] for index, offset, _ in setup):
        raise ValueError("The A750 RPMh sequencer setup falls outside the board register ranges")

    catalog = source["linux-v7.0-adreno-catalog.c"].decode()
    profile = re.search(r"\.chip_ids = ADRENO_CHIP_IDS\(0x43051401\)(.*?)\.preempt_record_size", catalog, re.S)[1]
    if "ADRENO_7XX_GEN3" not in profile or ".gbif_cx = a640_gbif" not in profile:
        raise ValueError("The selected GPU does not match the GMU loader's CX register sequence")
    firmware_chip = int(re.search(r"\.gmu_chipid = (0x[0-9a-f]+)", profile)[1], 16)
    delta = windows[0]["base"] - windows[3]["base"]
    if any(not 0 <= regs["REG_" + name] * 4 - delta < windows[0]["bytes"] for name in core):
        raise ValueError("A750 GMU register is outside the stock core aperture")

    out.mkdir(parents=True, exist_ok=True)
    header = out / "ShengGmuSource.h"
    defines = [f"#define {name} UINT32_C({value:#x})" for name, value in regs.items()]
    defines += [f"#define SHENG_GMU_{suffix} {value:#x}u" for suffix, value in (
        ("CHIP_ID", 0x43051401), ("FW_CHIP_ID", firmware_chip), ("CORE_GPU_DELTA", delta),
        ("FIRMWARE_BYTES", len(data)), ("AO_FATAL_MASK", fatal), ("CM3_FATAL_MASK", cm3), ("RSC_SETUP_COUNT", len(setup)),
        ("STARTUP_TIMEOUT_US", poll_ms * 1000),
    )]
    digest = ", ".join(f"0x{value:02x}" for value in bytes.fromhex(firmware["sha256"]))
    sqe_digest = ", ".join(f"0x{value:02x}" for value in bytes.fromhex(sqe["sha256"]))
    physical = ", ".join(f"{window['base']:#x}" for window in windows)
    sizes = ", ".join(f"{window['bytes']:#x}" for window in windows)
    writes = [f"    {{{window}, {offset:#x}, {value:#x}u}}," for window, offset, value in setup]
    header.write_text("\n".join([
        "/* Generated OPD2404 A750 inputs for the existing UniXNU loader. */", "#pragma once",
        "#include <stdint.h>", "#include <stddef.h>",
        *defines, f"static const uint8_t sheng_gmu_firmware_sha256[32] = {{{digest}}};",
        f"#define PAD_A750_SQE_BYTES {sqe['bytes']}u",
        f"static const uint8_t pad_a750_sqe_sha256[32] = {{{sqe_digest}}};",
        f"static const uint64_t sheng_gmu_window_physical[5] = {{{physical}}};",
        f"static const size_t sheng_gmu_window_bytes[5] = {{{sizes}}};",
        "typedef struct { unsigned window; size_t byte_offset; uint32_t value; } ShengGmuSetupWrite;",
        "static const ShengGmuSetupWrite sheng_gmu_rsc_setup[] = {", *writes, "};", "",
    ]))
    receipt = dict(serial=board["serial"], sources=SOURCES, windows=windows, regs=regs, setup=setup,
                   startup_votes=write_vote_inputs(out, board, profile),
                   original_hfi_queues=write_hfi_inputs(out, vendor_hfi, source["oneplus-0a4a245d/adreno_gen7_hfi.c"]),
                   command_processor=write_cp_inputs(out, profile, catalog, trees[0]),
                   signed_zap=write_zap_inputs(out, board),
                   original_dtcm_versions=versions, original_cm3_fault_mask=hex(cm3), startup_timeout_us=poll_ms * 1000,
                   firmware=firmware, sqe_firmware=sqe, gmu_chip_id=hex(firmware_chip),
                   sha256=hashlib.sha256(header.read_bytes()).hexdigest())
    (out / "a750-gmu-inputs.json").write_text(json.dumps(receipt, indent=2) + "\n")


if __name__ == "__main__":
    main()
