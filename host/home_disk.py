# SPDX-License-Identifier: GPL-2.0-only
"""Create a new, sparse, 2 GiB data volume for Usherb desktop IDE 1:0."""

import argparse
import os
from pathlib import Path
import struct
import tempfile
import zlib

SIZE = 2 << 30
PAGES = 3584
PAGE_SIZE = 1024


def _checksum(data):
    return data + struct.pack("<I", zlib.crc32(data))


def write_image(path):
    """Atomically publish a fresh volume, never replacing an existing path."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        image = Path(tmp) / "volume"
        with image.open("xb") as disk:
            disk.write(struct.pack("<512s", b"USHERB-HOME-1"))
            # Two selectors with generations 0 and 1, both point to bank 0.
            for gen in (0, 1):
                disk.write(_checksum(struct.pack("<16sQ484x", b"USHERB-HOME-MAP", gen)))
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
            disk.truncate(SIZE)
            disk.flush()
            os.fsync(disk.fileno())
        os.link(image, path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", type=Path)
    write_image(parser.parse_args().path)
