# SPDX-License-Identifier: GPL-2.0-only
"""Read only local AppState records and candidate executable headers.

A match is a hint for manual inspection. It never grants permission to run.
"""
from contextlib import contextmanager, ExitStack
import os
import re
import stat
import unicodedata

import game_bundle as bundle

_MANIFEST = re.compile(r"appmanifest_([1-9][0-9]{0,9})\.acf")
_TOKEN = re.compile(rb'[ \t\r\n]*(?:"((?:[^"\\\x00-\x1f]|\\[^\x00-\x1f])*)"|([{}]))')
_HELPER = re.compile(r"(?:setup|dxsetup|unins(?:tall)?[0-9]*|vc_?redist.*|crash(?:pad|report).*)\.exe")
_MAX_MANIFESTS = 128
_MAX_VISITS = 16384
_MAX_HEADERS = 512
_MAX_DEPTH = 6
_MAX_LINES = 128
_MAX_WORD = 1023 - max(len("steam-game inspect-folder "), len("steam-game run 4294967294 "))


class _Limit(Exception):
    pass


def _component(name):
    if (not name.isprintable() or name.startswith(".") or
            unicodedata.normalize("NFKC", name) != name or
            any(unicodedata.category(c).startswith("M") or c in "\u115f\u1160" for c in name)):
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


def _names(fd, visits):
    """Suppress both sides of Windows case, normalization and suffix collisions."""
    names = {}
    for entry in _entries(fd, visits):
        key = unicodedata.normalize("NFKC", entry.name).rstrip(" .").upper().casefold()
        names[key] = None if key in names else entry.name
    return names


def _scan(home, uid, wanted=None):
    """Resolve the selected AppID before applying any display limits."""
    visits = iter(range(_MAX_VISITS))
    headers = iter(range(_MAX_HEADERS))
    common = home / ".local/share/Steam/steamapps/common"

    def walk(fd, parts):
        for name in _names(fd, visits).values():
            try:
                if name is None:
                    raise ValueError
                key = _component(name)
                path = parts + (name,)
                if len(bytes(common.joinpath(*path))) >= 512:
                    raise ValueError
                mode = os.stat(name, dir_fd=fd, follow_symlinks=False).st_mode
                if stat.S_ISDIR(mode):
                    if len(parts) >= _MAX_DEPTH:
                        raise ValueError
                    with _directory(fd, name, uid, device) as child:
                        yield from walk(child, path)
                elif not stat.S_ISREG(mode):
                    raise ValueError
                elif name.casefold().endswith(".exe") and not _HELPER.fullmatch(key):
                    if next(headers, None) is None:
                        raise _Limit
                    image = _read(fd, name, uid, device, header=True)
                    try:
                        bundle._check_pe(image)
                    except ValueError:
                        continue
                    yield path
            except (OSError, ValueError):
                # A partial scan can suggest paths but cannot establish uniqueness.
                if wanted is not None:
                    raise

    result = []
    with bundle._directory(home) as root, ExitStack() as stack:
        info = os.fstat(root)
        if info.st_uid != uid or info.st_mode & 0o022:
            raise ValueError
        device = info.st_dev
        apps = root
        for name in (".local", "share", "Steam", "steamapps"):
            apps = stack.enter_context(_directory(apps, name, uid, device))
        games = stack.enter_context(_directory(apps, "common", uid, device))
        installed = _names(games, visits)
        for app, folder in _apps(apps, uid, device, visits):
            if wanted is not None and wanted != app:
                continue
            if installed.get(_component(folder)) != folder:
                continue
            try:
                with _directory(games, folder, uid, device) as game:
                    paths = sorted(walk(game, (folder,)), key=_rank)
            except (OSError, ValueError):
                if wanted is not None:
                    raise
                continue
            result.append((app, paths))
    return result


def _quote(path):
    """An ASCII Bash word, even on Usherb's seven-bit text console."""
    if path.isascii():
        return "'" + path.replace("'", "'\\''") + "'"
    body = "".join(chr(b) if 32 <= b < 127 and b not in b"!'\\$" else f"\\x{b:02x}"
                   for b in path.encode("utf-8"))
    return "$'" + body + "'"


def catalog(home, uid):
    """Return display lines for the one fixed Steam Home selected by the caller."""
    try:
        games = _scan(home, uid)
    except _Limit:
        raise ValueError("Local library scan limit reached") from None
    except (OSError, ValueError):
        return []
    result = []
    for app, paths in games:
        count = 0
        for path in paths:
            quoted = _quote("/".join(path))
            if len(quoted) > _MAX_WORD:
                continue
            result.append(f"{app} {quoted}")
            if len(result) == _MAX_LINES:
                return result
            count += 1
            if count == 8:
                break
    return result


def unique_path(home, uid, app):
    """Return one relative path, never a shell word or permission to launch."""
    if (not isinstance(app, str) or not re.fullmatch(r"[1-9][0-9]{0,9}", app)
            or int(app) >= 0xffffffff):
        raise ValueError("Invalid application identifier")
    try:
        games = _scan(home, uid, int(app))
        if len(games) == 1 and len(games[0][1]) == 1:
            return "/".join(games[0][1][0])
    except (OSError, ValueError, _Limit):
        pass
    raise ValueError("No unique PE64 candidate. Specify a relative path.")
