# SPDX-License-Identifier: GPL-2.0-only
"""Read only local AppState records and candidate executable headers.

A match is a hint for manual inspection. It never grants permission to run.
"""
from contextlib import contextmanager, ExitStack
import os
import re
import stat

import game_bundle as bundle

_MANIFEST = re.compile(r"appmanifest_([1-9][0-9]{0,9})\.acf")
_TOKEN = re.compile(rb'[ \t\r\n]*(?:"((?:[^"\\\x00-\x1f]|\\[^\x00-\x1f])*)"|([{}]))')
_HELPER = re.compile(r"(?:setup|dxsetup|unins(?:tall)?[0-9]*|vc_?redist.*|crash(?:pad|report).*)\.exe")
_MAX_MANIFESTS = 128
_MAX_VISITS = 16384
_MAX_HEADERS = 512
_MAX_DEPTH = 6
_MAX_LINES = 128


class _Limit(Exception):
    pass


def _component(name):
    if not name.isprintable() or name.startswith("."):
        raise ValueError
    return bundle._windows_key((name,))[0]


def _install_dir(data, app):
    """Strict quoted KeyValues subset. Ignore nested and unrelated values."""
    data = data.removeprefix(b"\xef\xbb\xbf").rstrip(b" \t\r\n")
    pos = 0

    def token():
        nonlocal pos
        match = _TOKEN.match(data, pos)
        if not match:
            raise ValueError
        pos = match.end()
        return match.groups()

    if token() != (b"AppState", None) or token() != (None, b"{"):
        raise ValueError
    fields = {}
    depth = 1
    while depth:
        key, brace = token()
        if brace == b"}":
            depth -= 1
            continue
        if not key or b"\\" in key:
            raise ValueError
        value, brace = token()
        if depth == 1 and key.lower() in (b"appid", b"installdir"):
            if key != key.lower() or key in fields or value is None:
                raise ValueError
            fields[key] = value
        if brace == b"{":
            depth += 1
            if depth > 12:
                raise ValueError
        elif brace:
            raise ValueError
    if pos != len(data) or fields.get(b"appid") != app.encode("ascii"):
        raise ValueError
    name = fields.get(b"installdir", b"").decode("utf-8")
    return _component(name), name


@contextmanager
def _directory(parent, name, uid, device):
    fd = os.open(name, bundle._DIR, dir_fd=parent)
    try:
        info = os.fstat(fd)
        if info.st_uid != uid or info.st_dev != device or info.st_mode & 0o022:
            raise ValueError
        yield fd
    finally:
        os.close(fd)


def _read(parent, name, uid, device, header=False):
    """Refuse special files before open. Never follow a replaced component."""
    info = os.stat(name, dir_fd=parent, follow_symlinks=False)
    minimum, limit = (256, bundle.MAX_BYTES) if header else (1, 65536)
    if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_uid != uid or
            info.st_dev != device or info.st_mode & 0o022 or not minimum <= info.st_size <= limit):
        raise ValueError
    fd = os.open(name, os.O_RDONLY | bundle._FILE, dir_fd=parent)
    try:
        if not bundle._unchanged(info, os.fstat(fd)):
            raise ValueError
        size = min(info.st_size, 8192) if header else info.st_size
        data = os.read(fd, size)
        if (len(data) != size or not bundle._unchanged(info, os.fstat(fd)) or
                not bundle._unchanged(info, os.stat(name, dir_fd=parent, follow_symlinks=False))):
            raise ValueError
        return data
    finally:
        os.close(fd)


def _entries(fd, visits):
    with os.scandir(fd) as entries:
        for entry in entries:
            if next(visits, None) is None:
                raise _Limit
            yield entry


def _apps(fd, uid, device, visits):
    claims = {}
    attempts = iter(range(_MAX_MANIFESTS))
    for entry in _entries(fd, visits):
        match = _MANIFEST.fullmatch(entry.name)
        if not match or int(match[1]) >= 0xffffffff:
            continue
        if next(attempts, None) is None:
            raise _Limit
        try:
            key, name = _install_dir(_read(fd, entry.name, uid, device), match[1])
        except (OSError, ValueError):
            continue
        # A directory claimed by multiple IDs is ambiguous, including
        # case-only differences under Windows filename rules.
        claims[key] = None if key in claims else (int(match[1]), name)
    return sorted(item for item in claims.values() if item)


def _rank(path):
    def compact(name):
        return "".join(c for c in name.casefold() if c.isalnum())

    stem = path[-1][:-4]
    likely = compact(stem) == compact(path[0]) or stem.casefold().endswith("-win64-shipping")
    return not likely, len(path), path


def catalog(home, uid):
    """Return display lines for the one fixed Steam Home selected by the caller."""
    visits = iter(range(_MAX_VISITS))
    headers = iter(range(_MAX_HEADERS))
    common = home / ".local/share/Steam/steamapps/common"

    def walk(fd, parts):
        for entry in _entries(fd, visits):
            path = parts + (entry.name,)
            try:
                key = _component(entry.name)
                if len(bytes(common.joinpath(*path))) >= 512:
                    continue
                if entry.is_dir(follow_symlinks=False):
                    if len(parts) < _MAX_DEPTH:
                        with _directory(fd, entry.name, uid, device) as child:
                            yield from walk(child, path)
                elif entry.name.casefold().endswith(".exe") and not _HELPER.fullmatch(key):
                    if next(headers, None) is None:
                        raise _Limit
                    bundle._check_pe(_read(fd, entry.name, uid, device, header=True))
                    yield path
            except (OSError, ValueError):
                continue

    result = []
    try:
        with bundle._directory(home) as root, ExitStack() as stack:
            info = os.fstat(root)
            if info.st_uid != uid or info.st_mode & 0o022:
                return []
            device = info.st_dev
            apps = root
            for name in (".local", "share", "Steam", "steamapps"):
                apps = stack.enter_context(_directory(apps, name, uid, device))
            games = stack.enter_context(_directory(apps, "common", uid, device))
            for app, folder in _apps(apps, uid, device, visits):
                try:
                    with _directory(games, folder, uid, device) as game:
                        paths = sorted(walk(game, (folder,)), key=_rank)
                except (OSError, ValueError):
                    continue
                for path in paths[:8]:
                    # Keep wildcards, substitutions and operators literal in Bash.
                    quoted = "/".join(path).replace("'", "'\\''")
                    result.append(f"{app} '{quoted}'")
                    if len(result) == _MAX_LINES:
                        return result
    except _Limit:
        raise ValueError("Local library scan limit reached") from None
    except (OSError, ValueError):
        return []
    return result
