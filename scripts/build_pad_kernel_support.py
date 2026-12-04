#!/usr/bin/env python3
"""Build board interfaces using the actual kernel compilation record."""
import json
import os
from pathlib import Path
import subprocess

from kernel_target import check_object


root = Path(__file__).resolve().parents[1]
record = json.loads((root / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json").read_text().strip().rstrip(","))
out = root / "build/opd2404-kernel"
out.mkdir(parents=True, exist_ok=True)
source = root / "kits/opd2404/KernelSupport.c"
obj = out / "KernelSupport.o"
arguments, index = [], 0
while index < len(record["arguments"]):
    value = record["arguments"][index]
    if value == record["file"]:
        arguments.append(str(source))
    elif value == "-o":
        arguments += ["-o", str(obj)]
        index += 1
    else:
        arguments.append(value)
    index += 1
if os.environ.get("UNIXNU_PAD_DPU_COMMIT_ACTIVE") == "1":
    arguments.append("-DXNU_PAD_DPU_COMMIT_ACTIVE=1")
for feature in ("A750_GRAPHICS", "BLUETOOTH", "IRIS33"):
    if os.environ.get(f"UNIXNU_PAD_{feature}") == "1":
        arguments.append(f"-DXNU_PAD_{feature}=1")
subprocess.run(arguments, cwd=record["directory"], check=True)
check_object(obj.read_bytes(), "OPD2404 kernel interfaces")
objects = [obj]
if os.environ.get("UNIXNU_PAD_DIRECT_UFS") == "1":
    reference = Path(os.environ["UNIXNU_DEVICE"]) / "sources/UniXNU-sheng/package/QcomRpmh.c"
    rpmh = out / "QcomRpmh.o"
    rpmh_arguments = [str(reference) if argument == str(source) else str(rpmh) if argument == str(obj) else argument
                      for argument in arguments]
    subprocess.run(rpmh_arguments, cwd=record["directory"], check=True)
    check_object(rpmh.read_bytes(), "OPD2404 RPMh command database parser")
    objects.append(rpmh)
subprocess.run(["xcrun", "ar", "rcs", out / "libPadKernelSupport.a", *objects], check=True)
