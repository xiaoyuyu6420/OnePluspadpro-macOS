#!/bin/sh
# Prepare a fresh file-backed iSC disk on a Mac using its own DiskManagement service.
# Run with: sh prepare_pad_isc_macos.sh [--output-dir EXISTING_DIRECTORY_IN_HOME] [--capacity-control]
set -eu
if [ "$(uname -s)" != Darwin ]; then echo 'This script requires macOS.' >&2; exit 2; fi
if ! command -v python3 >/dev/null || ! python3 -c 'import sys; assert sys.version_info >= (3, 8)' >/dev/null; then
    echo 'Python 3.8+ is required. Apple Command Line Tools or an existing Python 3 installation can provide it.' >&2
    exit 2
fi
exec python3 - "$@" <<'PY'
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import pwd
import re
import stat
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zlib

HDI = "/usr/bin/hdiutil"
DISK = "/usr/sbin/diskutil"
SERIAL = "!!!!!!!!"
ISC = uuid.UUID("69646961-6700-11aa-aa11-00306543ecac")
MIB = 1 << 20
ROLES = (("xART", "X", "xart"), ("iSCPreboot", "B", "preboot"), ("Hardware", "H", "hardware"))
WHOLE = re.compile(r"disk[1-9][0-9]*\Z")

def require(condition, reason):
    if not condition:
        raise ValueError(reason)

def save(path, value):
    with path.open("x", encoding="utf-8") as out:
        json.dump(value, out, indent=2)
        out.write("\n")

def sha(path):
    h = hashlib.sha256()
    with path.open("rb") as file:
        for chunk in iter(lambda: file.read(MIB), b""):
            h.update(chunk)
    return h.hexdigest()

class AppleCommandError(Exception):
    pass

def command(args, *, log=None, as_plist=False):
    run = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=180)
    if log is not None:
        save(log.with_suffix(".command.json"), {"argv": args, "exit_code": run.returncode})
        log.with_suffix(".stdout").write_bytes(run.stdout)
        log.with_suffix(".stderr").write_bytes(run.stderr)
    if run.returncode:
        msg = (run.stderr + b"\n" + run.stdout).decode("utf-8", "replace").strip()
        raise AppleCommandError(f"{Path(args[0]).name} {args[1]} returned {run.returncode}: {msg}")
    return plistlib.loads(run.stdout) if as_plist else run.stdout

def new_disk(path, mib):
    # Build only the standard partition map in an exclusive new regular file.
    # APFS container and role volumes are subsequently formatted by Apple.
    sector = 512
    sectors = mib * MIB // sector
    first, limit = MIB // sector, sectors - MIB // sector
    unique = uuid.uuid4()
    part = struct.pack("<16s16sQQQ72s", ISC.bytes_le, unique.bytes_le, first, limit-1, 0,
                       "iBootSystemContainer".encode("utf-16le"))
    entries = part.ljust(128 * 128, b"\0")
    disk_guid = uuid.uuid4().bytes_le
    def header(self_lba, other, table):
        h = bytearray(sector)
        struct.pack_into("<8sIIIIQQQQ16sQIII", h, 0, b"EFI PART", 0x10000, 92, 0, 0,
                         self_lba, other, 34, sectors-34, disk_guid, table,
                         128, 128, zlib.crc32(entries))
        struct.pack_into("<I", h, 16, zlib.crc32(h[:92]))
        return bytes(h)
    mbr = bytearray(sector)
    struct.pack_into("<B3sB3sII", mbr, 446, 0, b"\x00\x02\x00", 0xee, b"\xff"*3, 1, sectors-1)
    mbr[510:512] = b"\x55\xaa"
    prefix = bytes(mbr) + header(1, sectors-1, 2) + entries
    suffix = entries + header(sectors-1, 1, sectors-33)
    with path.open("xb") as out:
        out.truncate(mib*MIB)
        out.write(prefix)
        out.seek(-len(suffix), os.SEEK_END)
        out.write(suffix)
        out.flush()
        os.fsync(out.fileno())
    return unique, first*sector, (limit-first)*sector, prefix, suffix

def entity_ids(plist):
    return [s["dev-entry"][5:] for s in plist.get("system-entities", [])
            if s.get("dev-entry", "").startswith("/dev/")]

