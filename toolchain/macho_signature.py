"""Inspect the actual thin arm64e executable and every ad-hoc code hash."""
import hashlib
import struct


def inspect(path, identifier="org.unixnu.apfs_boot_util", subtypes=(0x80000002,)):
    data = path.read_bytes()
    magic, cpu, subtype, kind, count, size, flags, _ = struct.unpack_from("<8I", data)
    if (magic, cpu, kind) != (0xFEEDFACF, 0x100000C, 2) or subtype not in subtypes:
        raise ValueError("Require a stable-ABI arm64e MH_EXECUTE")
    at, signature, dylibs, deployment = 32, None, [], None
    for _ in range(count):
        command, length = struct.unpack_from("<II", data, at)
        if length < 8 or at + length > 32 + size:
            raise ValueError("Invalid Mach-O load command")
        if command == 0x1D:
            signature = struct.unpack_from("<II", data, at + 8)
        if command == 0x32:
            deployment = struct.unpack_from("<III", data, at + 8)
        if command == 0xC:
            name = at + struct.unpack_from("<I", data, at + 8)[0]
            dylibs.append(data[name:data.index(b"\0", name, at + length)].decode())
        at += length
    if dylibs != ["/usr/lib/libSystem.B.dylib"] or deployment is None or deployment[:2] != (1, 27 << 16):
        raise ValueError("Unexpected original library dependency or macOS deployment")
    if signature is None:
        raise ValueError("Executable has no real code signature")
    offset, size = signature
    encoded = data[offset:offset + size]
    magic, length, count = struct.unpack_from(">III", encoded)
    if magic != 0xFADE0CC0 or length > len(encoded) or 12 + count * 8 > length:
        raise ValueError("Invalid signature superblob")
    blobs = {}
    for index in range(count):
        slot, position = struct.unpack_from(">II", encoded, 12 + index * 8)
        blob_length = struct.unpack_from(">I", encoded, position + 4)[0]
        if position + blob_length > length or slot in blobs:
            raise ValueError("Invalid signature blob bounds")
        blobs[slot] = encoded[position:position + blob_length]
    cd = blobs[0]
    magic, length, version, flags, hashes, identity, special, slots, limit = struct.unpack_from(">9I", cd)
    hash_size, hash_type, platform, shift = cd[36:40]
    if (magic, length, hash_size, hash_type, shift) != (0xFADE0C02, len(cd), 32, 2, 14):
        raise ValueError("Require SHA-256 and native 16 KiB CodeDirectory pages")
    if not flags & 2 or limit != offset or slots != (limit + 16383) // 16384:
        raise ValueError("Invalid ad-hoc signature flags or code extent")
    if hashes < special * 32 or hashes + slots * 32 > len(cd):
        raise ValueError("CodeDirectory hashes exceed the blob")
    for index in range(slots):
        actual = hashlib.sha256(data[index * 16384:min(limit, (index + 1) * 16384)]).digest()
        if actual != cd[hashes + index * 32:hashes + (index + 1) * 32]:
            raise ValueError(f"Code slot {index} does not authenticate the executable bytes")
    for slot in range(1, special + 1):
        actual = hashlib.sha256(blobs[slot]).digest() if slot in blobs else bytes(32)
        if actual != cd[hashes - slot * 32:hashes - (slot - 1) * 32]:
            raise ValueError(f"Special slot {slot} hash mismatch")
    name = cd[identity:cd.index(b"\0", identity)].decode()
    if name != identifier:
        raise ValueError("Unexpected executable signing identity")
    return dict(arm64e=True, cpu_subtype=hex(subtype), code_signature_page_size=16384, adhoc=True, code_slots=slots,
                cdhash=hashlib.sha256(cd).digest()[:20].hex(), identifier=name,
                dylibs=dylibs, deployment=list(deployment), executable_sha256=hashlib.sha256(data).hexdigest(),
                executable_bytes=len(data), runtime_verified=False)
