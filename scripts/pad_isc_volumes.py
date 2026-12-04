"""Read APFS volume identities from a bounded, single-store disk region."""
import struct
from uuid import UUID

if __package__:
    from .make_pad_data_linux import project as _seed
else:
    from make_pad_data_linux import project as _seed


BLOCK = 4096
HEADER = struct.Struct("<QQII")  # object identifier, transaction, type, subtype
NX = 0x80000001                   # ephemeral container superblock
CP_MAP = 0x4000000C               # physical checkpoint map
OMAP = 0x4000000B                 # physical object map
BTREE = 0x40000002                # physical B-tree root


def _require(condition, message):
    if not condition:
        raise ValueError(message)


def _u64(block, offset):
    return struct.unpack_from("<Q", block, offset)[0]


def _checked(block):
    return block[:8] == _seed.fletcher64(block[8:])


def _checkpoint(read, anchor, block_count):
    descriptor_count, = struct.unpack_from("<I", anchor, 0x68)
    first = _u64(anchor, 0x70)
    _require(1 <= first and 2 <= descriptor_count <= 4096 and first + descriptor_count <= block_count,
             "Unsupported APFS checkpoint descriptor array")
    latest = None
    latest_slot = None
    xid = 0
    for slot in range(descriptor_count):
        candidate = read(first + slot, verify=False)
        if candidate[32:36] != b"NXSB" or candidate[72:88] != anchor[72:88] or not _checked(candidate):
            continue
        oid, tx, kind, subtype = HEADER.unpack_from(candidate, 8)
        _require((oid, kind, subtype) == (1, NX, 0) and tx > 0, "Invalid APFS checkpoint header")
        if tx == xid:
            raise ValueError("Ambiguous APFS checkpoint transaction")
        if tx > xid:
            latest, latest_slot, xid = candidate, slot, tx
    _require(latest is not None and xid >= _u64(anchor, 16), "No current checksummed APFS checkpoint")
    _require(latest[36:48] == anchor[36:48] and latest[104:128] == anchor[104:128],
             "Unsupported change in APFS checkpoint geometry")
    index, length = struct.unpack_from("<II", latest, 0x88)
    next_slot, = struct.unpack_from("<I", latest, 0x80)
    _require(index < descriptor_count and 2 <= length <= descriptor_count and
             (index + length - 1) % descriptor_count == latest_slot and
             (index + length) % descriptor_count == next_slot, "Invalid active APFS checkpoint range")
    for i in range(length - 1):
        address = first + (index + i) % descriptor_count
        mapping = read(address)
        _require(HEADER.unpack_from(mapping, 8) == (address, xid, CP_MAP, 0), "Invalid APFS checkpoint map")
        flags, entries = struct.unpack_from("<II", mapping, 32)
        _require(flags == int(i == length - 2) and 40 + 40 * entries <= BLOCK,
                 "Invalid APFS checkpoint map extent or termination")
    return latest, xid


def _volume_mappings(read, checkpoint, xid):
    address = _u64(checkpoint, 0xA0)
    omap = read(address)
    oid, tx, kind, subtype = HEADER.unpack_from(omap, 8)
    tree_type, = struct.unpack_from("<I", omap, 40)
    _require((oid, kind, subtype, tree_type) == (address, OMAP, 0, BTREE) and 0 < tx <= xid,
             "Unsupported APFS container object map")
    root_address = _u64(omap, 48)
    root = read(root_address)
    oid, tree_xid, kind, subtype = HEADER.unpack_from(root, 8)
    flags, level, count, table_offset, table_size = struct.unpack_from("<HHIHH", root, 32)
    end = BLOCK - 40  # root nodes end with btree_info_t
    tree_flags, nodesize, keysize, valsize, _, _, keys, nodes = struct.unpack_from("<6I2Q", root, end)
    _require((oid, kind, subtype) == (root_address, BTREE, 11) and 0 < tree_xid <= tx and
             (flags, level, nodesize, keysize, valsize, keys, nodes) == (7, 0, BLOCK, 16, 16, count, 1)
             and tree_flags in (0x10, 0x12), "Only a physical fixed-size APFS OMAP root leaf is supported")
    toc = 56 + table_offset
    key_base = toc + table_size
    _require(toc <= key_base <= end and 4 * count <= table_size, "Invalid APFS OMAP table of contents")
    regions = []
    active = {}
    previous = None
    for i in range(count):
        ko, vo = struct.unpack_from("<HH", root, toc + 4 * i)
        key, value = key_base + ko, end - vo
        _require(key + 16 <= end and key_base <= value <= end - 16, "APFS OMAP record outside node")
        regions.extend([(key, key + 16), (value, value + 16)])
        object_id, version = struct.unpack_from("<QQ", root, key)
        order = (object_id, version)
        _require(object_id and version and (previous is None or previous < order), "Invalid APFS OMAP key order")
        previous = order
        if version <= xid:
            # Includes deletion records: a deleted latest mapping must not resurrect an older one.
            active[object_id] = (version, *struct.unpack_from("<IIQ", root, value))
    regions.sort()
    _require(all(a[1] <= b[0] for a, b in zip(regions, regions[1:])), "Overlapping APFS OMAP records")
    return active