class Image:
    def __init__(self, folder, mib):
        self.folder = folder
        self.path = folder / "isc.raw"
        self.size = mib*MIB
        self.uid, self.offset, self.length, self.prefix, self.suffix = new_disk(self.path, mib)
        self.identity = self.path.stat()
        self.whole = None
        self.container_uuid = None

    def own_file(self):
        s = self.path.lstat()
        require(stat.S_ISREG(s.st_mode) and s.st_nlink == 1 and s.st_uid == os.getuid()
                and (s.st_dev, s.st_ino, s.st_size) ==
                (self.identity.st_dev, self.identity.st_ino, self.size), "image file identity changed")

    def backing_whole(self):
        self.own_file()
        images = command([HDI,"info","-plist"],as_plist=True).get("images", [])
        matches = [im for im in images if im.get("image-path") and
                   Path(im["image-path"]).resolve() == self.path]
        require(len(matches) == 1, "new image is not uniquely attached")
        disks = [d for d in entity_ids(matches[0]) if WHOLE.fullmatch(d)]
        # APFS may separately synthesize another whole disk after the container is created.
        require(self.whole in disks, "original attachment and current image association differ")
        info = command([DISK,"info","-plist",self.whole],as_plist=True)
        require(info.get("DeviceIdentifier") == self.whole and info.get("WholeDisk", info.get("Whole")) is True
                and info.get("TotalSize",info.get("Size")) == self.size
                and (info.get("VirtualOrPhysical") == "Virtual" or info.get("BusProtocol") == "Disk Image"),
                "backing device is not the original virtual disk with the expected size")

    def store(self):
        self.backing_whole()
        part = self.whole + "s1"
        d = command([DISK,"info","-plist",part],as_plist=True)
        require(d.get("DeviceIdentifier") == part and d.get("ParentWholeDisk") == self.whole
                and d.get("WholeDisk",d.get("Whole")) is False and d.get("PartitionMapPartitionOffset") == self.offset
                and d.get("TotalSize",d.get("Size")) == self.length
                and str(d.get("DiskUUID","")).lower() == str(self.uid),
                "physical store differs from the partition created in this image")
        require(str(d.get("Content","")).lower() in ("apple_apfs_isc",str(ISC)),
                "diskutil does not identify this image partition as iSC")
        return part

    def container(self):
        part = self.store()
        # Keep inventories of other attached devices out of the output.
        inventory = command([DISK,"apfs","list","-plist"],as_plist=True)
        hits = [c for c in inventory.get("Containers",[]) if
                [s.get("DeviceIdentifier") for s in c.get("PhysicalStores",[])] == [part]]
        require(len(hits) == 1, "expected exactly one APFS container backed solely by the image partition")
        container = hits[0]
        ident = str(uuid.UUID(container["APFSContainerUUID"]))
        require(WHOLE.fullmatch(container["ContainerReference"]) and container["ContainerReference"] != self.whole,
                "unexpected synthesized container device")
        require(self.container_uuid is None or ident == self.container_uuid, "APFS container UUID changed")
        self.container_uuid = ident
        return container

    @staticmethod
    def topology(container):
        return sorted((v.get("Name"),tuple(str(r).lower() for r in v.get("Roles",[])))
                      for v in container.get("Volumes",[]))

    def verify_gpt(self):
        self.own_file()
        with self.path.open("rb") as image:
            require(image.read(len(self.prefix)) == self.prefix, "final primary GPT differs")
            image.seek(-len(self.suffix),os.SEEK_END)
            require(image.read(len(self.suffix)) == self.suffix, "final backup GPT differs")
            image.seek(self.offset + 32)
            require(image.read(4) == b"NXSB", "Apple did not format the selected partition with APFS")

    def run(self):
        self.own_file()
        attached = command([HDI,"attach","-nomount","-plist","-imagekey","diskimage-class=CRawDiskImage",
                            str(self.path)], log=self.folder/"01-attach", as_plist=True)
        primary = [d for d in entity_ids(attached) if WHOLE.fullmatch(d)]
        require(len(primary) == 1 and primary[0]+"s1" in entity_ids(attached),
                "the new blank GPT attachment did not return one virtual disk and its single partition")
        self.whole = primary[0]
        try:
            part = self.store()  # Recheck identity immediately before every write.
            # diskutil createContainer changes the surrounding GPT type to regular APFS.
            # Format only our existing iSC partition with the native container-only mode.
            command(["/sbin/newfs_apfs","-C","/dev/r"+part],log=self.folder/"02-create-container")
            self.backing_whole()
            command([HDI,"detach","/dev/"+self.whole],log=self.folder/"02-detach-formatted")
            attached = command([HDI,"attach","-nomount","-plist","-imagekey","diskimage-class=CRawDiskImage",
                                str(self.path)], log=self.folder/"02-attach-formatted", as_plist=True)
            stores = [d for d in entity_ids(attached) if WHOLE.fullmatch(d) and d+"s1" in entity_ids(attached)
                      and command([DISK,"info","-plist",d],as_plist=True).get("Content") == "GUID_partition_scheme"]
            require(len(stores) == 1, "could not identify the reattached GPT")
            self.whole = stores[0]
            part = self.store()
            expected = []
            for n,(name,code,role) in enumerate(ROLES,3):
                c = self.container()
                require(self.topology(c) == sorted(expected), "unexpected volumes before native role creation")
                command([DISK,"apfs","addVolume",c["ContainerReference"],"APFS",name,"-role",code,"-nomount"],
                        log=self.folder/f"0{n}-add-{name}")
                expected.append((name,(role,)))
            c = self.container()
            require(self.topology(c) == sorted(expected), "Apple did not publish exactly the three requested roles")
            volumes = c.get("Volumes",[])
            require(len({uuid.UUID(v["APFSVolumeUUID"]) for v in volumes}) == 3, "duplicate APFS volume identity")
            role_path = self.folder/"roles.plist"
            raw = command([DISK,"apfs","list","-plist",c["ContainerReference"]])
            rows = plistlib.loads(raw).get("Containers",[])
            require(len(rows) == 1 and str(uuid.UUID(rows[0]["APFSContainerUUID"])) == self.container_uuid
                    and rows[0]["ContainerReference"] == c["ContainerReference"]
                    and [s["DeviceIdentifier"] for s in rows[0]["PhysicalStores"]] == [part]
                    and self.topology(rows[0]) == sorted(expected)
                    and {uuid.UUID(v["APFSVolumeUUID"]) for v in rows[0]["Volumes"]} ==
                        {uuid.UUID(v["APFSVolumeUUID"]) for v in volumes},
                    "targeted diskutil APFS role or volume identity changed")
            with role_path.open("xb") as f:
                f.write(raw)
        finally:
            # Never detach an identifier after losing the link to our regular file.
            self.backing_whole()
            command([HDI,"detach","/dev/"+self.whole],log=self.folder/"07-detach")
        self.verify_gpt()
        return {"serial":SERIAL,"image_sha256":sha(self.path),"container_uuid":self.container_uuid,
                "role_record_sha256":sha(role_path),"image_bytes":self.size,
                "logical_sector_bytes":512,"partition_offset":self.offset,"partition_bytes":self.length,
                "role_record":role_path.name,"image":self.path.name,
                "hardware_anti_replay_verified":False}

