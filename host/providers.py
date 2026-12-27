# SPDX-License-Identifier: GPL-2.0-only
"""Bounded provider hints for already verified amd64 / x86_64 archives.

These are package names, not evidence that a package contains the requested
library. The importer must verify each archive and its actual ELF SONAMEs.
"""
import io
import os
from pathlib import Path
import re
import subprocess as sp
import shutil
import tarfile

MAX_META = 128 * 1024
MAX_RECORDS = 64
MAX_HINTS = 1024
MAX_CANDIDATES = 4
NAME = re.compile(r"[a-z0-9][a-z0-9+._-]{0,62}")
LIB = re.compile(r"(lib[A-Za-z0-9][A-Za-z0-9+_.-]{0,79})\.so(?:\.([0-9]+(?:\.[0-9]+){0,4}))?")
DEB_DEP = re.compile(r"([a-z0-9][a-z0-9+.-]{0,62})(?::(?:amd64|native|any))?"
                     r"(?:\s*\((?:<<|<=|=|>=|>>)\s*[a-zA-Z0-9.:~+_-]{1,128}\))?")
ARCH_DEP = re.compile(r"([a-z0-9][a-z0-9+._-]{0,62})(?:[<>=]=?[A-Za-z0-9.:~+_-]{1,128})?")


def literal(name):
    return (NAME.fullmatch(name) and ".." not in name
            and name not in ("libc6", "libc-bin", "glibc", "musl")
            and not name.startswith(("lib32-", "glibc-")))


def library(name):
    if not isinstance(name, str) or len(name) > 127 or ".." in name:
        return None
    match = LIB.fullmatch(name)
    if match and match[1] not in ("libc", "libm", "libpthread", "libdl", "librt",
                                  "libutil", "libresolv", "libc_nonshared"):
        return match
    return None


def arch_soname(item):
    """Arch v2 lib:libfoo.so.1 and legacy libfoo.so=1-64."""
    if item.startswith("lib:"):
        item = item[4:]
    elif item.endswith("-64") and ".so=" in item:
        item = item[:-3].replace(".so=", ".so.", 1)
    return item if library(item) else None


def output(*args, prefix=False):
    """Limit all local tool output. Only a prefix of a zstd archive is needed."""
    limit = 2 << 20 if prefix else MAX_META
    with sp.Popen(args, stdin=sp.DEVNULL, stdout=sp.PIPE, stderr=sp.DEVNULL,
                  env={**os.environ, "LC_ALL": "C"}) as proc:
        try:
            data = proc.stdout.read(limit + 1)
            if len(data) > limit:
                if prefix:
                    return data[:limit]
                raise ValueError("Oversized metadata")
            if proc.wait() != 0:
                raise ValueError("Unreadable metadata")
            return data
        finally:
            if proc.poll() is None:
                proc.kill()


def deb_metadata(path):
    raw = output("dpkg-deb", "-f", path, "Package", "Architecture", "Depends", "Pre-Depends")
    lines = re.sub(r"\n[ \t]+", " ", raw.decode("ascii")).splitlines()
    fields = {}
    for line in lines:
        key, sep, value = line.partition(":")
        if sep:
            if key in fields:
                raise ValueError("Duplicate control field")
            fields[key] = value.strip()
    if fields.get("Architecture") != "amd64" or not NAME.fullmatch(fields.get("Package", "")):
        raise ValueError("Invalid amd64 control data")
    names = []
    for field in ("Pre-Depends", "Depends"):
        for alternative in re.split(r"[,|]", fields.get(field, "")):
            match = DEB_DEP.fullmatch(alternative.strip())
            if match and literal(match[1]):
                names.append(match[1])
    return names, {}


def arch_metadata(path):
    # makepkg puts .PKGINFO at the start. Read it as data, never extract paths.
    if shutil.which("zstd"):
        data = output("zstd", "-dc", "--", path, prefix=True)
    else:
        from zstd_stream import open_zstd
        with open_zstd(path) as stream:
            data = stream.read(2 << 20)
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:") as archive:
        for i, member in enumerate(archive):
            if i >= 32:
                break
            if member.name not in (".PKGINFO", "./.PKGINFO"):
                continue
            if not member.isfile() or member.size > MAX_META:
                break
            lines = archive.extractfile(member).read().decode().splitlines()
            fields = {}
            for line in lines:
                key, sep, value = line.partition(" = ")
                if sep:
                    fields.setdefault(key, []).append(value)
            owners = fields.get("pkgname", ())
            if len(owners) != 1 or not NAME.fullmatch(owners[0]) or fields.get("arch") != ["x86_64"]:
                break
            names, exported = [], {}
            for dep in fields.get("depend", ()):
                match = ARCH_DEP.fullmatch(dep)
                if match and literal(match[1]) and ".so" not in match[1]:
                    names.append(match[1])
            for item in fields.get("provides", ()):
                soname = arch_soname(item)
                if soname and literal(owners[0]):
                    exported[soname] = owners[0]
            return names, exported
    raise ValueError("Invalid x86_64 package data")


