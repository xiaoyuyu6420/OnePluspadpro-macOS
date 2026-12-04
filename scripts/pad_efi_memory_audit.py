"""Configure and decode the OPD2404 12 GB final EFI memory-map diagnostic."""

import struct


PROPERTY = "opd2404-efi-memory-audit"
HEADER = struct.Struct("<8s6I")
RECORD = struct.Struct("<QQQII")
CAPACITY = 256
PROPERTY_BYTES = HEADER.size + CAPACITY * RECORD.size
WINDOWS = ((0xA8000000, 0xB8000000), (0xCDB60000, 0xD3A00000))
EFI_PAGE_BYTES = 4096


def enable_efi_memory_audit(board):
    """Reserve a zero-filled /chosen property for the board DarwinBoot loader."""
    chosen = board.setdefault("adt", {}).setdefault("chosen", {})
    properties = chosen.setdefault("bytes", {})
    empty = "00" * PROPERTY_BYTES
    if any(PROPERTY in chosen.get(kind, {}) for kind in ("string", "strings", "u32", "u64")):
        raise ValueError("EFI memory audit must be a reserved /chosen byte property")
    if properties.setdefault(PROPERTY, empty) != empty:
        raise ValueError("EFI memory audit slot differs from the board's empty ABI")


def decode_efi_memory_audit(blob):
    """Decode the last ExitBootServices attempt carried to the kernel in /chosen."""
    if len(blob) != PROPERTY_BYTES:
        raise ValueError("Unexpected EFI memory audit property size")
    magic, version, flags, count, matches, attempt, descriptor_version = HEADER.unpack_from(blob)
    if (magic != b"OPDEFIM1" or version != 1 or flags & ~3 or not 1 <= attempt <= 3 or
            count != min(matches, CAPACITY) or bool(flags & 1) != (matches > CAPACITY)):
        raise ValueError("Invalid or unfilled EFI memory audit header")
    used = HEADER.size + count * RECORD.size
    if any(blob[used:]):
        raise ValueError("Unused EFI memory audit slots are not empty")

    records = []
    extents = []
    for address, pages, attributes, memory_type, window in RECORD.iter_unpack(blob[HEADER.size:used]):
        limit = address + pages * EFI_PAGE_BYTES
        if (window >= len(WINDOWS) or address % EFI_PAGE_BYTES or
                not WINDOWS[window][0] <= address < limit <= WINDOWS[window][1]):
            raise ValueError("Invalid EFI memory audit extent")
        extents.append((address, limit))
        records.append(dict(base=address, pages=pages, attributes=attributes, type=memory_type, window=window))
    extents.sort()
    if any(previous[1] > current[0] for previous, current in zip(extents, extents[1:])):
        raise ValueError("Overlapping EFI memory audit descriptors")
    return dict(version=version, attempt=attempt, descriptor_version=descriptor_version,
                complete=flags == 0, truncated=bool(flags & 1), malformed_map=bool(flags & 2),
                matching_records=matches, records=records)
