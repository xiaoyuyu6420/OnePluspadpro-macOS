#!/usr/bin/env python3
"""Build the OPD2404 recovery launcher: the verified UEFI carrier inside the OrangeFox recovery layout.

Starting macOS with `fastboot boot` needs a computer on every boot. The device bootloader also
boots whatever image is written to `recovery_a`, so the launcher keeps the header and AVB footer of
the OrangeFox image that already boots on this tablet and replaces its ramdisk with the carrier's
kernel section: the gzip firmware entry followed by the appended stock DTB. The bootloader is
unlocked, and the copied vbmeta does not describe the launcher, exactly as OrangeFox's own test-key
signature is not the OEM's. The firmware entry is the one recorded for `fastboot boot`; only the
Android image container differs. OrangeFox is restored afterwards by the launcher firmware or by
`fastboot flash recovery_a`.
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
RECOVERY_BYTES = 104857600


def digest(data):
    return hashlib.sha256(data).hexdigest()


def file_digest(path):
    with path.open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def relative(path):
    return str(path.relative_to(ROOT)).replace('\\', '/')


def header(image):
    """Return the Android boot image version 3/4 fields this builder relies on."""
    magic, kernel, ramdisk, os_version, size = struct.unpack_from('<8sIIII', image, 0)
    version, = struct.unpack_from('<I', image, 40)
    if magic != b'ANDROID!' or size != 1584 or version != 4 or len(image) < PAGE:
        raise ValueError('Not a complete Android boot image with a version 4 header')
    return dict(kernel_bytes=kernel, ramdisk_bytes=ramdisk, os_version=os_version, header_size=size, version=version)


def kernel_section(image):
    """Return a boot image's kernel section including its page padding."""
    size = header(image)['kernel_bytes']
    padded = (size + PAGE - 1) // PAGE * PAGE
    section = image[PAGE:PAGE + padded]
    if len(section) != padded:
        raise ValueError('The kernel section is truncated')
    return size, section


def split_kernel(section):
    """Split a carrier kernel section into its gzip member, the entry image and the appended DTB."""
    inflater = zlib.decompressobj(31)
    entry = inflater.decompress(section)
    member = len(section) - len(inflater.unused_data)
    appended = inflater.unused_data
    total = struct.unpack_from('>I', appended, 4)[0] if appended[:4] == b'\xd0\x0d\xfe\xed' else 0
    if not (member and entry and total and len(appended) >= total and not appended[total:].strip(b'\0')):
        raise ValueError('The carrier kernel section is not a gzip member followed by one DTB')
    return member, entry, appended[:total]


def footer_of(image):
    """Return the AVB footer location of a complete recovery image."""
    magic, major, minor, original, offset, size = struct.unpack_from('>4sIIQQQ', image, len(image) - 64)
    if magic != b'AVBf' or not (0 < original <= offset and 0 < size and offset + size <= len(image) - 64):
        raise ValueError('The recovery template has no usable AVB footer')
    if image[original:offset].strip(b'\0') or image[offset + size:-64].strip(b'\0'):
        raise ValueError('The recovery template padding is not zero')
    return dict(original_bytes=original, vbmeta_offset=offset, vbmeta_bytes=size,
                vbmeta_sha256=digest(image[offset:offset + size]), version=f'{major}.{minor}')


def build(carrier, template, keep_footer):
    """Return the launcher image and the record of how its parts were placed."""
    carrier_header, template_header = header(carrier), header(template)
    if carrier_header['ramdisk_bytes'] or template_header['ramdisk_bytes'] == 0 or len(template) != RECOVERY_BYTES:
        raise ValueError('The carrier must have no ramdisk and the template must be the complete recovery image')
    kernel_bytes, section = kernel_section(carrier)
    member, entry, dtb = split_kernel(section)
    if entry[:4] != b'\x81\x03\x00\x10' or entry[56:60] != b'ARMd':
        raise ValueError('The carrier entry lacks the arm64 Linux image header the bootloader checks')
    footer = footer_of(template) if keep_footer else None
    limit = footer['original_bytes'] if footer else RECOVERY_BYTES
    if PAGE + len(section) > limit:
        raise ValueError('The carrier kernel section does not fit before the template vbmeta')
    image = bytearray(template if keep_footer else RECOVERY_BYTES)
    image[:PAGE] = template[:PAGE]
    struct.pack_into('<II', image, 8, kernel_bytes, 0)
    image[PAGE:limit] = section + bytes(limit - PAGE - len(section))
    parts = dict(carrier_kernel_bytes=kernel_bytes, section_bytes=len(section), section_sha256=digest(section),
                 gzip_member_bytes=member, entry_bytes=len(entry), entry_sha256=digest(entry),
                 dtb_bytes=len(dtb), dtb_sha256=digest(dtb), footer=footer)
    return bytes(image), parts


