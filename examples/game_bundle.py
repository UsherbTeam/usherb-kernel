# SPDX-License-Identifier: GPL-2.0-only
"""Transfer a single approved game directory between isolated guest profiles.

Hash the exact bytes returned by pack(), then seal and check the same snapshot
before extract(). The caller owns the fresh destination and its lifetime.
This module neither runs the game nor grants permission to run it.
"""
import binascii
from contextlib import contextmanager
import io
import os
from pathlib import Path
import stat
import struct
import unicodedata

MAX_BYTES = 64 << 20
MAX_ENTRIES = 1024
_PATH_LIMIT = 512  # Guest vfs.c PATH, including the terminating NUL.
_DIR = os.O_DIRECTORY | os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW
_FILE = os.O_NONBLOCK | os.O_CLOEXEC | os.O_NOFOLLOW
_DEVICES = {"CON", "PRN", "AUX", "NUL", "CLOCK$", "CONIN$", "CONOUT$"}
_DEVICES.update(f"{p}{i}" for p in ("COM", "LPT") for i in range(10))


def _require(ok, message):
    if not ok:
        raise ValueError(message)


def _windows_key(parts):
    """Reject ambiguous names rather than rewriting the user's filenames."""
    key = []
    for name in parts:
        _require(0 < len(name.encode("utf-8")) <= 255 and
                 unicodedata.normalize("NFC", name) == name, "Invalid game filename")
        # Include compatibility equivalents, e.g. COM¹. Test the original
        # as well so normalizing cannot discard an illegal character.
        normalized = unicodedata.normalize("NFKC", name)
        for value in (name, normalized):
            _require(value and not value.endswith((" ", ".")) and
                     not any(c in '<>:"/\\|?*' or unicodedata.category(c) in ("Cc", "Cf", "Cs")
                             for c in value) and
                     value.split(".", 1)[0].rstrip(" ").upper() not in _DEVICES,
                     "Unsafe Windows filename")
        key.append(normalized.upper().casefold())
    return tuple(key)


@contextmanager
def _descend(base, parts, known=None):
    """Walk one component at a time. Never follow an ancestor symlink."""
    fd = os.dup(base)
    try:
        for i, part in enumerate(parts):
            child = os.open(part, _DIR, dir_fd=fd)
            os.close(fd)
            fd = child
            if known is not None:
                _require(os.path.samestat(known[parts[:i + 1]], os.fstat(fd)),
                         "Game directory was replaced")
        yield fd
    finally:
        os.close(fd)


@contextmanager
def _directory(path):
    _require(path.anchor == "/" and ".." not in path.parts, "Expected an absolute local path")
    base = os.open("/", _DIR)
    try:
        with _descend(base, path.parts[1:]) as fd:
            yield fd
    finally:
        os.close(base)


def _unchanged(before, after):
    return (os.path.samestat(before, after) and before.st_mode == after.st_mode and
            before.st_uid == after.st_uid and before.st_nlink == after.st_nlink and
            before.st_size == after.st_size and before.st_mtime_ns == after.st_mtime_ns and
            before.st_ctime_ns == after.st_ctime_ns)


def _check_pe(image):
    _require(len(image) >= 64 and image[:2] == b"MZ", "Missing DOS header")
    pe = int.from_bytes(image[60:64], "little")
    _require(64 <= pe <= len(image) - 24 and image[pe:pe + 6] == b"PE\0\0\x64\x86",
             "Expected an AMD64 PE")
    sections = int.from_bytes(image[pe + 6:pe + 8], "little")
    optional, flags = struct.unpack_from("<HH", image, pe + 20)
    _require(flags & 2 and not flags & 0x2000 and 1 <= sections <= 96 and optional >= 112 and
             pe + 24 + optional + sections * 40 <= len(image) and
             image[pe + 24:pe + 26] == b"\x0b\x02", "Expected a PE32+ executable, no DLL")


# Accept one ZIP_STORED representation only. The reader matches both headers,
# offsets, attributes and CRCs byte for byte before creating anything. There
# are no ZIP64 records, extra fields, comments, data descriptors or links.
_LOCAL = struct.Struct("<4s5H3I2H")
_CENTRAL = struct.Struct("<4s6H3I5H2I")
_END = struct.Struct("<4s4H2IH")


def _headers(name, directory, size, crc, offset):
    # Version 2.0, UTF-8, stored, midnight on January 1, 1980.
    fields = (20, 0x800, 0, 0, 33, crc, size, size, len(name), 0)
    mode = stat.S_IFDIR | 0o700 if directory else stat.S_IFREG | 0o600
    attrs = (mode << 16) | (0x10 if directory else 0)
    local = _LOCAL.pack(b"PK\x03\x04", *fields) + name
    central = _CENTRAL.pack(b"PK\x01\x02", 0x314, *fields, 0, 0, 0, attrs, offset) + name
    return local, central


