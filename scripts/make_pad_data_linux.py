#!/usr/bin/env python3
"""Apply the project's existing macOS Data-template policy with Linux APFS tools.

Only newly created image files are writable. The original system image is
mounted read-only. No partition, running device or original OS byte is changed.
"""
import argparse
import contextlib
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import uuid


ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "sources/UniXNU"
sys.path.insert(0, str(CORE / "scripts"))
sys.path.insert(0, str(CORE / "drivers/DarwinBoot/Test"))
import packed_ramdisk

spec = importlib.util.spec_from_file_location("project_macos_seed", CORE / "scripts/make-macos-data-seed.py")
project = importlib.util.module_from_spec(spec)
spec.loader.exec_module(project)


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


@contextlib.contextmanager
def mounted(image, point, writable=False):
    point.mkdir()
    options = "loop,readwrite,cknodes" if writable else "ro,cknodes"
    if not writable and not image.is_block_device():
        options = "loop," + options
    subprocess.run(["mount", "-t", "apfs", "-o", options, image, point], check=True)
    try:
        yield point
    finally:
        subprocess.run(["umount", point], check=True)


def metadata(source, target, info):
    os.chown(target, info.st_uid, info.st_gid, follow_symlinks=False)
    if not stat.S_ISLNK(info.st_mode):
        os.chmod(target, stat.S_IMODE(info.st_mode))
    # linux-apfs exposes native xattrs with an osx. namespace. Files are copied
    # as logical, uncompressed bytes, so their old compression payload is omitted.
    attrs = os.listxattr(source, follow_symlinks=False)
    compressed = "osx.com.apple.decmpfs" in attrs
    for name in attrs:
        if name == "osx.com.apple.decmpfs" or (compressed and name == "osx.com.apple.ResourceFork"):
            continue
        os.setxattr(target, name, os.getxattr(source, name, follow_symlinks=False), follow_symlinks=False)
    os.utime(target, ns=(info.st_atime_ns, info.st_mtime_ns), follow_symlinks=False)


def copy_tree(source, target, seen=None, *, replace_files=False):
    """Copy template contents, ownership, permissions, symlinks, hardlinks and xattrs."""
    seen = {} if seen is None else seen
    if target.is_symlink():
        raise ValueError(f"Template destination is a symlink: {target}")
    target.mkdir(exist_ok=True)
    for child in source.iterdir():
        output = target / child.name
        info = child.lstat()
        if stat.S_ISDIR(info.st_mode):
            copy_tree(child, output, seen, replace_files=replace_files)
            continue
        if replace_files:
            output.unlink(missing_ok=True)
        if stat.S_ISLNK(info.st_mode):
            os.symlink(os.readlink(child), output)
        elif stat.S_ISREG(info.st_mode):
            identity = info.st_dev, info.st_ino
            if info.st_nlink > 1 and identity in seen:
                os.link(seen[identity], output)
            else:
                with child.open("rb") as src, output.open("xb") as dst:
                    shutil.copyfileobj(src, dst, 1 << 20)
                seen[identity] = output
        elif stat.S_ISFIFO(info.st_mode):
            os.mkfifo(output, stat.S_IMODE(info.st_mode))
        else:
            raise ValueError(f"Unsupported static template file type: {child}")
        metadata(child, output, info)
    metadata(source, target, source.lstat())


def apply_links(mount):
    # These are the same two linking rules and constants used by the pinned
    # project seed builder. No additional skip-setup or account policy is added.
    for relative in project.READONLY:
        path = mount / relative
        if not path.is_dir() or path.is_symlink():
            continue
        info = path.lstat()
        shutil.rmtree(path)
        os.symlink("/" + project.TEMPLATE + "/" + relative, path)
        os.lchown(path, info.st_uid, info.st_gid)
    kept = linked = 0
    for current, _, files in os.walk(mount):
        for name in files:
            path = Path(current) / name
            relative = path.relative_to(mount).as_posix()
            info = path.lstat()
            if not stat.S_ISREG(info.st_mode):
                continue
            if relative.startswith(project.KEEP):
                kept += 1
                continue
            path.unlink()
            os.symlink("/" + project.TEMPLATE + "/" + relative, path)
            os.lchown(path, info.st_uid, info.st_gid)
            linked += 1
    return kept, linked


