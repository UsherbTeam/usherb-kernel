# SPDX-License-Identifier: GPL-2.0-only
"""Create a sparse 8 GiB (M4, M3 or M2) or 2 GiB (v1) volume for IDE 1:0."""

import argparse
import os
from pathlib import Path
import struct
import tempfile
import zlib

SIZE = 8 << 30
PAGES = 3584
EXTRA = 9 * 1024
TAIL = 8 * 1024
PAGE_SIZE = 1024


def _checksum(data):
    return data + struct.pack("<I", zlib.crc32(data))


def write_image(path, gib=8, *, legacy=False, m3=False):
    """Atomically publish a fresh volume, never replacing an existing path."""
    if m3 and (legacy or gib != 8):
        raise ValueError("M3 requires an 8 GiB image without --legacy")
    extended = gib == 8 and not legacy
    large = extended and not m3
    if gib == 8:
        marker, size = b"USHERB-HOME-2", SIZE
        selector = b"USHERB-HOME-M4" if large else b"USHERB-HOME-M3" if m3 else b"USHERB-HOME-M2"
    elif gib == 2:
        marker, selector, size = b"USHERB-HOME-1", b"USHERB-HOME-MAP", 2 << 30
    else:
        raise ValueError("Home disk capacity must be 2 or 8 GiB")
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        image = Path(tmp) / "volume"
        # The guest will store private profiles here. The hard link below
        # publishes this same inode, including its initial permissions.
        flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
        with os.fdopen(os.open(image, flags, 0o600), "wb") as disk:
            disk.write(struct.pack("<512s", marker))
            # Two selectors with generations 0 and 1, both point to bank 0.
            for gen in (0, 1):
                # Bank IDs and inline bitmap are initially zero. M4 uses four
                # bytes of selector padding for an independent bitmap CRC.
                extra_crc = zlib.crc32(bytes(3 * 512)) if extended else 0
                tail_crc = zlib.crc32(bytes(2 * 512)) if large else 0
                disk.write(_checksum(struct.pack("<16sQ448xI4xI24x", selector, gen,
                                                 extra_crc, tail_crc)))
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
            # Keep all M3 offsets. Only M4 adds a second pair of banks.
            for enabled, first, count, sectors in (
                (extended, PAGES, EXTRA, 3),
                (large, PAGES + EXTRA, TAIL, 2),
            ):
                if enabled:
                    for _ in range(2):
                        for i in range(first, first + count):
                            disk.write(_checksum(struct.pack("<1008xI8x", i)))
                    disk.write(bytes(2 * sectors * 512))
            disk.truncate(size)
            disk.flush()
            os.fsync(disk.fileno())
        os.link(image, path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", type=Path)
    parser.add_argument("--gib", type=int, choices=(2, 8), default=8)
    layout = parser.add_mutually_exclusive_group()
    layout.add_argument("--legacy", action="store_true", help="use M2 layout for 8 GiB")
    layout.add_argument("--m3", action="store_true", help="use M3 layout for 8 GiB")
    args = parser.parse_args()
    write_image(args.path, args.gib, legacy=args.legacy, m3=args.m3)
