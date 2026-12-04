#!/usr/bin/env python3
"""Stage the bound caihong's IRIS33 firmware with its stock reservation and MDT layout."""
import argparse
import json
import subprocess
import tempfile
from pathlib import Path

from prepare_pad_a750_inputs import describe_clocks, describe_region, select
from prepare_pad_touch_inputs import ROOT, cells, digest, tree


def stage(output, source):
    serial = json.loads((ROOT / "device.json").read_bytes())["adb_serial"]
    if serial == "!!!!!!!!":
        layout = json.loads((ROOT / "evidence/caihong-12g-layout.json").read_bytes())
        live = dict(file="private/caihong-12g/stock-fdt.dtb", bytes=1131291, sha256=layout["fdt_sha256"])
        firmware = json.loads((ROOT / "evidence/opd2404-iris-inputs-!!!!!!!!.json").read_bytes())
    elif serial == "????????":
        inputs = json.loads((ROOT / "evidence/root-access.json").read_bytes())
        live = inputs["captures"]["stock-fdt"]
        firmware = json.loads((ROOT / "evidence/opd2404-system-performance.json").read_bytes())["video_decode_cpu"]["bound_stock_firmware"]
    else:
        raise ValueError("No IRIS input profile for the bound serial")
    fdt = (ROOT / live["file"]).read_bytes()
    if len(fdt) != live.get("bytes", len(fdt)) or digest(fdt) != live["sha256"]:
        raise ValueError("Unexpected board FDT")
    nodes = tree(fdt)
    phandles = {cells(props["phandle"])[0]: path for path, props in nodes.items() if "phandle" in props}
    path = select(nodes, "qcom,sm8650-vidc-v2")
    handle, = cells(nodes[path]["memory-region"])
    reservation = phandles[handle]
    region, = describe_region(nodes, reservation)["regions"]
    if "no-map" not in nodes[reservation]:
        raise ValueError("The VPU reservation is not excluded from normal RAM")
    data = source.read_bytes()
    if digest(data) != firmware["sha256"] or len(data) != firmware["size"]:
        raise ValueError("Firmware differs from the tablet's signed image")
    with tempfile.TemporaryDirectory() as tmp:
        helper = Path(tmp) / "mdt-layout"
        mdt = ROOT / "sources/UniXNU-sheng/package"
        subprocess.run(["/usr/bin/cc", "-B/usr/bin/", "-std=c11", "-Wall", "-Werror", "-I", mdt, ROOT / "tools/pad_mdt_layout.c",
                        mdt / "QcomMdt.c", "-o", helper], check=True)
        # Check the very bytes that will enter the addon.
        image = Path(tmp) / "image.mbn"
        image.write_bytes(data)
        result = subprocess.check_output([helper, image, str(region["base"]), str(region["bytes"])], text=True)
    header, *rows = [list(map(int, line.split())) for line in result.splitlines()]
    headers, metadata, span = header
    prefix = "firmware/qcom/sm8650/caihong"
    contexts = {}
    for label, compat in (("command", "qcom,vidc,cb-ns"), ("pixel", "qcom,vidc,cb-ns-pxl")):
        cb = select(nodes, compat)
        iommu, sid, mask = cells(nodes[cb]["iommus"])
        start, size = cells(nodes[cb]["qcom,iommu-dma-addr-pool"])
        if not cb.startswith(path + "/") or mask or "dma-coherent" not in nodes[cb]:
            raise ValueError("Unexpected VPU context bank")
        contexts[label] = dict(sid=sid, base=start, bytes=size, smmu=phandles[iommu])
    if contexts["command"]["smmu"] != contexts["pixel"]["smmu"]:
        raise ValueError("Video contexts have different SMMUs")
    cp = select(nodes, "qcom,vidc,cb-sec-non-pxl")
    if not cp.startswith(path + "/") or "qcom,secure-context-bank" not in nodes[cp]:
        raise ValueError("Unexpected secure non-pixel reservation")
    cp_base, cp_bytes = cells(nodes[cp]["qcom,iommu-dma-addr-pool"])
    iommu = nodes[contexts["command"]["smmu"]]
    lines = cells(iommu["interrupts"])
    global_count, = cells(iommu["#global-interrupts"])
    if len(lines) % 3 or any(lines[n] or lines[n+2] != 4 for n in range(0, len(lines), 3)):
        raise ValueError("Unexpected apps SMMU interrupt layout")
    bank_interrupts = [32 + line for line in lines[global_count * 3 + 1::3]]
    report = dict(staged=True, directory=prefix, firmware_prefix=prefix, file=firmware["android_path"],
                  sha256=firmware["sha256"], bytes=len(data), stock_fdt_sha256=live["sha256"],
                  device=describe_region(nodes, path), clocks=describe_clocks(nodes, phandles, path),
                  reservation=dict(path=reservation, **region), contexts=contexts,
                  protected_nonpixel=dict(base=cp_base, bytes=cp_bytes),
                  bank_interrupts=bank_interrupts, program_headers=headers,
                  metadata_bytes=metadata, span_bytes=span,
                  segments=[dict(index=i, offset=o, file_bytes=f, memory_bytes=m) for i,o,f,m in rows],
                  hardware_decode_verified=False, hardware_encode_verified=False)
    dest = output / prefix / Path(firmware["android_path"]).name
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as image:
        temp = Path(image.name)
        try:
            image.write(data)
            image.flush()
            temp.replace(dest)
        finally:
            temp.unlink(missing_ok=True)
    if digest(dest.read_bytes()) != report["sha256"]:
        raise IOError("Staged VPU firmware readback differs")
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    return report


def board_header(info):
    region = info["reservation"]
    cmd, pixel = (info["contexts"][key] for key in ("command", "pixel"))
    path = "/private/var/ngpu/" + info["firmware_prefix"] + "/" + Path(info["file"]).name
    digest_bytes = ", ".join(hex(x) for x in bytes.fromhex(info["sha256"]))
    vpu, = info["device"]["regions"]
    constants = dict(FILE_BYTES=info["bytes"], REGION_BASE=region["base"], REGION_BYTES=region["bytes"],
                     VPU_BASE=vpu["base"], VPU_BYTES=vpu["bytes"], CP_BASE=info["protected_nonpixel"]["base"],
                     CP_BYTES=info["protected_nonpixel"]["bytes"],
                     COMMAND_SID=cmd["sid"], COMMAND_IOVA=cmd["base"], COMMAND_BYTES=cmd["bytes"],
                     PIXEL_SID=pixel["sid"], PIXEL_IOVA=pixel["base"], PIXEL_BYTES=pixel["bytes"])
    interrupts = ", ".join(map(str, info["bank_interrupts"]))
    return (f'#pragma once\n#define PAD_IRIS_PATH "{path}"\n#define PAD_IRIS_SHA256 {{{digest_bytes}}}\n'
            + f'#define PAD_IRIS_CB_INTIDS {{{interrupts}}}\n'
            + "".join(f"#define PAD_IRIS_{name} {value:#x}u\n" for name, value in constants.items()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--source", type=Path, default=ROOT / "out/power-caihong/oneplus/vpu33_4v.mbn")
    args = parser.parse_args()
    stage(args.output, args.source)
