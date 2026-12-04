#!/usr/bin/env python3
"""Rebuild the qualified OPD2404 Metal bundle with bounded surface reuse."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess

from build_pad_scoped_imports import WORK, ROOT, GUARDED, finish, sha, tool_environment


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--compositor", action="store_true", help="Build only the render server's working-set advisory change")
    mode.add_argument("--video", action="store_true", help="Scope decoder surface usage to GPU completion")
    mode.add_argument("--command-buffer-wait", action="store_true",
                      help="Build the daily video frontend with per-command-buffer encoding waits")
    mode.add_argument("--pass-routing", action="store_true",
                      help="Reuse per-pipeline color routing in the daily Metal runtime")
    args = parser.parse_args()
    variant, patch_name = "caihong-bounded-surfaces", "opd2404-surface-cache-budget.patch"
    if args.compositor:
        variant, patch_name = "caihong-compositor-budget", "opd2404-compositor-budget.patch"
    if args.video or args.command_buffer_wait or args.pass_routing:
        variant, patch_name = "caihong-video-surface-lifetime", "opd2404-video-surface-lifetime.patch"
    if args.command_buffer_wait:
        variant = "caihong-command-buffer-wait"
    if args.pass_routing:
        variant = "caihong-pass-routing"
    base = WORK / "sheng-upstream-shaders"
    stage = WORK / variant
    released = GUARDED.with_name("linux-metal-sheng-upstream-shaders")
    output = GUARDED.with_name("linux-metal-" + variant)
    previous = json.loads((released / "plugin-build.json").read_bytes())
    frontend = "NativeBridgeMetalFrontend.mm"
    if sha(base / "drivers/AdrenoMetal" / frontend) != previous["frontend_sha256"]:
        raise ValueError("The input frontend differs from the qualified desktop")
    drivers = stage / "drivers"
    drivers.mkdir(parents=True, exist_ok=True)
    shutil.copytree(base / "drivers/AdrenoMetal", drivers / "AdrenoMetal", dirs_exist_ok=True)
    adreno = drivers / "Adreno740"
    if not adreno.exists():
        adreno.symlink_to(base / "drivers/Adreno740", target_is_directory=True)
    patch = ROOT / "patches/adreno-metal" / patch_name
    subprocess.run(["git", "apply", patch], cwd=drivers / "AdrenoMetal", check=True)
    if args.command_buffer_wait:
        daily = json.loads((GUARDED.with_name("linux-metal-caihong-video-surface-lifetime") / "plugin-build.json").read_bytes())
        if sha(drivers / "AdrenoMetal" / frontend) != daily["frontend_sha256"]:
            raise ValueError("The wait change must apply to the daily video frontend")
        wait_patch = patch.with_name("opd2404-command-buffer-wait.patch")
        subprocess.run(["git", "apply", wait_patch], cwd=drivers / "AdrenoMetal", check=True)
    archive = base / "build/arm64e-ir/libadreno_metal_authenticated.a"
    record = json.loads(archive.with_suffix(".a.json").read_bytes())
    if record["sha256"] != previous["bridge"]["sha256"]:
        raise ValueError("The runtime differs from the qualified desktop")
    env = tool_environment()
    if args.pass_routing:
        from build_pad_scoped_imports import BFLOAT, METAL
        from pad_recorded_bridge import prepare_runtime, build_authenticated_archive
        daily = GUARDED.with_name("linux-metal-caihong-video-surface-lifetime") / "plugin-build.json"
        if sha(drivers / "AdrenoMetal" / frontend) != json.loads(daily.read_bytes())["frontend_sha256"]:
            raise ValueError("Expected the daily video frontend")
        route_patch = patch.with_name("opd2404-pass-routing.patch")
        raw, rust = prepare_runtime(stage, METAL, env, translator_patches=(BFLOAT, route_patch))
        archive, record = build_authenticated_archive(stage, env, raw, rust)
    finish(env, archive, record, previous["upstream_shader_patches"], stage, output)
    final = json.loads((output / "plugin-build.json").read_bytes())
    if final["turnip"] != previous["turnip"]:
        raise ValueError("The Turnip backend changed")
    final["surface_cache_patch_sha256"] = sha(patch)
    if args.command_buffer_wait:
        final["command_buffer_wait_patch_sha256"] = sha(wait_patch)
    if args.pass_routing:
        final["pass_routing_patch_sha256"] = sha(route_patch)
    (output / "plugin-build.json").write_text(json.dumps(final, indent=2) + "\n")


if __name__ == "__main__":
    main()
