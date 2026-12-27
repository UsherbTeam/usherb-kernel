# SPDX-License-Identifier: GPL-2.0-only
"""Read official Arch sync metadata over HTTPS without a host Pacman install.

The sync database supplies the package SHA-256. This is TLS plus integrity
checking against that database, not independent package signature verification.
The caller owns one private temporary work directory per install request.
"""
import hashlib
from http.client import HTTPException, IncompleteRead
from pathlib import Path
import re
import socket
import ssl
import tarfile
import tempfile
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urlsplit
from urllib.request import build_opener, HTTPRedirectHandler, HTTPSHandler, Request

BASE = "https://geo.mirror.pkgbuild.com/{}/os/x86_64/"
# Last-resort snapshot for the retired Neofetch script only. Never mix
# historical libraries with the current repositories.
NEOFETCH_ARCHIVE = "https://archive.archlinux.org/repos/2024/06/01/extra/os/x86_64/"
DB_LIMIT = 32 << 20
PACKAGE_LIMIT = 128 << 20
EXPANDED_LIMIT = 256 << 20
NAME = re.compile(r"[a-z0-9][a-z0-9+._-]{0,62}")
VERSION = re.compile(r"(?:[0-9]+:)?[A-Za-z0-9_+~][A-Za-z0-9._+~-]{0,126}")
INVALID = "Invalid Pacman metadata"
UNAVAILABLE = "Pacman database unavailable"
FAILED = "Pacman mirror request failed"
TLS = "Pacman mirror TLS failure"


def check_url(url):
    parsed = urlsplit(url)
    if (parsed.scheme != "https" or not parsed.hostname or parsed.username is not None
            or parsed.password is not None):
        raise ValueError(TLS)


class HTTPSOnly(HTTPRedirectHandler):
    max_redirections = 4

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        check_url(newurl)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def transfer(response, dst, limit, too_large, deadline):
    check_url(response.geturl())
    if response.status != 200:
        raise ValueError(FAILED)
    declared = response.headers.get("Content-Length")
    if declared is not None:
        if not re.fullmatch(r"[0-9]{1,12}", declared):
            raise ValueError(FAILED)
        declared = int(declared)
        if declared > limit:
            raise ValueError(too_large)

    digest = hashlib.sha256()
    size = 0
    while True:
        if time.monotonic() >= deadline:
            raise TimeoutError()
        block = response.read(min(65536, limit - size + 1))
        if not block:
            break
        size += len(block)
        if size > limit:
            raise ValueError(too_large)
        dst.write(block)
        digest.update(block)
    if not size or (declared is not None and size != declared):
        raise ValueError(FAILED)
    return size, digest.hexdigest()


def download(url, dst, limit, too_large):
    check_url(url)
    opener = build_opener(HTTPSOnly(), HTTPSHandler(context=ssl.create_default_context()))
    request = Request(url, headers={"Accept-Encoding": "identity", "User-Agent": "Usherb/1"})
    deadline = time.monotonic() + 80
    # Retry a transient transport failure once. Never retry a trust failure,
    # malformed metadata or a rejected package with weaker checks.
    for attempt in range(2):
        dst.seek(0)
        dst.truncate()
        try:
            with opener.open(request, timeout=15) as response:
                return transfer(response, dst, limit, too_large, deadline)
        except HTTPError as exc:
            exc.close()
            if exc.code not in (408, 429, 500, 502, 503, 504):
                raise ValueError(FAILED) from exc
        except URLError as exc:
            cause = exc.reason
            if isinstance(cause, ssl.SSLError):
                raise ValueError(TLS) from exc
            retry = (isinstance(cause, (ConnectionError, TimeoutError)) or
                     isinstance(cause, socket.gaierror) and cause.errno == socket.EAI_AGAIN)
            if not retry:
                raise ValueError(FAILED) from exc
        except ssl.SSLError as exc:
            raise ValueError(TLS) from exc
        except (ConnectionError, IncompleteRead):
            pass
        except HTTPException as exc:
            raise ValueError(FAILED) from exc
        if not attempt:
            time.sleep(0.25)
    raise ValueError(FAILED)


