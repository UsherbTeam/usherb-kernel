# SPDX-License-Identifier: GPL-2.0-only
"""Bounded local SLR4 transfer between isolated profiles.

No client handles, paths to user files or execution decisions cross the
profile transition. The receiver checks the complete tree independently
against its own system policy, including all links and executable bits.
"""
from contextlib import contextmanager
import hashlib
import os
import stat
import struct

from slr4_inventory import BLOCK, FLAGS, ROOT, component, inspect, require, tree_hash


PART = struct.Struct("<I32s")
MAX_PARTS = ((1 << 20) - 4) // PART.size
MAGIC = b"Usherb SLR4 transfer v1\0"


def fingerprint(data):
    digest = hashlib.sha256(MAGIC)
    digest.update(data)
    return digest.digest()


class Plan:
    """Hold only ordered hashes from a complete, validated local inventory."""

    def __init__(self):
        self.parts = []

    def write(self, data):
        require(0 < len(data) <= BLOCK and len(self.parts) < MAX_PARTS)
        self.parts.append((len(data), hashlib.sha256(data).digest()))
        return len(data)

    def encode(self):
        data = bytearray(struct.pack("<I", len(self.parts)))
        for size, checksum in self.parts:
            data.extend(PART.pack(size, checksum))
        return bytes(data)


class VerifiedInput:
    """Verify the bounded block list against an immutable local pin.

    A read can split a verified record (for example into header and name).
    A record cannot be joined to the next one or released before it matches.
    """

    def __init__(self, source, pin):
        count, digest = pin
        require(0 < count <= MAX_PARTS and len(digest) == 32)
        size = 4 + PART.size * count
        data = source.read(size)
        require(len(data) == size and fingerprint(data) == digest
                and struct.unpack_from("<I", data)[0] == count)
        self.index = data
        self.offset = 4
        self.source = source
        self.pending = b""

    def read(self, length):
        require(0 < length <= BLOCK)
        if not self.pending:
            if self.offset == len(self.index):
                require(self.source.read(1) == b"")
                return b""
            size, digest = PART.unpack_from(self.index, self.offset)
            record = take(self.source, size)
            require(hashlib.sha256(record).digest() == digest)
            self.pending = record
            self.offset += PART.size
        require(length <= len(self.pending))
        result, self.pending = self.pending[:length], self.pending[length:]
        return result


class Relay:
    """Verify each block before passing it on, even if the source changed."""

    def __init__(self, plan, pipe):
        self.parts = plan.parts
        self.pipe = pipe
        self.index = 0

    def write(self, data):
        require(self.index < len(self.parts))
        size, digest = self.parts[self.index]
        require(size == len(data) and hashlib.sha256(data).digest() == digest)
        require(self.pipe.write(data) == size)
        self.index += 1
        return size


def plan_transfer(home, parts, uid, expected, layout):
    plan = Plan()
    inspect(home, parts, uid, expected, layout, staging=plan)
    return plan


def transmit(plan, pipe, home, parts, uid, expected, layout):
    relay = Relay(plan, pipe)
    inspect(home, parts, uid, expected, layout, staging=relay)
    require(relay.index == len(plan.parts))


@contextmanager
def directory(root, parts, uid):
    """Descend only through directories created below the private inbox."""
    current = os.dup(root)
    try:
        for part in parts:
            component(part)
            child = os.open(part, FLAGS | os.O_DIRECTORY, dir_fd=current)
            os.close(current)
            current = child
            info = os.fstat(current)
            require(info.st_uid == uid and stat.S_ISDIR(info.st_mode)
                    and not info.st_mode & 0o077)
        yield current
    finally:
        os.close(current)


def take(source, length):
    require(0 < length <= BLOCK)
    data = source.read(length)
    require(len(data) == length)
    return data


