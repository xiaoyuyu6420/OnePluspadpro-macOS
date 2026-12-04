#!/usr/bin/env python3
"""Reuse the pinned Linux source preparation with profile-correct runtime objects."""
import os
from pathlib import Path


device = os.environ.get("UNIXNU_DEVICE")
if device:
    device = Path(device).resolve()
else:
    device = next(parent for parent in Path(__file__).resolve().parents
                  if (parent / "board.toml").is_file() and (parent / "sources/UniXNU").is_dir())
base = device / "sources/UniXNU/scripts/linux/prepare-xnu.py"
source = base.read_text()
old = "'-target', 'arm64-apple-ios17.0', '-arch', 'arm64'"
new = "'-target', os.environ.get('UNIXNU_XNU_ARCH', 'arm64') + '-apple-ios' + os.environ.get('UNIXNU_IOS_VERSION', '17.0'), '-arch', os.environ.get('UNIXNU_XNU_ARCH', 'arm64')"
if source.count(old) != 1:
    raise SystemExit("Review the changed upstream compiler-runtime recipe before building")
# __file__ stays in the assembled tree, so all generated files remain target-local.
exec(compile(source.replace(old, new), __file__, "exec"), globals())