def database(repo, work, base):
    # Reuse the compressed index for dependencies in this request only.
    path = work / ("neofetch.db" if base == NEOFETCH_ARCHIVE else repo + ".db")
    if path.is_symlink():
        raise ValueError(UNAVAILABLE)
    if path.exists():
        if not path.is_file() or not 0 < path.stat().st_size <= DB_LIMIT:
            raise ValueError(UNAVAILABLE)
        return path
    with tempfile.TemporaryDirectory(dir=work) as staging:
        fresh = Path(staging) / path.name
        with fresh.open("wb") as tmp:
            download(base + repo + ".db", tmp, DB_LIMIT, UNAVAILABLE)
        fresh.replace(path)
    return path


def parse_desc(data, name, directory):
    fields = {}
    for block in data.split(b"\n\n"):
        lines = block.splitlines()
        if not lines or lines[0] not in (b"%NAME%", b"%VERSION%", b"%ARCH%",
                                         b"%FILENAME%", b"%SHA256SUM%", b"%CSIZE%"):
            continue
        if len(lines) != 2 or lines[0] in fields or not lines[1].isascii():
            raise ValueError(INVALID)
        fields[lines[0]] = lines[1].decode("ascii")
    if fields.get(b"%NAME%") != name:
        return None  # The same prefix can also name a sibling package.
    version = fields.get(b"%VERSION%", "")
    arch = fields.get(b"%ARCH%")
    filename = fields.get(b"%FILENAME%", "")
    digest = fields.get(b"%SHA256SUM%", "")
    if arch not in ("x86_64", "any"):
        raise ValueError("Unsupported package architecture")
    if len(version) > 128 or not VERSION.fullmatch(version):
        raise ValueError(INVALID)
    # The epoch, when present, may be omitted from the on-disk filename.
    stems = {name + "-" + version, name + "-" + version.split(":")[-1]}
    if directory not in stems or filename not in {f"{s}-{arch}.pkg.tar.zst" for s in stems}:
        raise ValueError(INVALID)
    if not re.fullmatch(r"[0-9a-f]{64}", digest):
        raise ValueError("Pacman archive missing SHA-256 metadata")
    size = fields.get(b"%CSIZE%")
    if size is not None:
        if not re.fullmatch(r"[1-9][0-9]{0,11}", size):
            raise ValueError(INVALID)
        size = int(size)
        if size > PACKAGE_LIMIT:
            raise ValueError("Pacman archive too large")
    return filename, version, arch, digest, size


def lookup(index, name):
    # No extraction to the host filesystem. Limit both uncompressed index
    # size and per-entry metadata; skip unrelated packages without decoding.
    try:
        with tarfile.open(index, "r|*") as db:
            for i, member in enumerate(db):
                if i >= 100000 or member.size < 0 or member.offset_data + member.size > EXPANDED_LIMIT:
                    raise ValueError(UNAVAILABLE)
                if not member.isfile() or not member.name.endswith("/desc"):
                    continue
                directory, _, leaf = member.name.removeprefix("./").partition("/")
                if leaf != "desc" or directory in ("", ".", ".."):
                    raise ValueError(INVALID)
                if not directory.startswith(name + "-"):
                    continue
                if member.size > 1 << 20:
                    raise ValueError(UNAVAILABLE)
                match = parse_desc(db.extractfile(member).read(), name, directory)
                if match is not None:
                    return match
    except TimeoutError:
        raise
    except (tarfile.TarError, EOFError, OSError) as exc:
        raise ValueError(UNAVAILABLE) from exc
    return None


def fetch(name, work):
    """Return (verified temporary package path, exact version, architecture)."""
    if not isinstance(name, str) or not NAME.fullmatch(name):
        raise ValueError("Invalid package request")
    work = Path(work)
    mirrors = [(repo, BASE.format(repo)) for repo in ("core", "extra")]
    if name == "neofetch":
        mirrors.append(("extra", NEOFETCH_ARCHIVE))
    for repo, base in mirrors:
        record = lookup(database(repo, work, base), name)
        if record is None:
            continue
        filename, version, arch, expected, size = record
        with tempfile.NamedTemporaryFile(dir=work, suffix=".pkg.tar.zst", delete=False) as dst:
            path = Path(dst.name)
            try:
                length, digest = download(base + filename, dst, PACKAGE_LIMIT,
                                          "Pacman archive too large")
                if digest != expected or (size is not None and length != size):
                    raise ValueError("Pacman archive checksum mismatch")
                dst.flush()
            except BaseException:
                path.unlink(missing_ok=True)
                raise
        return path, version, arch
    raise ValueError("No matching Arch mirror package")
