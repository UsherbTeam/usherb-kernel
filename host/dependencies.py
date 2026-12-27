# SPDX-License-Identifier: GPL-2.0-only
"""Read Linux x86-64 ELF dependencies as data. Never load or execute objects."""
import re
import struct

BASE = frozenset({
    "ld-linux-x86-64.so.2", "libc.so.6", "libm.so.6", "libpthread.so.0",
    "libresolv.so.2", "libdl.so.2", "librt.so.1", "libutil.so.1",
    "libpcre2-8.so.0", "libz.so.1", "libexpat.so.1",
    # Supplied by the boot image for the Qt raster Wayland clients.
    "libQt6Widgets.so.6", "libQt6Gui.so.6", "libQt6Core.so.6",
    "libQt5Core.so.5", "libQt5Gui.so.5", "libwayland-client.so.0",
    "libstdc++.so.6", "libgcc_s.so.1",
})

# SONAME -> (Ubuntu 24.04 / Debian t64, Arch). Only these literal package
# names can reach the downloader. Never replace the base glibc or loader.
PACKAGES = {
    "libjq.so.1": ("libjq1", "jq"),
    "libonig.so.5": ("libonig5", "oniguruma"),
    "libsqlite3.so.0": ("libsqlite3-0", "sqlite"),
    "liblua5.4.so.0": ("liblua5.4-0", None),
    "liblua5.3.so.0": ("liblua5.3-0", None),
    "liblua.so.5.4": (None, "lua"),
    "liblua.so.5.3": (None, "lua53"),
    "libreadline.so.8": ("libreadline8t64", "readline"),
    "libhistory.so.8": ("libreadline8t64", "readline"),
    "libedit.so.2": ("libedit2", "libedit"),
    "libtinfo.so.6": ("libtinfo6", "ncurses"),
    "libncursesw.so.6": ("libncursesw6", "ncurses"),
    "libncurses.so.6": ("libncurses6", "ncurses"),
    "libpanelw.so.6": ("libncursesw6", "ncurses"),
    "libbsd.so.0": ("libbsd0", "libbsd"),
    "libmd.so.0": ("libmd0", "libmd"),
    "libzstd.so.1": ("libzstd1", "zstd"),
    "liblz4.so.1": ("liblz4-1", "lz4"),
    "liblzma.so.5": ("liblzma5", "xz"),
    "libbz2.so.1.0": ("libbz2-1.0", "bzip2"),
    "libxxhash.so.0": ("libxxhash0", "xxhash"),
    "libbrotlicommon.so.1": ("libbrotli1", "brotli"),
    "libbrotlidec.so.1": ("libbrotli1", "brotli"),
    "libbrotlienc.so.1": ("libbrotli1", "brotli"),
    "libgmp.so.10": ("libgmp10", "gmp"),
    "libmpfr.so.6": ("libmpfr6", "mpfr"),
    "libmpc.so.3": ("libmpc3", "libmpc"),
    "libffi.so.8": ("libffi8", "libffi"),
    "libuuid.so.1": ("libuuid1", "util-linux-libs"),
    "libacl.so.1": ("libacl1", "acl"),
    "libattr.so.1": ("libattr1", "attr"),
    "libselinux.so.1": ("libselinux1", None),
    "libgcc_s.so.1": ("libgcc-s1", None),
    "libstdc++.so.6": ("libstdc++6", None),
}

MAX_PACKAGES = 12
MAX_OBJECTS = 192
ELF = struct.Struct("<16sHHIQQQIHHHHHH")
PHDR = struct.Struct("<IIQQQQQQ")
DYN = struct.Struct("<QQ")
SONAME = re.compile(rb"[A-Za-z0-9_][A-Za-z0-9_+.-]{0,126}")


# Accept only scripts that the guest can dispatch directly to its own shell.
# Include LF in the prefix to exclude arguments, CRLF and longer interpreter names.
SHELL_LINES = (b"#!/bin/bash\n", b"#!/usr/bin/bash\n", b"#!/usr/bin/env bash\n",
               b"#!/bin/sh\n", b"#!/usr/bin/sh\n", b"#!/usr/bin/env sh\n")


def shell_script(data):
    return len(data) <= (1 << 20) and data.startswith(SHELL_LINES) and b"\0" not in data


class MissingLibraries(ValueError):
    """Only parsed DT_NEEDED names are eligible for guest-facing diagnostics."""
    def __init__(self, names):
        self.names = tuple(names)
        super().__init__("Unresolved shared library: " + ", ".join(self.names))


