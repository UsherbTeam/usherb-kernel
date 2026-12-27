# SPDX-License-Identifier: GPL-2.0-only
"""Make negative execve fixtures from the static ELF32 test without running it."""
from pathlib import Path
import struct
import sys


def make_fixtures(binary):
    data = binary.read_bytes()
    if data[:7] != b"\177ELF\1\1\1" or struct.unpack_from("<HH", data, 16) != (2, 3):
        raise ValueError("expected ET_EXEC i386")
    offset, = struct.unpack_from("<I", data, 28)
    stride, count = struct.unpack_from("<HH", data, 42)
    if stride != 32 or not count or offset + count * stride > len(data):
        raise ValueError("invalid test program headers")
    headers = [offset + i * stride for i in range(count)]
    kinds = [struct.unpack_from("<I", data, pos)[0] for pos in headers]
    if kinds[0] != 1 or 3 in kinds or 0x6474E551 not in kinds:
        raise ValueError("expected a static test and non-executable PT_GNU_STACK")

    def emit(name, contents):
        binary.with_name(name).write_bytes(contents)

    emit("elf32short", data[:24])
    bad = bytearray(data)
    struct.pack_into("<I", bad, 28, len(data) - 4)
    emit("elf32bad", bad)

    # Move a load segment outside the user range. Leave the file size intact.
    bounds = bytearray(data)
    struct.pack_into("<I", bounds, offset + 8, 0x100000)
    emit("elf32bounds", bounds)

    # An otherwise runnable program with PT_INTERP must not silently run
    # without its interpreter, even if its entry point appears usable.
    dynamic = bytearray(data)
    interp = b"/lib/ld-linux.so.2\0"
    pos = headers[kinds.index(0x6474E551)]
    struct.pack_into("<8I", dynamic, pos, 3, len(data), 0, 0,
                     len(interp), len(interp), 4, 1)
    emit("elf32interp", dynamic + interp)


if __name__ == "__main__":
    make_fixtures(Path(sys.argv[1]))
