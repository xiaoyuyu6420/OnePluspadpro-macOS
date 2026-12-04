#!/usr/bin/env python3
"""Build the OPD2404 ArmCpu overlay with the existing archive recipe."""
import os
from pathlib import Path
import shutil
import subprocess
import sys


tree = Path(__file__).resolve().parents[1]
device = Path(os.environ["UNIXNU_DEVICE"])
driver = tree / "drivers/ArmCpu"
overlay = tree / "build/opd2404-armcpu"
overlay.mkdir(parents=True, exist_ok=True)
for name in ("ArmCpu.cpp", "ArmCpuSleep.h"):
    shutil.copyfile(driver / name, overlay / name)
patch = device / "patches/armcpu/opd2404-spi-ipi-routes.patch"
subprocess.run(["patch", "--batch", "--fuzz=0", "-p1", "-i", str(patch)],
               cwd=overlay, check=True)

recipe_path = tree / "scripts/build-arm-driver.py"
recipe = recipe_path.read_text()
original_source = "source = ROOT / 'drivers' / directory / filename"
if recipe.count(original_source) != 1:
    raise SystemExit("Review the ArmCpu archive recipe source selection")
recipe = recipe.replace(original_source, f"source = Path({str(overlay / 'ArmCpu.cpp')!r})")
sys.argv = [str(recipe_path), "ArmCpu"]
exec(compile(recipe, str(recipe_path), "exec"), {"__file__": str(recipe_path), "__name__": "__main__"})
