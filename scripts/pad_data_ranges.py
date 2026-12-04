#!/usr/bin/env python3
"""Extract the non-zero 1 MiB blocks of a sparse APFS image and hash the whole image.

The installer zeroes the Data partition first, so holes need no transfer: writing
only the non-zero blocks reproduces the image byte for byte. Run where the image
is readable with SEEK_DATA (Linux with the APFS image mounted, or any filesystem
backing a regular file).
"""
import argparse
import hashlib
import json
import os
import subprocess
from pathlib import Path

BLOCK = 1 << 20


def extents(fd, size):
    out, pos = [], 0
    while pos < size:
        try:
            start = os.lseek(fd, pos, os.SEEK_DATA)
        except OSError:
            break
        end = os.lseek(fd, start, os.SEEK_HOLE)
        out.append((start, min(end, size)))
        pos = end
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--zstd", default="zstd")
    opts = parser.parse_args()
    opts.out.mkdir(parents=True, exist_ok=True)
    fd = os.open(opts.image, os.O_RDONLY)
    size = os.fstat(fd).st_size
    ranges = []
    for start, end in extents(fd, size):
        for off in range(start // BLOCK * BLOCK, ((end + BLOCK - 1) // BLOCK) * BLOCK, BLOCK):
            count = min(BLOCK, size - off)
            body = os.pread(fd, count, off)
            if body != bytes(count):
                if ranges and ranges[-1][1] == off:
                    ranges[-1][1] = off + count
                else:
                    ranges.append([off, off + count])
    merged = []
    for a, b in ranges:
        if merged and a <= merged[-1][1]:
            merged[-1][1] = max(merged[-1][1], b)
        else:
            merged.append([a, b])
    chunks, data_bytes = [], 0
    for index, (a, b) in enumerate(merged):
        body = b"".join(os.pread(fd, min(BLOCK, b - off), off) for off in range(a, b, BLOCK))
        path = opts.out / f"{index:04d}.zst"
        with path.open("wb") as output:
            subprocess.run([opts.zstd, "-1", "-T4", "-q", "-c"], input=body, stdout=output, check=True)
        chunks.append(dict(index=index, offset=a, bytes=len(body),
                           sha256=hashlib.sha256(body).hexdigest(),
                           chunk=path.name, zstd_bytes=path.stat().st_size))
        data_bytes += len(body)
    digest = hashlib.sha256()
    for off in range(0, size, 8 << 20):
        digest.update(os.pread(fd, min(8 << 20, size - off), off))
    os.close(fd)
    record = dict(image=str(opts.image), image_bytes=size, image_sha256=digest.hexdigest(),
                  block_bytes=BLOCK, ranges=chunks, data_bytes=data_bytes)
    (opts.out / "ranges.json").write_text(json.dumps(record, indent=2) + "\n")
    print(f"{len(chunks)} ranges, {data_bytes} data bytes, image {digest.hexdigest()}")


if __name__ == "__main__":
    main()