def write_file(source, parent, parts, size, digest, uid, created):
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC
    fd = os.open(parts[-1], flags, 0o600, dir_fd=parent)
    try:
        if created is not None:
            created(parts, os.fstat(fd))
        remaining = size
        while remaining:
            chunk = take(source, min(remaining, BLOCK))
            digest.update(chunk)
            view = memoryview(chunk)
            while view:
                written = os.write(fd, view)
                require(written > 0)
                view = view[written:]
            remaining -= len(chunk)
        info = os.fstat(fd)
        require(stat.S_ISREG(info.st_mode) and info.st_uid == uid
                and info.st_size == size and info.st_nlink == 1
                and not info.st_mode & 0o177)
    finally:
        os.close(fd)


def unpack(source, root, base, uid, expected, layout, *, created=None):
    """Report only objects created exclusively by this transfer to optional rollback."""
    count, budget, checksum = expected
    require(0 < count <= 61440 and 0 <= budget <= 6 << 30 and len(checksum) == len(layout) == 32)
    records, directories, links, programs = {}, {b""}, [], []
    total = blocks = 0
    for _ in range(count):
        header = take(source, 12)
        kind, n, size = struct.unpack("<III", header)
        require(kind in (1, 2, 3, 4) and 0 < n < 512 - base and size <= 1 << 30)
        raw = take(source, n)
        require(raw not in records and raw.rpartition(b"/")[0] in directories)
        parts = raw.decode("utf-8").split("/")
        require(len(parts) <= 64)
        for part in parts:
            component(part)
        total += size
        blocks += (size + BLOCK - 1) // BLOCK
        require(total <= budget and blocks <= 12512)
        digest = hashlib.sha256()
        with directory(root, parts[:-1], uid) as parent:
            if kind == 1:
                require(size == 0)
                os.mkdir(parts[-1], 0o700, dir_fd=parent)
                if created is not None:
                    created(parts, os.stat(parts[-1], dir_fd=parent, follow_symlinks=False))
                directories.add(raw)
            elif kind == 2:
                require(0 < size < 512)
                target = take(source, size)
                require(b"\0" not in target)
                digest.update(target)
                links.append((parts, target.decode("utf-8")))
            else:
                write_file(source, parent, parts, size, digest, uid, created)
                if kind == 4:
                    programs.append(parts)
        records[raw] = (header, digest.digest())

    require(total == budget and take(source, 12) == bytes(12)
            and take(source, 32) == checksum and source.read(1) == b"")
    require(tree_hash(records, layout=True) == layout and tree_hash(records) == checksum)
    # No links or executable files existed in the inbox before this point.
    # These are literal, checked targets. Never open a path through them.
    for parts, target in links:
        with directory(root, parts[:-1], uid) as parent:
            os.symlink(target, parts[-1], dir_fd=parent)
            if created is not None:
                created(parts, os.stat(parts[-1], dir_fd=parent, follow_symlinks=False))
    for parts in programs:
        with directory(root, parts[:-1], uid) as parent:
            fd = os.open(parts[-1], FLAGS | os.O_RDWR, dir_fd=parent)
            try:
                info = os.fstat(fd)
                require(stat.S_ISREG(info.st_mode) and info.st_uid == uid
                        and info.st_nlink == 1 and not info.st_mode & 0o177)
                os.fchmod(fd, 0o700)
            finally:
                os.close(fd)


def receive(source, home, uid, expected, layout):
    """Build a fresh isolated copy and verify the actual destination bytes.

    The caller is the only GAME process. Its input is an anonymous read-only
    pipe. Test failures leave a private directory on the disposable snapshot.
    Never reuse it, grant permissions by its name or delete unrelated files.
    """
    leaf = ".slr4-" + os.urandom(8).hex()
    parts = (leaf, ROOT[-1])
    path = os.path.join(home, *parts)
    top = os.open(home, FLAGS | os.O_DIRECTORY)
    try:
        info = os.fstat(top)
        require(info.st_uid == uid and not info.st_mode & 0o077)
        os.mkdir(leaf, 0o700, dir_fd=top)
        with directory(top, (leaf,), uid) as parent:
            os.mkdir(parts[-1], 0o700, dir_fd=parent)
        with directory(top, parts, uid) as root:
            unpack(source, root, len(path.encode("utf-8")) + 1, uid, expected, layout)
    finally:
        os.close(top)
    inspect(home, parts, uid, expected, layout)
    return path
