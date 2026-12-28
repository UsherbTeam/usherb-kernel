# SPDX-License-Identifier: GPL-2.0-only
"""Read numeric M3/M4 progress from a throwaway test image. Never read file data."""

from pathlib import Path
import struct
import time
import zlib


PAGE = 1024
PRIMARY = 3584
EXTRA = 9216
INODE_PAGES = 3072
TAIL = 8192
M3 = b"USHERB-HOME-M3".ljust(16, b"\0")
M4 = b"USHERB-HOME-M4".ljust(16, b"\0")


def _selector(stream):
    stream.seek(512)
    candidates = []
    for side in range(2):
        data = stream.read(512)
        if len(data) != 512 or zlib.crc32(data[:-4]) != struct.unpack_from("<I", data, 508)[0]:
            continue
        generation = struct.unpack_from("<Q", data, 16)[0]
        if (generation & 1) != side or data[:16] not in (M3, M4):
            raise ValueError("invalid Home selector geometry")
        if candidates and data[:16] != candidates[0][1][:16]:
            raise ValueError("mixed Home selectors")
        candidates.append((generation, data))
    if not candidates:
        raise ValueError("no valid M3/M4 selector")
    return max(candidates)


class HomeProgress:
    """Sample committed transactions, including when the client is silent."""

    def __init__(self, path, vm=None):
        self.path = Path(path)
        self.vm = vm
        self.device = None
        self.last_io = None
        self.start = self.next = time.monotonic()
        self.previous = None

    def measure(self, phase):
        """QEMU counters for this one drive. Never log QMP paths or guest data."""
        if self.vm is None:
            return
        if self.device is None:
            for info in self.vm.qmp("query-block"):
                filename = info.get("inserted", {}).get("file")
                if filename and Path(filename).resolve() == self.path.resolve():
                    self.device = info.get("device")
                    break
            if not self.device:
                print("Home disk counters unavailable")
                self.vm = None
                return
        keys = ("wr_bytes", "rd_bytes", "wr_operations", "flush_operations",
                "wr_total_time_ns", "rd_total_time_ns", "flush_total_time_ns",
                "failed_wr_operations", "failed_flush_operations")
        for entry in self.vm.qmp("query-blockstats"):
            if entry.get("device") != self.device:
                continue
            stats = entry["stats"]
            current = tuple(stats.get(k, 0) for k in keys)
            if self.last_io is not None:
                w, r, count, flush, wt, rt, ft, ew, ef = (
                    a-b for a, b in zip(current, self.last_io))
                print(f"Home I/O phase={phase} write_KiB={w//1024} read_KiB={r//1024} "
                      f"writes={count} flushes={flush} write_ms={wt//1000000} "
                      f"read_ms={rt//1000000} flush_ms={ft//1000000} "
                      f"write_errors={ew} flush_errors={ef}", flush=True)
            self.last_io = current
            return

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
        self.measure(phase)
        change = "-" if self.previous is None else str(generation - self.previous)
        self.previous = generation
        print(f"Home progress {now - self.start:.0f}s phase={phase!r} "
              f"generation={generation} commits_since_last_sample={change}", flush=True)


def _banks(stream, count, sectors, selector, offset):
    crc, bank = struct.unpack_from("<IB", selector, offset)
    size = sectors * 512
    pages = stream.read(2 * count * PAGE)
    maps = stream.read(2 * size)
    if bank > 1 or len(pages) != 2 * count * PAGE or len(maps) != 2 * size:
        raise ValueError("invalid Home metadata banks")
    bitmap = maps[bank * size : (bank + 1) * size]
    if zlib.crc32(bitmap) != crc:
        raise ValueError("invalid Home metadata bitmap")
    return pages, bitmap


def _totals(stream):
    generation, selector = _selector(stream)
    stream.seek(4 * 512)
    # Pairs of page banks share the same sequential page numbering.
    groups = [(PRIMARY, stream.read(2 * PRIMARY * PAGE), selector[24:472]),
              (EXTRA, *_banks(stream, EXTRA, 3, selector, 472))]
    if selector[:16] == M4:
        groups.append((TAIL, *_banks(stream, TAIL, 2, selector, 480)))
    types = [0] * 5
    regular = set()
    targets = set()
    allocated = reserved = logical = 0
    first = 0
    for count, pages, bitmap in groups:
        for i in range(count):
            index = first + i
            bank = (bitmap[i // 8] >> (i % 8)) & 1
            base = i + count * bank
            page = pages[base * PAGE : (base + 1) * PAGE]
            if (struct.unpack_from("<I", page, 1008)[0] != index or
                    zlib.crc32(page[:-4]) != struct.unpack_from("<I", page, 1020)[0]):
                raise ValueError(f"invalid Home metadata page {index}")
            if INODE_PAGES <= index < PRIMARY:
                for owner, in struct.iter_unpack("<H6x", page[:1008]):
                    allocated += owner != 0
                    reserved += owner == 65535
                continue
            for slot in range(3):
                kind, low = struct.unpack_from("<II", page, 268 * slot + 4)
                if kind >= len(types):
                    raise ValueError("invalid Home inode type")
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
        first += count
    if not targets.issubset(regular):
        raise ValueError("invalid Home hardlink target")
    if _selector(stream) != (generation, selector):
        raise ValueError("Home generation changed during offline scan")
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