def format_image(path, size, identity):
    with path.open("xb") as stream:
        stream.truncate(size)
    subprocess.run(["mkapfs", "-L", "Data", "-u", str(identity), path], check=True,
                   stdout=subprocess.DEVNULL)


def provision_desktop_account(mount, template, account):
    """Apply UniXNU's macOS desktop seed policy to an existing Data copy."""
    name = account["name"]
    password = account["password"]
    real_name = account.get("real_name", name)
    if (not isinstance(name, str) or not re.fullmatch(r"[a-z_][a-z0-9_-]{0,30}", name) or
            not isinstance(password, str) or not password or "\0" in password):
        raise ValueError("Require a local short name and a nonempty password")
    dslocal = mount / project.DSLOCAL
    home = mount / "Users" / name
    setup_done = mount / "private/var/db/.AppleSetupDone"
    user_record = dslocal / "users" / (name + ".plist")
    if os.path.lexists(home) or os.path.lexists(user_record) or setup_done.exists():
        raise ValueError("Use the existing account on a Data volume with Setup already completed")
    for user in (dslocal / "users").glob("*.plist"):
        if "501" in plistlib.loads(user.read_bytes()).get("uid", []):
            raise ValueError("The first local account already exists")

    project.add_user(dslocal, name, password, real_name=real_name)
    user_template = template / project.USER_TEMPLATE
    copy_tree(user_template / "Non_localized", home)
    copy_tree(user_template / "English.lproj", home, replace_files=True)
    (home / ".skipbuddy").touch()
    subprocess.run(["chown", "-R", "501:20", home], check=True)
    home.chmod(0o750)
    for directory in ("Desktop", "Documents", "Downloads", "Library", "Movies", "Music", "Pictures"):
        child = home / directory
        if child.is_dir():
            child.chmod(0o700)
    permissions = user_template / "__permissions.plist"
    for entry in plistlib.loads(permissions.read_bytes()):
        if entry.get("Command") == "CHMOD":
            for path in entry.get("Paths", []):
                child = home / path.lstrip("/")
                if child.exists():
                    child.chmod(int(entry["Argument"], 8))

    project.write_root(setup_done, b"", 0o644)
    project.write_root(mount / project.SETUP_SKIP, plistlib.dumps(
        {"SkipSetupItems": project.SETUP_SKIP_ITEMS}, fmt=plistlib.FMT_XML), 0o644)
    project.add_auto_login(mount, name, password)