def _footer(count, size, start):
    return _END.pack(b"PK\x05\x06", 0, 0, count, count, size, start, 0)


def _name(parts, directory):
    raw = "/".join(parts).encode("utf-8") + (b"/" if directory else b"")
    _require(len(raw) < _PATH_LIMIT, "Game path too long")
    return raw


def _inventory(root, uid):
    base = os.fstat(root)
    _require(base.st_uid == uid, "Wrong game owner")
    files, keys = {}, set()
    total = _END.size
    pending = [()]
    while pending:
        parent = pending.pop()
        with _descend(root, parent, files) as fd, os.scandir(fd) as entries:
            for entry in entries:
                _require(len(files) < MAX_ENTRIES, "Too many game entries")
                parts = parent + (entry.name,)
                key = _windows_key(parts)
                _require(key not in keys, "Windows filename collision")
                keys.add(key)
                info = os.stat(entry.name, dir_fd=fd, follow_symlinks=False)
                folder = stat.S_ISDIR(info.st_mode)
                _require(info.st_uid == uid and info.st_dev == base.st_dev and
                         (folder or (stat.S_ISREG(info.st_mode) and info.st_nlink == 1)),
                         "Unexpected owner, mount, link or special file")
                total += _LOCAL.size + _CENTRAL.size + 2 * len(_name(parts, folder))
                if folder:
                    pending.append(parts)
                else:
                    total += info.st_size
                _require(total <= MAX_BYTES, "Game ZIP exceeds the size limit")
                files[parts] = info
    return files


def _write_file(output, parent, name, info):
    fd = os.open(name, _FILE | os.O_RDONLY, dir_fd=parent)
    try:
        _require(_unchanged(info, os.fstat(fd)), "Game file was replaced")
        crc, left = 0, info.st_size
        while left:
            data = os.read(fd, min(left, 1 << 20))
            _require(data, "Game file truncated")
            output.write(data)
            crc = binascii.crc32(data, crc)
            left -= len(data)
        _require(not os.read(fd, 1) and _unchanged(info, os.fstat(fd)), "Game file changed")
        return crc
    finally:
        os.close(fd)


def pack(common: Path, program: Path, uid: int) -> bytes:
    """Snapshot common/<one game>/... with its selected executable first."""
    rel = program.relative_to(common).parts
    _require(len(rel) >= 2 and rel[-1].lower().endswith(".exe"), "Select an EXE in a game folder")
    _windows_key(rel)
    main = rel[1:]
    with _directory(common) as library, _descend(library, rel[:1]) as root:
        _require(os.fstat(library).st_uid == uid, "Wrong Steam library owner")
        files = _inventory(root, uid)
        _require(main in files and stat.S_ISREG(files[main].st_mode), "Missing main executable")
        names = {p: _name(p, stat.S_ISDIR(s.st_mode)) for p, s in files.items()}
        ordered = [main] + sorted(files.keys() - {main}, key=names.get)
        output = io.BytesIO()
        index = bytearray()
        for parts in ordered:
            info, name = files[parts], names[parts]
            folder = stat.S_ISDIR(info.st_mode)
            size = 0 if folder else info.st_size
            offset = output.tell()
            output.seek(_LOCAL.size + len(name), os.SEEK_CUR)
            with _descend(root, parts[:-1], files) as parent:
                crc = 0 if folder else _write_file(output, parent, parts[-1], info)
                now = os.stat(parts[-1], dir_fd=parent, follow_symlinks=False)
                _require(_unchanged(info, now), "Game entry changed")
            local, central = _headers(name, folder, size, crc, offset)
            output.seek(offset)
            output.write(local)
            output.seek(size, os.SEEK_CUR)
            index.extend(central)
        start = output.tell()
        output.write(index)
        output.write(_footer(len(files), len(index), start))
        data = output.getvalue()
        _require(len(data) <= MAX_BYTES, "Game ZIP exceeds the size limit")
        first = _LOCAL.size + len(names[main])
        _check_pe(memoryview(data)[first:first + files[main].st_size])
        return data


