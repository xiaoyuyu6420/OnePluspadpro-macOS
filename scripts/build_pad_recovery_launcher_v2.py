#!/usr/bin/env python3
"""Build the OPD2404 recovery launcher (v2) that lets Android start macOS once.

The reference unit boots macOS from `recovery_a` without a computer. Its launcher is an
Android boot image with a **version 2 header**: that header still carries the
`recovery_dtbo` and `dtb` fields, which OPD2404's abl_a LinuxLoader checks in
`GetDtboImg()` before accepting a recovery image. A version 4 header (what OrangeFox
uses) has neither field, so it drops to Fastboot.

Layout produced here, following evidence/remote-boot-opd2404.json:

    page 0            version 2 header (1660 bytes)
    page 1            carrier kernel section: gzip(BootShim + UEFI firmware volume)
                      followed by the composed board DTB that the shim looks for
    next page         stock dtbo_a table (6,206,228 bytes, magic 0xd7b7ab1e)
    next page         stock SoC DTBs from vendor_boot_a (8 FDTs, 4,017,487 bytes)
    ...               zero padding up to the stock recovery AVB payload offset
    vbmeta_offset     the stock recovery vbmeta blob, unchanged
    end               the stock recovery AVB footer, unchanged

The image is exactly 100 MiB, the recovery partition size. The copied vbmeta does not
describe this image; the bootloader is unlocked (verified boot state "orange") and
tolerates that, exactly as it tolerates OrangeFox's own test-key signature.
"""

import argparse
import hashlib
import json
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCAL = ROOT / 'out/caihong-12g'
PAGE = 4096
IMAGE_BYTES = 104857600
HEADER_V2_BYTES = 1660
STOCK_RECOVERY_SHA256 = '329fe065b099d1072c8425e572699f3fba6c2fca26c29bbf8a0753808646ee66'

# arm64 Android conventional load addresses (base 0x80000000 plus mkbootimg offsets).
KERNEL_ADDR = 0x80008000
RAMDISK_ADDR = 0x81000000
SECOND_ADDR = 0x80F00000
TAGS_ADDR = 0x80000100
DTB_ADDR = 0x81F00000


def digest(data):
    return hashlib.sha256(data).hexdigest()


def file_digest(path):
    with path.open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def relative(path):
    try:
        return str(path.relative_to(ROOT)).replace('\\', '/')
    except ValueError:
        return str(path)


def page_align(size):
    return (size + PAGE - 1) // PAGE * PAGE


def boot_v4(image):
    """Return the version 4 fields this builder needs from the UEFI carrier."""
    magic, kernel, ramdisk, os_version, header_size = struct.unpack_from('<8sIIII', image, 0)
    version, = struct.unpack_from('<I', image, 40)
    if magic != b'ANDROID!' or version != 4 or header_size != 1584 or len(image) < PAGE:
        raise ValueError('the carrier is not a version 4 Android boot image')
    cmdline = image[44:44 + 1536].split(b'\0', 1)[0]
    if PAGE + page_align(kernel) > len(image):
        raise ValueError('the carrier kernel section is truncated')
    return dict(kernel_bytes=kernel, ramdisk_bytes=ramdisk, os_version=os_version, cmdline=cmdline)


def split_kernel(carrier, kernel_bytes):
    """Split the carrier kernel section into its gzip member, entry and appended DTB."""
    padded = page_align(kernel_bytes)
    section = carrier[PAGE:PAGE + padded]
    if len(section) != padded:
        raise ValueError('the carrier kernel section is truncated')
    stream = carrier[PAGE:PAGE + kernel_bytes]
    inflater = zlib.decompressobj(31)
    entry = inflater.decompress(stream)
    member = kernel_bytes - len(inflater.unused_data)
    appended = inflater.unused_data
    total = struct.unpack_from('>I', appended, 4)[0] if appended[:4] == b'\xd0\x0d\xfe\xed' else 0
    if not (member and entry and total and len(appended) >= total and not appended[total:].strip(b'\0')):
        raise ValueError('the carrier kernel section is not a gzip member followed by one DTB')
    if entry[:4] != b'\x81\x03\x00\x10' or entry[56:60] != b'ARMd':
        raise ValueError('the carrier entry lacks the arm64 Linux image header the bootloader checks')
    return section, member, entry, appended[:total]


def fdt_blob(data, expected):
    """Return the concatenated FDT blob after checking every tree size and count."""
    trees = 0
    offset = 0
    while offset < len(data):
        if data[offset:offset + 4] != b'\xd0\x0d\xfe\xed':
            raise ValueError(f'the stock DTB blob has a gap at byte {offset}')
        total = struct.unpack_from('>I', data, offset + 4)[0]
        if total == 0 or offset + total > len(data):
            raise ValueError('a DTB tree exceeds the stock blob')
        trees += 1
        offset += total
    if trees != expected:
        raise ValueError(f'the stock DTB blob is not {expected} contiguous FDTs')
    return data


