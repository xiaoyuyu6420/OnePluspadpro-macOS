"""Tablet identity and stable host lock, independent of xigua."""

import json
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
CONFIG = ROOT / "device.json"
LOCK = ROOT / "private/device-session.lock"
EXCLUDED_SERIALS = frozenset({"!EXCLUDED_SERIAL!", "UNBOUND_EXCLUDED_CDC"})


def load_identity(path=CONFIG):
    identity = json.loads(path.read_text())
    if identity.get("device_key") != "unixnupad":
        raise RuntimeError("device.json must identify unixnupad")
    return identity


def validate_serial(serial, identity):
    excluded = EXCLUDED_SERIALS | set(identity.get("excluded_serials", []))
    if not isinstance(serial, str) or not re.fullmatch(r"[A-Za-z0-9_.-]+", serial):
        raise RuntimeError("a local USB device serial is required")
    if serial in excluded:
        raise RuntimeError("refusing xigua's device identity in the tablet service")
    return serial


def bound_serial(transport):
    identity = load_identity()
    serial = identity.get(f"{transport}_serial")
    if not serial:
        raise RuntimeError(f"tablet {transport} serial has not been identified")
    return validate_serial(serial, identity)
