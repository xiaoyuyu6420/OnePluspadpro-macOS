#!/usr/bin/env python3
"""Build the documented root-window image on the host; never flash a device."""
import json
from pathlib import Path
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "sources/UniXNU/scripts"))
from unixnu import cli, userdata
from unixnu.config import Context


def root_build_log(message):
    if not message.startswith("flash it yourself with:"):
        cli.log(message)


args = cli.parser().parse_args(["userdata", "-D", str(ROOT), "--os", "macos-27"])
ctx = Context(args)
base = ctx.work
local = ROOT / "out/caihong-12g"
plan = json.loads((local / "storage/gpt-layout.json").read_text())
binding = json.loads((ROOT / "device.json").read_text())
if plan["serial"] != binding["adb_serial"] or plan["serial"] in binding["excluded_serials"]:
    raise SystemExit("The saved storage plan is for another tablet")
root_part, = [part for part in plan["partitions"] if part["name"] == "unixnu-root" and part["index"] == 16]
if (root_part["end"] - root_part["start"] + 1) * plan["sector_bytes"] != 17 << 30:
    raise SystemExit("Expected the 17 GiB system partition from the selected layout")
ctx.board["userdata"].update(first_lba=root_part["start"], last_lba=root_part["end"], lba_bytes=plan["sector_bytes"])
storage = base / "storage"
storage.mkdir(exist_ok=True)
args.object = [f"{name}.vroot={base / 'tree/build' / ('verified-root-' + name) / 'hashes.bin'}"
               for name in ("OS", "SystemOS", "App")]
policies = json.loads((local / "root-policy-build.json").read_text())["windows"]
with tempfile.TemporaryDirectory(dir=storage, prefix=".userdata-build-") as directory:
    ctx.work = Path(directory)
    # The generic tool prints a flash-to-userdata hint, which would overwrite Android on this board.
    userdata.log = root_build_log
    image = userdata.build(ctx)
    report = image.with_suffix(".json")
    result = json.loads(report.read_text())
    for item in result["windows"]:
        policy = policies[item["name"]]
        if (item["sha256"] != ctx.board["root"][item["name"].lower() + "_image_sha256"]
                or policy["image_sha256"] != item["sha256"] or not policy["real_c_signature_and_block_verification"]):
            raise SystemExit("Written raw root differs from the profile's original image")
    for item in result["objects"]:
        name = item["name"].removesuffix(".vroot")
        manifest = json.loads((base / "tree/build" / ("verified-root-" + name) / "manifest.json").read_text())
        if item["sha256"] != manifest["hash_table_sha256"] or item["size"] != 32 * policies[name]["blocks_verified"]:
            raise SystemExit(f"Written block hashes differ from the verified {name} manifest")
    destination = storage / "userdata"
    destination.mkdir(exist_ok=True)
    target = destination / image.name
    # A generic unbound flash command is not an executable installation plan.
    result.pop("flash_command", None)
    result.update(image=str(target.relative_to(ROOT)), device=binding["label"], adb_serial=plan["serial"],
                  destination_partition=root_part["name"], first_lba=root_part["start"], last_lba=root_part["end"],
                  device_writes_performed=False)
    image.replace(target)
    (destination / report.name).write_text(json.dumps(result, indent=2) + "\n")
    (local / "root-image-build.json").write_text(json.dumps(result, indent=2) + "\n")
print("Prepared the host root-window image; no installation or physical access performed.")