def dtbo_table(data):
    """Return the first dtbo table (the partition may carry trailing data)."""
    magic, total = struct.unpack_from('>II', data, 0)
    if magic != 0xD7B7AB1E:
        raise ValueError('the stock dtbo_a does not start with a dtbo table')
    if total <= 32 or total > len(data):
        raise ValueError('the stock dtbo table size is invalid')
    return data[:total], dict(total=total)


def avb_footer(image):
    """Return the stock recovery AVB footer fields and its vbmeta blob."""
    magic, major, minor, original, offset, size = struct.unpack_from('>4sIIQQQ', image, len(image) - 64)
    if magic != b'AVBf' or not (0 < original <= offset and 0 < size and offset + size <= len(image) - 64):
        raise ValueError('the stock recovery has no usable AVB footer')
    if image[original:offset].strip(b'\0') or image[offset + size:-64].strip(b'\0'):
        raise ValueError('the stock recovery AVB padding is not zero')
    return dict(original_bytes=original, vbmeta_offset=offset, vbmeta_bytes=size,
                vbmeta_sha256=digest(image[offset:offset + size]), version=f'{major}.{minor}',
                blob=image[offset:offset + size], footer=image[-64:])


def assemble(carrier, recovery):
    """Return the launcher image and the record of how its parts were placed."""
    carrier_header = boot_v4(carrier)
    if carrier_header['ramdisk_bytes']:
        raise ValueError('the carrier must have no ramdisk')
    section, member, entry, appended = split_kernel(carrier, carrier_header['kernel_bytes'])
    avb = avb_footer(recovery)
    return carrier_header, section, member, entry, appended, avb


def build(carrier, recovery, dtbo_partition, soc_dtbs, board_dtb_sha256, trees=8):
    """Return the launcher image and the record of how its parts were placed."""
    carrier_header, section, member, entry, appended, avb = assemble(carrier, recovery)
    if digest(appended) != board_dtb_sha256:
        raise ValueError('the carrier appended DTB differs from the recorded board DTB')
    dtbo, dtbo_info = dtbo_table(dtbo_partition)
    soc = fdt_blob(soc_dtbs, trees)

    kernel_offset = PAGE
    dtbo_offset = page_align(kernel_offset + len(section))
    dtb_offset = page_align(dtbo_offset + len(dtbo))
    content_end = page_align(dtb_offset + len(soc))
    if content_end > avb['vbmeta_offset']:
        raise ValueError('launcher content does not fit before the stock recovery vbmeta')

    image = bytearray(IMAGE_BYTES)
    struct.pack_into('<8sIIIIIIIIII', image, 0, b'ANDROID!', carrier_header['kernel_bytes'], KERNEL_ADDR,
                     0, RAMDISK_ADDR, 0, SECOND_ADDR, TAGS_ADDR, PAGE, 2, carrier_header['os_version'])
    image[48:64] = b'caihong-launcher'
    image[64:576] = carrier_header['cmdline'].ljust(512, b'\0')
    image[576:608] = hashlib.sha1(section + dtbo).digest().ljust(32, b'\0')
    struct.pack_into('<IQI', image, 1632, len(dtbo), dtbo_offset, HEADER_V2_BYTES)
    struct.pack_into('<IQ', image, 1648, len(soc), DTB_ADDR)
    image[kernel_offset:kernel_offset + len(section)] = section
    image[dtbo_offset:dtbo_offset + len(dtbo)] = dtbo
    image[dtb_offset:dtb_offset + len(soc)] = soc
    image[avb['vbmeta_offset']:avb['vbmeta_offset'] + avb['vbmeta_bytes']] = avb['blob']
    image[-64:] = avb['footer']

    if len(image) != IMAGE_BYTES:
        raise ValueError(f'the assembled image is {len(image)} bytes, not {IMAGE_BYTES}')
    return bytes(image), dict(
        kernel=dict(bytes=carrier_header['kernel_bytes'], section_bytes=len(section),
                    gzip_member_bytes=member, entry_bytes=len(entry),
                    entry_sha256=digest(entry), appended_dtb_bytes=len(appended),
                    appended_dtb_sha256=digest(appended), offset=kernel_offset),
        recovery_dtbo=dict(bytes=len(dtbo), offset=dtbo_offset, sha256=digest(dtbo), **dtbo_info),
        dtb=dict(bytes=len(soc), offset=dtb_offset, sha256=digest(soc), trees=trees, addr=hex(DTB_ADDR)),
        address=dict(kernel=hex(KERNEL_ADDR), ramdisk=hex(RAMDISK_ADDR), second=hex(SECOND_ADDR),
                     tags=hex(TAGS_ADDR), dtb=hex(DTB_ADDR)),
        header=dict(version=2, header_size=HEADER_V2_BYTES, page_size=PAGE,
                    kernel_bytes=carrier_header['kernel_bytes'], ramdisk_bytes=0,
                    os_version=hex(carrier_header['os_version'])),
        avb=dict(original_bytes=avb['original_bytes'], vbmeta_offset=avb['vbmeta_offset'],
                 vbmeta_bytes=avb['vbmeta_bytes'], vbmeta_sha256=avb['vbmeta_sha256'],
                 footer_version=avb['version']),
        content_end_bytes=content_end)


