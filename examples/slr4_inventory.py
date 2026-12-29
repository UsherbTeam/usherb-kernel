# SPDX-License-Identifier: GPL-2.0-only
"""Inspect a locally installed Steam Linux Runtime 4, without executing it.

Only the primary Steam library is considered. No VDF, environment-provided
path, network service or login data supplies the root. An inventory match
does not authorize execution from a mutable pathname.

An optional private staging stream for an installer receives the same
bytes that were hashed. Until an independent verifier has checked its
sealed contents it must remain inaccessible and disposable. The command
line never opens such a stream or accepts a destination.
"""
from contextlib import contextmanager, ExitStack
import hashlib
import os
import stat
import struct
import sys

UID = 1000
HOME = "/home/steam"
ROOT = (".local", "share", "Steam", "steamapps", "common", "SteamLinuxRuntime_4")
RELEASE = "4.0.20261110.268882"
EXPECTED = (8028, 712047257,
            bytes.fromhex("cd056d9cbec06f8e01203f0411ad1f0ca144b71f7cb40501776c1d7982cffdf2"))
FLAGS = os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK
BLOCK = 128 << 10


class InvalidTree(ValueError):
    """Generic errors only. Do not include names from a private library."""


def require(ok):
    if not ok:
        raise InvalidTree("Incomplete, changed or unsupported Steam Linux Runtime 4 tree")


def stamp(info):
    return (info.st_dev, info.st_ino, info.st_mode, info.st_uid, info.st_gid,
            info.st_nlink, info.st_size, info.st_mtime_ns, info.st_ctime_ns)


def check(info, uid, device):
    require(info.st_uid == uid and info.st_dev == device and info.st_nlink > 0
            and not info.st_mode & 0o6000)
    if not stat.S_ISLNK(info.st_mode):
        require(not info.st_mode & 0o022)


def component(name):
    raw = name.encode("utf-8")
    require(0 < len(raw) <= 255 and name not in (".", "..")
            and b"/" not in raw and b"\\" not in raw and b"\0" not in raw)
    return raw


def lstat(parent, name):
    return os.stat(name, dir_fd=parent, follow_symlinks=False)


@contextmanager
def opened(parent, name, info):
    directory = stat.S_ISDIR(info.st_mode)
    require(directory or stat.S_ISREG(info.st_mode))
    fd = os.open(name, FLAGS | (os.O_DIRECTORY if directory else 0), dir_fd=parent)
    try:
        require(stamp(info) == stamp(os.fstat(fd)))
        yield fd
        require(stamp(info) == stamp(os.fstat(fd)) == stamp(lstat(parent, name)))
    finally:
        os.close(fd)


def tree_hash(records, *, layout=False):
    magic = b"Usherb SLR4 layout v1\0" if layout else b"Usherb SLR4 tree v1\0"
    root = hashlib.sha256(magic)
    root.update(struct.pack("<I", len(records)))
    for path in sorted(records):
        header, digest = records[path]
        root.update(header)
        root.update(path)
        if not layout:
            require(len(digest) == 32)
            root.update(digest)
    return root.digest()


def read_chunk(fd, size):
    """Keep record boundaries independent of short reads from Home."""
    data = os.read(fd, size)
    if len(data) == size:
        return data
    require(data)
    result = bytearray(data)
    while len(result) < size:
        part = os.read(fd, size - len(result))
        require(part)
        result.extend(part)
    return bytes(result)