def make_desktop_data_copy(source, output, os_image, identity, account):
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".desktop-data-") as directory:
        work = Path(directory)
        candidate = work / "data.apfs"
        subprocess.run(["cp", "--sparse=always", "--reflink=auto", source, candidate], check=True)
        candidate.chmod(0o600)
        with mounted(os_image, work / "os") as os_mount:
            with mounted(candidate, work / "data", writable=True) as data_mount:
                # Linux APFS derives statfs.f_fsid from the two halves of the
                # mounted volume's UUID. Verify the kernel's expected Data.
                low, high = struct.unpack("<QQ", identity.bytes)
                if os.statvfs(data_mount).f_fsid != (low ^ high):
                    raise ValueError("Data volume identity differs from the kernel's configured volume")
                provision_desktop_account(data_mount, os_mount / project.TEMPLATE, account)
        with output.with_suffix(output.suffix + ".apfsck.log").open("w") as log:
            subprocess.run(["apfsck", candidate], stdout=log, stderr=subprocess.STDOUT, check=True)
        candidate.replace(output)
    return dict(output=str(output), source=str(source), volume_uuid=str(identity).upper(),
                image_bytes=output.stat().st_size, direct_ufs_partition=True, skip_setup=True,
                account_created=True, auto_login=True, device_writes_performed=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--images-report", type=Path, default=ROOT / "evidence/macos-root-images.json")
    parser.add_argument("--system-image", type=Path, help="Read the same verified OS image from a local file or read-only virtual disk")
    parser.add_argument("--gib", type=int, default=32)
    parser.add_argument("--volume-uuid", type=uuid.UUID)
    parser.add_argument("--raw-apfs", action="store_true", help="Write a sparse APFS partition image for direct UFS boot")
    parser.add_argument("--desktop-data-source", type=Path,
                        help="Copy a direct UFS Data image, reading account JSON from standard input")
    args = parser.parse_args()
    if os.geteuid() != 0 or not 3 <= args.gib <= 1024:
        parser.error("run as root and select 3..1024 GiB")
    output = args.output.resolve()
    if output.exists():
        parser.error("refuse to overwrite an existing installation seed")
    records = json.loads(args.images_report.read_text())
    original = records["images"]["OS"]
    image = (args.system_image or ROOT / original["image"]).resolve()
    if image.is_block_device() and subprocess.check_output(["blockdev", "--getro", image], text=True).strip() != "1":
        raise SystemExit("The virtual System source disk must be read-only")
    if sha(image) != original["sha256"]:
        raise SystemExit("System image differs from the unchanged profile input")
    identity = args.volume_uuid or uuid.uuid4()
    output.parent.mkdir(parents=True, exist_ok=True)
    if args.desktop_data_source:
        source = args.desktop_data_source.resolve()
        if not args.raw_apfs or not args.volume_uuid or source.stat().st_size != args.gib << 30:
            parser.error("an existing Data copy requires raw APFS, its recorded volume UUID and its exact size")
        record = make_desktop_data_copy(source, output, image, identity, json.load(sys.stdin))
        record["os_profile"] = records["os_profile"]
        record["source_os_sha256"] = original["sha256"]
        output.with_suffix(output.suffix + ".json").write_text(json.dumps(record, indent=2) + "\n")
        print(json.dumps(record, indent=2))
        return
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".new-data-") as directory:
        work = Path(directory)
        scratch, seed = work / "scratch.raw", work / "seed.raw"
        format_image(scratch, 2 << 30, uuid.uuid4())
        # Format at the final logical size. No macOS-only resize operation is needed.
        format_image(seed, args.gib << 30, identity)
        with mounted(image, work / "os") as os_mount:
            if not (os_mount / "sbin/launchd").is_file() or not (os_mount / "usr/share/firmlinks").is_file():
                raise SystemExit("Input is not the selected macOS system volume")
            template = os_mount / project.TEMPLATE
            with mounted(scratch, work / "scratch", writable=True) as staged:
                copy_tree(template, staged)
                kept, linked = apply_links(staged)
                with mounted(seed, work / "seed", writable=True) as final:
                    copy_tree(staged, final)
        candidate = seed
        result = None
        if not args.raw_apfs:
            candidate = work / "data.dbr"
            result = packed_ramdisk.pack(seed, candidate)
            if result["bytes"] != args.gib << 30:
                raise SystemExit("Packed seed does not describe the requested final size")
        with (work / "apfsck.log").open("w") as log:
            subprocess.run(["apfsck", seed], stdout=log, stderr=subprocess.STDOUT, check=True)
        output.with_suffix(output.suffix + ".apfsck.log").write_bytes((work / "apfsck.log").read_bytes())
        candidate.replace(output)
    record = dict(os_profile=records["os_profile"], source_os_sha256=original["sha256"],
                  output=str(output), volume_uuid=str(identity).upper(), first_install=True,
                  preserve_for_future_builds=True, packed=result, image_bytes=args.gib << 30,
                  direct_ufs_partition=args.raw_apfs, copied_template_files=kept,
                  linked_template_files=linked, skip_setup=False, account_created=False,
                  unchanged_project_template_policy=True, device_writes_performed=False,
                  apple_apfs_mount_verified=False, desktop_verified=False,
                  metadata_limit="Linux APFS does not expose every BSD inode flag; native flag preservation remains unqualified.")
    output.with_suffix(output.suffix + ".json").write_text(json.dumps(record, indent=2) + "\n")
    print(json.dumps(record, indent=2))


if __name__ == "__main__":
    main()
