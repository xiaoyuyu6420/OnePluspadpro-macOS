#!/usr/bin/env python3
"""Install the recorded Linux AEA utility into this board's private cache."""
import hashlib
import json
from pathlib import Path
import platform
import tarfile
import urllib.request


root = Path(__file__).resolve().parents[1]
record = json.loads((root / "evidence/linux-image-tools.json").read_text())
if platform.system() != "Linux" or platform.machine() != "x86_64":
    raise SystemExit("This recorded executable is for the current Linux x86_64 build host")
cache = root / ".cache/runtime-tools"
cache.mkdir(parents=True, exist_ok=True)
archive = cache / record["release_archive"].rsplit("/", 1)[1]
if not archive.exists() or hashlib.sha256(archive.read_bytes()).hexdigest() != record["archive_sha256"]:
    urllib.request.urlretrieve(record["release_archive"], archive)
if hashlib.sha256(archive.read_bytes()).hexdigest() != record["archive_sha256"]:
    raise SystemExit("Linux AEA release archive differs from the recorded SHA-256")
with tarfile.open(archive) as stream:
    member = next(m for m in stream.getmembers() if m.name == "ipsw" and m.isfile())
    binary = stream.extractfile(member).read()
if hashlib.sha256(binary).hexdigest() != record["binary_sha256"]:
    raise SystemExit("Linux AEA binary differs from the recorded SHA-256")
(cache / "ipsw").write_bytes(binary)
(cache / "ipsw").chmod(0o755)
