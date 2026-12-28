# SPDX-License-Identifier: GPL-2.0-only
"""Create a sparse 8 GiB (M3 or M2) or legacy 2 GiB (v1) volume for IDE 1:0."""

import argparse
import os
from pathlib import Path
import struct
import tempfile
import zlib

SIZE = 8 << 30
PAGES = 3584
EXTRA = 9 * 1024
PAGE_SIZE = 1024


def _checksum(data):
    return data + struct.pack("<I", zlib.crc32(data))


def write_image(path, gib=8, *, legacy=False):
    """Atomically publish a fresh volume, never replacing an existing path."""
    extended = gib == 8 and not legacy
    if gib == 8:
        marker, selector, size = b"USHERB-HOME-2", b"USHERB-HOME-M3" if extended else b"USHERB-HOME-M2", SIZE
    elif gib == 2:
        marker, selector, size = b"USHERB-HOME-1", b"USHERB-HOME-MAP", 2 << 30
    else:
        raise ValueError("Home disk capacity must be 2 or 8 GiB")
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        image = Path(tmp) / "volume"
        with image.open("xb") as disk:
            disk.write(struct.pack("<512s", marker))
            # Two selectors with generations 0 and 1, both point to bank 0.
            for gen in (0, 1):
                # M3 adds a second banked bitmap at the end of metadata.
                extra_crc = zlib.crc32(bytes(3 * 512)) if extended else 0
                disk.write(_checksum(struct.pack("<16sQ448xI32x", selector, gen, extra_crc)))
            disk.seek(4 * 512)
            for _ in range(2):
                for i in range(PAGES):
                    page = bytearray(PAGE_SIZE - 4)
                    if i == 0:
                        for index, (parent, name) in enumerate(
                            ((0, b"home"), (0, b"tmp"), (1, b"desktop"))
                        ):
                            struct.pack_into("<III256s", page, 268 * index, parent, 2, 0, name)
                    struct.pack_into("<I", page, 1008, i)
                    disk.write(_checksum(page))
            if extended:
                for _ in range(2):
                    for i in range(PAGES, PAGES + EXTRA):
                        disk.write(_checksum(struct.pack("<1008xI8x", i)))
                disk.write(bytes(2 * 3 * 512))
            disk.truncate(size)
            disk.flush()
            os.fsync(disk.fileno())
        os.link(image, path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", type=Path)
    parser.add_argument("--gib", type=int, choices=(2, 8), default=8)
    parser.add_argument("--legacy", action="store_true", help="use M2 layout for 8 GiB")
    args = parser.parse_args()
    write_image(args.path, args.gib, legacy=args.legacy)