def inspect(home, components, uid, expected, layout, *, staging=None):
    """Index directories by descriptor and recheck all names before finishing.

    Hard links are normalized to regular records with the same bytes. Link
    counts must account for every alias, including names outside the root.
    Do not reopen any member to populate a staging bank after this call.
    """
    limit, budget, checksum = expected
    require(0 < limit <= 61440 and 0 <= budget <= 6 << 30 and len(checksum) == len(layout) == 32)
    base_length = len(home.encode("utf-8")) + sum(1 + len(component(n)) for n in components)
    require(components and base_length < 512)
    records, stamps, aliases, links, chain = {}, {}, {}, {}, []
    total = 0

    def write(block):
        if staging is not None:
            require(staging.write(block) == len(block))

    def index(path, info):
        nonlocal total
        require(len(stamps) < limit and path not in stamps)
        stamps[path] = stamp(info)
        if stat.S_ISDIR(info.st_mode):
            kind, length = 1, 0
        elif stat.S_ISLNK(info.st_mode):
            require(info.st_nlink == 1 and 0 < info.st_size < 512)
            kind, length = 2, info.st_size
        else:
            require(stat.S_ISREG(info.st_mode) and 0 <= info.st_size <= 1 << 30)
            key = info.st_ino
            aliases[key] = aliases.get(key, 0) + 1
            require(links.setdefault(key, info.st_nlink) == info.st_nlink)
            kind, length = (4 if info.st_mode & 0o111 else 3), info.st_size
        total += length
        require(total <= budget)
        records[path] = (struct.pack("<III", kind, len(path), length), b"")

    def visit(parent, prefix, depth, phase):
        require(depth <= 64)
        # Limit the number of untrusted names held in memory at once.
        names = []
        with os.scandir(parent) as listing:
            for item in listing:
                require(len(names) < limit)
                names.append(item.name)
        for name in sorted(names):
            path = prefix + component(name)
            require(base_length + 1 + len(path) < 512)
            info = lstat(parent, name)
            check(info, uid, device)
            if phase == "index":
                index(path, info)
            elif phase == "audit":
                require(stamps.pop(path, None) == stamp(info))
            if phase != "capture":
                if stat.S_ISDIR(info.st_mode):
                    with opened(parent, name, info) as fd:
                        visit(fd, path + b"/", depth + 1, phase)
                continue

            require(stamps.get(path) == stamp(info))
            header, previous = records[path]
            require(not previous)
            kind, _, length = struct.unpack("<III", header)
            write(header + path)
            digest = hashlib.sha256()
            if kind == 2:
                target = os.readlink(name, dir_fd=parent).encode("utf-8")
                require(len(target) == length and stamp(info) == stamp(lstat(parent, name)))
                digest.update(target)
                write(target)
            else:
                with opened(parent, name, info) as fd:
                    if kind == 1:
                        visit(fd, path + b"/", depth + 1, phase)
                    else:
                        remaining = length
                        while remaining:
                            chunk = read_chunk(fd, min(remaining, BLOCK))
                            digest.update(chunk)
                            write(chunk)
                            remaining -= len(chunk)
                        require(not os.read(fd, 1))
            records[path] = (header, digest.digest())

    for phase in ("index", "capture", "audit"):
        # /home is the fixed kernel root. Open the private profile itself
        # and every subsequent path component without following links.
        with ExitStack() as stack:
            fd = os.open(home, FLAGS | os.O_DIRECTORY)
            stack.callback(os.close, fd)
            top = os.fstat(fd)
            device = top.st_dev
            check(top, uid, device)
            active = [stamp(top)]
            for name in components:
                info = lstat(fd, name)
                check(info, uid, device)
                require(stat.S_ISDIR(info.st_mode))
                active.append(stamp(info))
                fd = stack.enter_context(opened(fd, name, info))
            if phase == "index":
                chain = active
            else:
                require(chain == active)
            visit(fd, b"", 0, phase)
        if phase == "index":
            # A local tree can contain additional logs and mutable runtime
            # files. Reject unexpected layouts before reading file contents.
            require(len(records) == limit and total == budget and aliases == links
                    and tree_hash(records, layout=True) == layout)
        elif phase == "capture":
            require(tree_hash(records) == checksum)
    require(not stamps)
    if staging is not None:
        write(bytes(12) + checksum)
    return checksum


def main():
    if (sys.argv[1:] or not sys.flags.isolated or not sys.flags.no_site
            or not sys.dont_write_bytecode or os.getenv("HOME") != HOME
            or not os.getuid() == os.geteuid() == os.getgid() == os.getegid() == UID):
        print("Use the isolated Steam profile to inspect the installed runtime.", file=sys.stderr)
        return 2
    try:
        with open("/usr/share/usherb/slr4-layout.sha256", "rb") as policy:
            layout = policy.read(33)
        digest = inspect(HOME, ROOT, UID, EXPECTED, layout)
    except (ValueError, OSError):
        print("Steam Linux Runtime 4 is absent, updating or differs from the reference.",
              file=sys.stderr)
        return 1
    print("Steam Linux Runtime 4 inventory matches", RELEASE, digest.hex())
    print("Inventory checked without granting execution permission.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