parser = argparse.ArgumentParser(description="Provision new, private disk images with the Mac's own APFS tools.")
home = Path(pwd.getpwuid(os.getuid()).pw_dir).resolve()
parser.add_argument("--output-dir",type=Path,default=home,help="existing output parent under your home directory")
parser.add_argument("--capacity-control",action="store_true",help="if native tools report a size limit, compare fresh 619, 1024 and 2048 MiB images")
opts = parser.parse_args()
parent = opts.output_dir.expanduser().resolve()
require(parent.is_dir() and (parent == home or home in parent.parents), "output parent must be an existing directory under your home")
os.umask(0o077)
root = Path(tempfile.mkdtemp(prefix="opd2404-isc-",dir=str(parent))).resolve()
print(f"Outputs: {root}",flush=True)
command(["/usr/bin/sw_vers"],log=root/"macos-version")
capacities = [500,619,1024,2048] if opts.capacity_control else [500]
for mib in capacities:
    folder = root/f"{mib}MiB"
    folder.mkdir(mode=0o700)
    portable = mib*MIB <= 620*MIB-4096
    try:
        receipt = Image(folder,mib).run()
        receipt["within_tablet_image_limit"] = portable
        save(folder/("provisioning.json" if portable else "capacity-control.json"),receipt)
        print(f"{mib} MiB: native role creation verified in {folder}",flush=True)
        if portable:
            sys.exit(0)
        # A working 1 GiB image already disproves a need for more than 1 GiB.
        sys.exit("Larger host control succeeded; no size-compatible tablet image was created.")
    except Exception as error:
        save(folder/"failure.json",{"serial":SERIAL,"capacity_mib":mib,"error":str(error)})
        print(f"{mib} MiB: {error}",file=sys.stderr,flush=True)
        size_failure = isinstance(error,AppleCommandError) and re.search(
            r"not enough (free )?(disk )?space|insufficient (disk )?space|too small|not large enough|"
            r"minimum (disk |container )?size|must be at least|no space left",str(error),re.I)
        if not size_failure:
            break
sys.exit("No size-compatible image was provisioned; the original tool diagnostics are in the output directory.")
PY
