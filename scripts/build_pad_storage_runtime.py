#!/usr/bin/env python3
"""Prepare the storage build's project runtime inputs without booting/installing."""
import argparse
import json
from pathlib import Path
import sys

from build_pad_boot_runtime import build_profile_trust

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "sources/UniXNU/scripts"))
from unixnu import cli
from unixnu.config import Context, parse_config
from unixnu.ipsw import Ipsw


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--direct-ufs", action="store_true", help="Prepare the profile trust bundle for direct UFS")
    opts = parser.parse_args()
    args = cli.parser().parse_args(["build", "runtime", "-D", str(ROOT), "--os", "macos-27"])
    ctx = Context(args)
    base = ctx.work
    ctx.work = base / ("storage-ufs" if opts.direct_ufs else "storage")
    ctx.tree, ctx.logs = ctx.work / "tree", ctx.work / "logs"
    ctx.config_path = ctx.work / ".config"
    ctx.config = parse_config(ctx.config_path.read_text())
    if not opts.direct_ufs:
        args.data_ramdisk = str(base / "runtime/data-linux-candidate.dbr")
        cli.cmd_build(ctx)
        return

    runtime = ctx.work / "runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    profile = ctx.board["payload"]["runtime"]
    ipsw = Ipsw(ctx)
    request = dict(profile, direct_ufs=True, tree=str(ctx.tree), output=str(runtime),
                   trust_modules=[str(ipsw.extract(key)) for key in profile["trust_components"]])
    path = runtime / "request.json"
    path.write_text(json.dumps(request, indent=2) + "\n")
    # Direct UFS keeps Data on its own partition. The payload builder selects
    # the separately paired GPU addon and owner trust when assembling Metal.
    trust = build_profile_trust(ctx.tree, runtime, request["trust_modules"])
    record = dict(scope="ipsw-profile-trust", trust_cache=str(trust), gpu_addon=None)
    (runtime / "generated.json").write_text(json.dumps(record, indent=2) + "\n")


if __name__ == "__main__":
    main()