def _inspect(data):
    _require(type(data) is bytes and _END.size <= len(data) <= MAX_BYTES, "Invalid ZIP length")
    end = len(data) - _END.size
    count, size, start = _END.unpack_from(data, end)[4:7]
    _require(1 <= count <= MAX_ENTRIES and start + size == end and
             data[end:] == _footer(count, size, start), "Invalid ZIP directory")
    records, keys, folders = [], set(), {()}
    pos, central_pos = 0, start
    previous = b""
    for i in range(count):
        _require(pos + _LOCAL.size <= start, "Truncated ZIP header")
        fields = _LOCAL.unpack_from(data, pos)
        length, name_len = fields[8:10]
        begin = pos + _LOCAL.size + name_len
        stop = begin + length
        _require(0 < name_len < _PATH_LIMIT and stop <= start, "Invalid ZIP entry length")
        name = data[pos + _LOCAL.size:begin]
        folder = name.endswith(b"/")
        parts = tuple(name.removesuffix(b"/").decode("utf-8").split("/"))
        key = _windows_key(parts)
        _require(key not in keys, "Windows filename collision")
        keys.add(key)
        payload = memoryview(data)[begin:stop]
        local, central = _headers(name, folder, length, binascii.crc32(payload), pos)
        _require(data[pos:begin] == local and data[central_pos:central_pos + len(central)] == central,
                 "Non-canonical ZIP entry or bad CRC")
        if i == 0:
            _require(not folder and parts[-1].lower().endswith(".exe"), "Expected the main EXE first")
            _check_pe(payload)
        else:
            _require(name > previous, "Wrong ZIP order")
            previous = name
        if folder:
            _require(not length, "Directory contains file data")
            folders.add(parts)
        records.append((parts, folder, payload))
        pos = stop
        central_pos += len(central)
    _require(pos == start and central_pos == end and all(p[:-1] in folders for p, _, _ in records),
             "Missing parent or trailing ZIP records")
    return records


def extract(data: bytes, empty: Path) -> Path:
    """Verify the complete snapshot, then stage it into a new private folder."""
    records = _inspect(data)
    _require(all(len(os.fsencode(empty.joinpath(*parts))) < _PATH_LIMIT for parts, _, _ in records),
             "Staged game path too long")
    uid = os.geteuid()
    with _directory(empty) as root:
        base = os.fstat(root)
        _require(base.st_uid == uid and not base.st_mode & 0o077, "Expected a private directory")
        with os.scandir(root) as entries:
            _require(next(entries, None) is None, "Destination is not empty")
        created = {}
        # The hash binds the first member to the selected EXE. Write it last,
        # when even a nested EXE's parent has been created and verified.
        for parts, folder, payload in records[1:] + records[:1]:
            name = parts[-1]
            with _descend(root, parts[:-1], created) as parent:
                if folder:
                    os.mkdir(name, 0o700, dir_fd=parent)
                else:
                    flags = _FILE | os.O_WRONLY | os.O_CREAT | os.O_EXCL
                    fd = os.open(name, flags, 0o600, dir_fd=parent)
                    try:
                        while payload:
                            n = os.write(fd, payload[:1 << 20])
                            _require(n > 0, "Short game file write")
                            payload = payload[n:]
                        written = os.fstat(fd)
                    finally:
                        os.close(fd)
                st = os.stat(name, dir_fd=parent, follow_symlinks=False)
                _require(st.st_uid == uid and not st.st_mode & 0o077 and
                         (stat.S_ISDIR(st.st_mode) if folder else
                          stat.S_ISREG(st.st_mode) and st.st_nlink == 1 and _unchanged(written, st)),
                         "Unsafe game entry")
                created[parts] = st
        # A new unapproved sibling could be selected by the Windows DLL
        # loader. Recheck the whole tree and the identities of our writes.
        with _directory(empty) as check:
            _require(os.path.samestat(base, os.fstat(check)), "Game destination was replaced")
            final = _inventory(check, uid)
            _require(created.keys() == final.keys(), "Unexpected files in the staged game")
            for parts, st in created.items():
                now = final[parts]
                _require(not now.st_mode & 0o077 and
                         (os.path.samestat(st, now) if stat.S_ISDIR(st.st_mode)
                          else _unchanged(st, now)), "Staged game file was replaced")
    return empty.joinpath(*records[0][0])


def cleanup(data: bytes, entry: Path, empty: Path) -> bool:
    """After server shutdown, remove just the original, unchanged game files.

    Keep an entire changed tree, including saves. Never follow a symlink or
    reuse any staged file for a later launch. Failure means retain the tree.
    """
    try:
        # Bind the selected EXE as well as file contents and paths. A simple
        # directory listing would not catch in-place changes such as saves.
        if entry.relative_to(empty).parts == () or pack(empty.parent, entry, os.geteuid()) != data:
            return False
        with _directory(empty) as root:
            known = _inventory(root, os.geteuid())
            records = _inspect(data)
            if set(known) != {parts for parts, _, _ in records}:
                return False
            # The first member is the main EXE, possibly in a subdirectory.
            # Unlink files before walking directories from leaves to root.
            for parts, folder, _ in sorted(records, key=lambda x: (x[1], -len(x[0]))):
                with _descend(root, parts[:-1], known) as parent:
                    now = os.stat(parts[-1], dir_fd=parent, follow_symlinks=False)
                    if folder:
                        if not os.path.samestat(known[parts], now):
                            return False
                        os.rmdir(parts[-1], dir_fd=parent)
                    else:
                        if not _unchanged(known[parts], now):
                            return False
                        os.unlink(parts[-1], dir_fd=parent)
        empty.rmdir()
        return True
    except (ValueError, OSError):
        return False
