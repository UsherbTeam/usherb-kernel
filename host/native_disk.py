# SPDX-License-Identifier: GPL-2.0-only
"""Build a read-only IDE 1:1 application disk from already unpacked files.

Sector zero describes the little-endian index in the following sectors.
A sorted path table references deduplicated objects by one-based ID. Zero
means directory. Names are offsets into the index. Data starts after the
index, with each object individually padded to a 512-byte boundary.
"""
import os
from pathlib import Path
import struct
import tempfile
import zlib

SECTOR = 512
MAGIC = b"USHERB-NATIVE-1"
HEADER = struct.Struct("<16s5I472x")
NODE = struct.Struct("<II")
OBJECT = struct.Struct("<IIIII")
MAX_NODES = 200000
MAX_INDEX = 32 << 20
MAX_OBJECT = 800 << 20
MAX_SECTORS = 1 << 24


def _sectors(size):
    return (size + SECTOR - 1) // SECTOR


def _name(path):
    if not isinstance(path, str) or not path.startswith("/"):
        raise ValueError(f"Expected an absolute native path: {path!r}")
    name = path.encode("utf-8")
    if (len(name) >= 512 or any(c < 32 or c == 127 for c in name)
            or any(not part or part in (b".", b"..") or len(part) > 255
                   for part in name[1:].split(b"/"))):
        raise ValueError(f"Invalid native path: {path!r}")
    return name


def write_image(path, files, *, noexec=()):
    """Write {absolute_guest_path: bytes} to a fresh raw image. Return byte size."""
    nodes, objects = {}, {}
    for key in sorted(files):
        name = _name(key)
        data = files[key]
        if not isinstance(data, bytes) or len(data) > MAX_OBJECT:
            raise ValueError(f"Invalid or oversized native object: {key}")
        parent = name.rpartition(b"/")[0]
        while parent:
            if nodes.setdefault(parent, 0):
                raise ValueError(f"Native path crosses a file: {key}")
            parent = parent.rpartition(b"/")[0]
        if name in nodes:
            raise ValueError(f"Conflicting native path: {key}")
        nodes[name] = objects.setdefault(data, len(objects) + 1)
        if len(nodes) > MAX_NODES:
            raise ValueError("Too many native files and directories")
    if not objects:
        raise ValueError("Empty native disk")

    names = NODE.size * len(nodes) + OBJECT.size * len(objects)
    length = names + sum(len(name) + 1 for name in nodes)
    if length > MAX_INDEX:
        raise ValueError("Native disk index exceeds 32 MiB")
    index = bytearray(_sectors(length) * SECTOR)
    for i, name in enumerate(sorted(nodes)):
        NODE.pack_into(index, i * NODE.size, names, nodes[name])
        index[names:names + len(name)] = name
        names += len(name) + 1

    # The executable bit is stored per deduplicated object. Protect all
    # aliases of data-only ELF inputs to the dependency probe.
    data_only = {nodes[_name(name)] for name in noexec}
    sector = 1 + len(index) // SECTOR
    for i, data in enumerate(objects):
        executable = int(i + 1 not in data_only and data.startswith((b"\x7fELF", b"#!")))
        OBJECT.pack_into(index, len(nodes) * NODE.size + i * OBJECT.size,
                         sector, len(data), zlib.crc32(data), executable, 0)
        sector += _sectors(len(data))
        if sector > MAX_SECTORS:
            raise ValueError("Native disk exceeds 8 GiB")
    # Whole MiB sizes simplify attaching the same image as a flat VMDK.
    total = (sector + 2047) & ~2047
    header = HEADER.pack(MAGIC, len(nodes), len(objects), length, total, zlib.crc32(index))
    path = Path(path)
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        image = Path(tmp) / "disk.raw"
        with image.open("xb") as out:
            out.write(header)
            out.write(struct.pack("<I", zlib.crc32(header)))
            out.write(index)
            for data in objects:
                out.write(data)
                out.write(bytes(-len(data) % SECTOR))
            out.truncate(total * SECTOR)
        # Publish only a complete image, never replacing an existing disk.
        os.link(image, path)
    return total * SECTOR