def check(image, carrier, recovery, dtbo_partition, soc_dtbs):
    """Read the built image back independently of how it was assembled."""
    magic, kernel_size, kernel_addr, ramdisk = struct.unpack_from('<8sIII', image, 0)
    page_size, version, os_version = struct.unpack_from('<III', image, 36)
    rdtbo_size, rdtbo_offset, header_size = struct.unpack_from('<IQI', image, 1632)
    dtb_size, dtb_addr = struct.unpack_from('<IQ', image, 1648)
    carrier_header = boot_v4(carrier)
    section, _, entry, appended = split_kernel(carrier, carrier_header['kernel_bytes'])
    dtbo, _ = dtbo_table(dtbo_partition)
    if (magic, kernel_size, ramdisk, page_size, version, header_size) != (
            b'ANDROID!', carrier_header['kernel_bytes'], 0, PAGE, 2, HEADER_V2_BYTES):
        raise SystemExit('the built header does not read back as a version 2 boot image')
    if (kernel_addr, dtb_addr) != (KERNEL_ADDR, DTB_ADDR):
        raise SystemExit('the built load addresses do not read back')
    if (rdtbo_size, rdtbo_offset) != (len(dtbo), page_align(PAGE + len(section))):
        raise SystemExit('the built recovery_dtbo fields do not read back')
    if dtb_size != len(soc_dtbs):
        raise SystemExit('the built dtb size does not read back')
    if image[PAGE:PAGE + len(section)] != section:
        raise SystemExit('the built kernel section does not read back')
    if image[rdtbo_offset:rdtbo_offset + rdtbo_size] != dtbo:
        raise SystemExit('the built recovery_dtbo does not read back')
    start = page_align(rdtbo_offset + rdtbo_size)
    if image[start:start + dtb_size] != soc_dtbs:
        raise SystemExit('the built dtb does not read back')
    if len(image) != IMAGE_BYTES:
        raise SystemExit('the built image is not 100 MiB')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--carrier', type=Path, default=LOCAL / 'uefi/ufs-desktop/boot.img')
    parser.add_argument('--recovery', type=Path,
                        default=LOCAL / 'recovery/OPD2404_16.0.5.1201_CN01-stock-recovery.img')
    parser.add_argument('--dtbo', type=Path, default=ROOT / 'private/caihong-12g/stock-boot/dtbo_a.img')
    parser.add_argument('--soc-dtbs', type=Path,
                        default=ROOT / 'private/caihong-12g/stock-boot/vendor_boot_a.dtb')
    parser.add_argument('--dtb-trees', type=int, default=8)
    parser.add_argument('--output', type=Path, default=LOCAL / 'recovery/launcher-v2.img')
    parser.add_argument('--force', action='store_true', help='replace an existing launcher image')
    opts = parser.parse_args()

    record = json.loads(opts.carrier.with_name('boot.json').read_text())
    carrier = opts.carrier.read_bytes()
    recovery = opts.recovery.read_bytes()
    dtbo_partition = opts.dtbo.read_bytes()
    soc_dtbs = opts.soc_dtbs.read_bytes()
    if file_digest(opts.carrier) != record['image_sha256'] or len(carrier) != record['image_bytes']:
        raise SystemExit('the carrier differs from its board record')
    if len(recovery) != IMAGE_BYTES or file_digest(opts.recovery) != STOCK_RECOVERY_SHA256:
        raise SystemExit('the stock recovery is not the recorded OPD2404_16.0.5.1201 image')
    image, parts = build(carrier, recovery, dtbo_partition, soc_dtbs, record['dtb_sha256'], opts.dtb_trees)
    check(image, carrier, recovery, dtbo_partition, soc_dtbs)
    if opts.output.exists() and not opts.force:
        raise SystemExit(f'{opts.output} exists; pass --force to replace it')
    opts.output.parent.mkdir(parents=True, exist_ok=True)
    opts.output.write_bytes(image)
    if file_digest(opts.output) != digest(image):
        raise SystemExit('the written launcher does not read back')
    report = dict(serial='!!!!!!!!', image=relative(opts.output), image_bytes=len(image),
                  image_sha256=digest(image),
                  carrier=dict(path=relative(opts.carrier), sha256=record['image_sha256']),
                  stock_recovery=dict(path=relative(opts.recovery), sha256=file_digest(opts.recovery)),
                  dtbo=dict(path=relative(opts.dtbo), sha256=file_digest(opts.dtbo)),
                  soc_dtbs=dict(path=relative(opts.soc_dtbs), sha256=file_digest(opts.soc_dtbs)),
                  boot_partition='recovery_a', target='/dev/block/sde28',
                  restoration='OrangeFox is written back by the Android boot hook, or by fastboot flash recovery_a',
                  **parts)
    opts.output.with_suffix('.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(dict(image=report['image'], sha256=report['image_sha256'], bytes=len(image),
                          kernel=parts['kernel']['bytes'], dtbo=parts['recovery_dtbo']['bytes'],
                          dtb=parts['dtb']['bytes'], content_end=parts['content_end_bytes']), indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