def check(image, carrier, template, keep_footer):
    """Read the built image back independently of how it was assembled."""
    result = header(image)
    kernel_bytes, section = kernel_section(carrier)
    footer = footer_of(template) if keep_footer else None
    limit = footer['original_bytes'] if footer else RECOVERY_BYTES
    if (result['kernel_bytes'], result['ramdisk_bytes']) != (kernel_bytes, 0) or len(image) != RECOVERY_BYTES:
        raise SystemExit('The built launcher header does not read back as built')
    if image[PAGE:PAGE + len(section)] != section or image[PAGE + len(section):limit].strip(b'\0'):
        raise SystemExit('The built launcher kernel section does not read back as built')
    if footer:
        start, stop = footer['vbmeta_offset'], footer['vbmeta_offset'] + footer['vbmeta_bytes']
        if (image[limit:start].strip(b'\0') or image[start:stop] != template[start:stop]
                or image[-64:] != template[-64:]):
            raise SystemExit('The built launcher footer differs from the template')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--carrier', type=Path, default=LOCAL / 'uefi/ufs-desktop/boot.img')
    parser.add_argument('--template', type=Path, default=LOCAL / 'recovery/OrangeFox-R12.0-Unofficial-caihong.img')
    parser.add_argument('--output', type=Path, default=LOCAL / 'recovery/launcher.img')
    parser.add_argument('--footer', choices=('orangefox', 'none'), default='orangefox',
                        help='Keep the template vbmeta and footer, or write zeros after the kernel')
    parser.add_argument('--force', action='store_true', help='Replace an existing launcher image')
    opts = parser.parse_args()
    record = json.loads(opts.carrier.with_name('boot.json').read_text())
    installed = json.loads((ROOT / 'private/caihong-12g/recovery-persistence.json').read_text())
    carrier, template = opts.carrier.read_bytes(), opts.template.read_bytes()
    if file_digest(opts.carrier) != record['image_sha256'] or len(carrier) != record['image_bytes']:
        raise SystemExit('The carrier differs from its board record')
    if file_digest(opts.template) != installed['recovery_a_readback']:
        raise SystemExit('The OrangeFox template is not the image read back from this tablet')
    keep_footer = opts.footer == 'orangefox'
    image, parts = build(carrier, template, keep_footer)
    check(image, carrier, template, keep_footer)
    if parts['dtb_sha256'] != record['dtb_sha256']:
        raise SystemExit('The appended DTB differs from the carrier record')
    if opts.output.exists() and not opts.force:
        raise SystemExit(f'{opts.output} exists; pass --force to replace it')
    opts.output.parent.mkdir(parents=True, exist_ok=True)
    opts.output.write_bytes(image)
    if file_digest(opts.output) != digest(image):
        raise SystemExit('The written launcher does not read back')
    report = dict(serial=record['bound_serial'], image=relative(opts.output), image_bytes=len(image),
                  image_sha256=digest(image), footer=opts.footer,
                  carrier=dict(path=relative(opts.carrier), sha256=record['image_sha256'],
                               fd_sha256=record['fd_sha256']),
                  template=dict(path=relative(opts.template), sha256=installed['recovery_a_readback'],
                                kernel_bytes=header(template)['kernel_bytes'],
                                ramdisk_bytes=header(template)['ramdisk_bytes']),
                  header=dict(version=4, header_size=header(image)['header_size'],
                              kernel_bytes=header(image)['kernel_bytes'], ramdisk_bytes=0,
                              os_version=hex(header(image)['os_version'])),
                  kernel=parts, boot_partition='recovery_a', target='/dev/block/sde28',
                  restoration='OrangeFox is written back by the launcher firmware, or by fastboot flash recovery_a')
    opts.output.with_suffix('.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(dict(image=report['image'], sha256=report['image_sha256'], bytes=len(image),
                          kernel=parts['carrier_kernel_bytes'], entry=parts['entry_bytes'],
                          dtb=parts['dtb_bytes'], footer=opts.footer), indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