def inspect_container(stream, offset_bytes, length_bytes):
    """Return the canonical container UUID and active volume names, numeric roles and UUIDs.

    Supports 4 KiB blocks, a contiguous checkpoint descriptor area, and a fixed-size
    root-leaf container object map. Reads the active volume superblocks only. The
    caller retains the stream, its contents and its original seek position.
    """
    _require(isinstance(offset_bytes, int) and isinstance(length_bytes, int) and
             offset_bytes >= 0 and length_bytes >= BLOCK, "Invalid APFS container range")
    start = stream.tell()
    try:
        _require(offset_bytes + length_bytes <= stream.seek(0, 2), "APFS container range exceeds stream")
        block_count = length_bytes // BLOCK

        def read(address, verify=True):
            _require(0 <= address < block_count, f"APFS block {address} outside container range")
            stream.seek(offset_bytes + address * BLOCK)
            block = stream.read(BLOCK)
            _require(len(block) == BLOCK and (not verify or _checked(block)), f"Invalid APFS block {address}")
            return block

        anchor = read(0)
        oid, tx, kind, subtype = HEADER.unpack_from(anchor, 8)
        size, blocks = struct.unpack_from("<IQ", anchor, 36)
        _require((oid, kind, subtype, anchor[32:36], size) == (1, NX, 0, b"NXSB", BLOCK) and tx and
                 0 < blocks <= block_count, "Invalid or unsupported APFS container geometry")
        block_count = blocks
        checkpoint, xid = _checkpoint(read, anchor, blocks)
        # Version 2 on one store. Fusion and unknown incompatible features may change addressing.
        _require(_u64(anchor, 64) == _u64(checkpoint, 64) == 2,
                 "Unsupported APFS container version or incompatible feature")
        container_uuid = UUID(bytes=checkpoint[72:88])
        _require(container_uuid.int, "Missing APFS container identity")
        capacity, = struct.unpack_from("<I", checkpoint, 180)
        oids = struct.unpack_from("<100Q", checkpoint, 184)
        used = [oid for oid in oids if oid]
        _require(1 <= capacity <= 100 and len(used) <= capacity and len(used) == len(set(used)),
                 "Invalid APFS volume identifier array")
        mappings = _volume_mappings(read, checkpoint, xid)
        volumes = []
        uuids = {container_uuid}
        for index, oid in enumerate(oids):
            if not oid:
                continue
            _require(oid in mappings, "APFS volume missing from the active object map")
            version, flags, size, address = mappings[oid]
            _require(flags in (0, 2) and size == BLOCK, "Deleted or unsupported APFS volume mapping")
            volume = read(address)
            slot, = struct.unpack_from("<I", volume, 36)
            _require(HEADER.unpack_from(volume, 8) == (oid, version, 13, 0) and
                     volume[32:36] == b"APSB" and slot == index, "APFS volume identity differs from its mapping")
            identity = UUID(bytes=volume[0xF0:0x100])
            name, terminator, _ = volume[0x2C0:0x3C0].partition(b"\0")
            _require(identity.int and identity not in uuids and terminator, "Invalid APFS volume UUID or name")
            uuids.add(identity)
            role, = struct.unpack_from("<H", volume, 0x3C4)
            volumes.append(dict(uuid=str(identity), role=role, name=name.decode("utf-8"),
                                physical_block=address))
        return dict(uuid=str(container_uuid), volumes=volumes)
    finally:
        stream.seek(start)