def repo_provides(path):
    """Read only x86-64 provider declarations from a local Pacman sync DB."""
    if not path.is_file() or path.stat().st_size > 32 << 20:
        return
    with tarfile.open(path, "r|*") as archive:
        for i, member in enumerate(archive):
            if i >= 65536 or member.offset > 96 << 20:
                break
            if member.size > MAX_META:
                break
            if not member.isfile() or not member.name.endswith("/desc"):
                continue
            data = archive.extractfile(member).read().decode()
            fields = {}
            for block in data.strip().split("\n\n"):
                lines = block.splitlines()
                if lines:
                    fields[lines[0]] = lines[1:]
            owners = fields.get("%NAME%", ())
            if len(owners) != 1 or not literal(owners[0]) or fields.get("%ARCH%") != ["x86_64"]:
                continue
            for item in fields.get("%PROVIDES%", ()):
                soname = arch_soname(item)
                if soname:
                    yield soname, owners[0]


def pacman_index():
    """No refresh, installation, or access to remote package file databases."""
    config = os.environ.get("USHERB_PACMAN_CONFIG")
    opts = ("--config", config) if config else ()
    root = Path(output("pacman-conf", *opts, "DBPath").decode().strip())
    repos = output("pacman-conf", *opts, "--repo-list").decode().splitlines()
    index = {}
    if not root.is_absolute():
        return index
    for repo in repos[:8]:
        if not NAME.fullmatch(repo) or ".." in repo:
            continue
        try:
            for soname, owner in repo_provides(root / "sync" / (repo + ".db")):
                if len(index) >= 32768:
                    return index
                names = index.setdefault(soname, [])
                if owner not in names and len(names) < MAX_CANDIDATES:
                    names.append(owner)
        except TimeoutError:
            raise
        except (OSError, EOFError, ValueError, tarfile.TarError):
            continue
    return index


def spellings(manager, stem, abi):
    """Match complete declared names only, never guess a download target."""
    stem = stem.lower()
    if manager == "pacman":
        yield stem[3:]
        yield stem
        if abi:
            yield stem[3:] + abi.split(".")[0]
        return
    stem = stem.replace("_", "-")
    if abi:
        for suffix in dict.fromkeys((abi, abi.split(".")[0])):
            for sep in (("-", "") if stem[-1].isdigit() else ("", "-")):
                name = stem + sep + suffix
                yield name + "t64"
                yield name
    yield stem + "t64"
    yield stem


class Providers:
    def __init__(self, manager):
        if manager not in ("apt", "pacman"):
            raise ValueError("Invalid package manager")
        self.manager = manager
        self.names = set()
        self.exports = {}
        self.index = None
        self.records = 0

    def record(self, archive_path):
        """Learn from a verified package. Unavailable hints are non-fatal."""
        if self.records >= MAX_RECORDS:
            return False
        self.records += 1
        path = Path(archive_path).absolute()
        try:
            names, exports = (deb_metadata if self.manager == "apt" else arch_metadata)(path)
        except TimeoutError:
            raise
        except (OSError, EOFError, ValueError, tarfile.TarError):
            return False
        if len(self.names) + len(names) > MAX_HINTS or len(self.exports) + len(exports) > MAX_HINTS:
            return False
        self.names.update(names)
        self.exports.update(exports)
        return True

    def candidates(self, soname):
        """Return at most four literal names. Prefer exact Arch SONAME providers."""
        match = library(soname)
        if not match:
            return ()
        if self.manager == "pacman" and self.index is None:
            try:
                self.index = pacman_index()
            except TimeoutError:
                raise
            except (OSError, EOFError, ValueError, tarfile.TarError):
                self.index = {}
        result = {}
        if soname in self.exports:
            result[self.exports[soname]] = None
        providers = (self.index or {}).get(soname, ())
        for name in providers:
            if name in self.names:
                result[name] = None
        for name in spellings(self.manager, *match.groups()):
            if name in self.names:
                result[name] = None
        for name in providers:
            result[name] = None
        return tuple(result)[:MAX_CANDIDATES]
