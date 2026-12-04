#!/usr/bin/env python3
"""The shared kernel script's PMGR recipe name, bound to this board's provider."""
from pathlib import Path
import runpy

runpy.run_path(str(Path(__file__).with_name("build_pad_pmgr.py")), run_name="__main__")
