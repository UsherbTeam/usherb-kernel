# SPDX-License-Identifier: GPL-2.0-only
"""Read numeric M3 progress from a throwaway test image. Never read file data."""

from pathlib import Path
import struct
import time
import zlib


PAGE = 1024
PRIMARY = 3584
EXTRA = 9216
INODE_PAGES = 3072
TOTAL = PRIMARY + EXTRA


def _selector(stream):
    stream.seek(512)
    candidates = []
    for side in range(2):
        data = stream.read(512)
        if len(data) != 512 or data[:16] != b"USHERB-HOME-M3".ljust(16, b"\0"):
            continue
        generation = struct.unpack_from("<Q", data, 16)[0]
        if (generation & 1) != side:
            continue
        if zlib.crc32(data[:-4]) == struct.unpack_from("<I", data, 508)[0]:
            candidates.append((generation, data))
    if not candidates:
        raise ValueError("no valid M3 selector")
    return max(candidates)


class HomeProgress:
    """Sample committed transactions, including when the client is silent."""

    def __init__(self, path):
        self.path = Path(path)
        self.start = self.next = time.monotonic()
        self.previous = None

    def sample(self, output=b""):
        now = time.monotonic()
        if now < self.next:
            return
        self.next = now + 60
        try:
            # The live observer reads just the atomic, CRC-protected selectors.
            # Do not combine data from different metadata generations.
            with self.path.open("rb", buffering=0) as stream:
                generation, _ = _selector(stream)
        except (OSError, ValueError) as error:
            print("Home progress unavailable", error, flush=True)
            return
        phase = "startup"
        for label in (b"Downloading update", b"Extracting", b"Installing update", b"Update complete"):
            if label in output:
                phase = label.decode("ascii")
        change = "-" if self.previous is None else str(generation - self.previous)
        self.previous = generation
        print(f"Home progress {now - self.start:.0f}s phase={phase!r} "
              f"generation={generation} commits_since_last_sample={change}", flush=True)


def _totals(stream):
    generation, selector = _selector(stream)
    extra_crc, extra_bank = struct.unpack_from("<IB", selector, 472)
    if extra_bank > 1:
        raise ValueError("invalid M3 extra bank")
    stream.seek(4 * 512)
    pages = stream.read(2 * TOTAL * PAGE)
    stream.seek(3 * 512 * extra_bank, 1)
    extra = stream.read(3 * 512)
    if len(pages) != 2 * TOTAL * PAGE or len(extra) != 3 * 512 or zlib.crc32(extra) != extra_crc:
        raise ValueError("invalid M3 metadata or extended bitmap")
    types = [0] * 5
    regular = set()
    targets = set()
    allocated = reserved = logical = 0
    for index in range(TOTAL):
        if index < PRIMARY:
            bank = (selector[24 + index // 8] >> (index % 8)) & 1
            base = index + PRIMARY * bank
        else:
            i = index - PRIMARY
            bank = (extra[i // 8] >> (i % 8)) & 1
            base = 2 * PRIMARY + i + EXTRA * bank
        page = pages[base * PAGE : (base + 1) * PAGE]
        if (struct.unpack_from("<I", page, 1008)[0] != index or
                zlib.crc32(page[:-4]) != struct.unpack_from("<I", page, 1020)[0]):
            raise ValueError(f"invalid M3 metadata page {index}")
        if INODE_PAGES <= index < PRIMARY:
            for owner, in struct.iter_unpack("<H6x", page[:1008]):
                allocated += owner != 0
                reserved += owner == 65535
            continue
        for slot in range(3):
            kind, low = struct.unpack_from("<II", page, 268 * slot + 4)
            if kind >= len(types):
                raise ValueError("invalid M3 inode type")
            types[kind] += 1
            if kind == 1:
                # The physical map pages interrupt the sequence of inode pages.
                number = index if index < PRIMARY else index - (PRIMARY - INODE_PAGES)
                regular.add(number * 3 + slot + 1)
                high = struct.unpack_from("<H", page, 810 + 2 * slot)[0]
                logical += low | (high << 32)
            elif kind == 4:
                # Extra names reference a regular inode, not additional data.
                targets.add(low)
    if not targets.issubset(regular):
        raise ValueError("invalid M3 hardlink target")
    if _selector(stream)[0] != generation:
        raise ValueError("M3 generation changed during offline scan")
    return (f"generation={generation} files={types[1]} dirs={types[2]} "
            f"symlinks={types[3]} hardlinks={types[4]} free_inodes={types[0]} logical_MiB={logical / 2**20:.1f} "
            f"allocated_blocks={allocated} unwritten_blocks={reserved} "
            f"free_MiB={max(0, 64511 - allocated) / 8:.1f}")


def home_summary(path):
    """Call after the VM has stopped. A diagnostic failure cannot hide its result."""
    try:
        with Path(path).open("rb", buffering=0) as stream:
            print("Home after shutdown", _totals(stream), flush=True)
    except (OSError, ValueError, struct.error) as error:
        print("Home summary unavailable", error, flush=True)