def check(valid):
    if not valid:
        raise ValueError("Invalid ELF dependency metadata")


def needed(data):
    """Return unique DT_NEEDED names in file order. Section headers are optional."""
    check(len(data) >= ELF.size)
    ident, kind, machine, version, _, offset, _, _, size, stride, count, *_ = ELF.unpack_from(data)
    check(ident[:7] == b"\x7fELF\x02\x01\x01" and kind in (2, 3) and machine == 62 and version == 1)
    check(size == ELF.size and stride == PHDR.size and 1 <= count <= 128)
    check(offset >= size and offset + stride * count <= len(data))

    loads = []
    dynamic = None
    for i in range(count):
        tag, _, pos, addr, _, length, memory, _ = PHDR.unpack_from(data, offset + i * stride)
        if tag not in (1, 2):  # PT_LOAD, PT_DYNAMIC
            continue
        check(length <= memory and pos + length <= len(data) and addr + memory <= 1 << 64)
        if tag == 1:
            loads.append((addr, pos, length))
        else:
            check(dynamic is None and 0 < length <= 4096 * DYN.size and length % DYN.size == 0)
            dynamic = addr, pos, length
    check(loads)
    if dynamic is None:
        return ()

    def file_offset(virtual, length):
        matches = [pos + virtual - addr for addr, pos, size in loads
                   if addr <= virtual and virtual + length <= addr + size]
        check(len(matches) == 1)
        return matches[0]

    addr, pos, length = dynamic
    check(file_offset(addr, length) == pos)
    offsets, table = [], {}
    for i in range(pos, pos + length, DYN.size):
        tag, value = DYN.unpack_from(data, i)
        if tag == 0:  # DT_NULL
            break
        if tag == 1:  # DT_NEEDED
            check(len(offsets) < 128)
            offsets.append(value)
        if tag in (5, 10):  # DT_STRTAB and DT_STRSZ
            check(tag not in table)
            table[tag] = value
    else:
        raise ValueError("Unterminated ELF dynamic table")
    if not offsets:
        return ()
    check(5 in table and table.get(10, 0) > 0)
    start = file_offset(table[5], table[10])
    names = {}
    for idx in offsets:
        check(idx < table[10])
        at = start + idx
        end = data.find(b"\0", at, min(start + table[10], at + 128))
        check(end > at and SONAME.fullmatch(data[at:end]))
        names[data[at:end].decode("ascii")] = None
    return tuple(names)


def resolve(manager, files, add_package, discover=None):
    """Follow executable roots in this delta. add_package(name) extends files
    in place. discover(library) optionally suggests more names for the
    two-argument add_package(package, required_soname) fallback. Both
    paths consume the same quota. Return the sorted unresolved names.
    """
    if manager not in ("apt", "pacman"):
        raise ValueError("Invalid package manager")
    column = 0 if manager == "apt" else 1
    wanted, visited, fetched = set(), set(BASE), set()
    objects = 0

    def scan(data):
        nonlocal objects
        objects += 1
        if objects > MAX_OBJECTS:
            raise ValueError("Dependency limit exceeded")
        wanted.update(needed(data))
        if len(wanted) > MAX_OBJECTS:
            raise ValueError("Dependency limit exceeded")

    for executable, data in files.values():
        if executable and not shell_script(data):
            scan(data)

    while True:
        # packages.py has already normalized library filenames to DT_SONAME.
        # Avoid pulling in unrelated plugins or executables in provider packages.
        libs = {path.rsplit("/", 1)[-1]: data for path, (exe, data) in files.items()
                if not exe and ".so" in path}
        while True:
            available = (wanted - visited) & libs.keys()
            if not available:
                break
            for name in sorted(available):
                visited.add(name)
                scan(libs[name])

        missing = sorted(wanted - visited)
        for name in missing:
            package = PACKAGES.get(name, (None, None))[column]
            if package and package not in fetched:
                if len(fetched) >= MAX_PACKAGES:
                    raise ValueError("Dependency limit exceeded")
                fetched.add(package)
                add_package(package)
                break  # Refresh providers, including siblings added together.
        else:
            if not discover:
                return missing
            hint = next(((pkg, lib) for lib in missing for pkg in discover(lib)
                         if pkg not in fetched), None)
            if hint is None:
                return missing
            if len(fetched) >= MAX_PACKAGES:
                raise ValueError("Dependency limit exceeded")
            fetched.add(hint[0])
            add_package(*hint)
