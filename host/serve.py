#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""QEMU guestfwd handler. One private stdio connection, never a TCP listener."""
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile

OLD_MAGIC = b"USHERB-PKG-1".ljust(16, b"\0")
MAGIC = b"USHERB-PKG-2".ljust(16, b"\0")
SIZE = (64 << 20) + 512
SIZES = {MAGIC: SIZE, OLD_MAGIC: (24 << 20) + 512}
REQUEST = re.compile(rb"GET /v1/(apt|pacman)/([a-z0-9][a-z0-9+._-]{0,62}) HTTP/1\.0\r\n")


def init_disk(path):
    if not os.path.lexists(path):
        with tempfile.NamedTemporaryFile(dir=path.parent) as tmp:
            tmp.write(MAGIC)
            tmp.truncate(SIZE)
            tmp.flush()
            os.fsync(tmp.fileno())
            os.link(tmp.name, path)
    if (path.is_symlink() or not path.is_file() or path.stat().st_size not in SIZES.values() or
            not os.access(path, os.W_OK)):
        raise SystemExit("Expected a writable Usherb packages.img. Existing disk left untouched.")
    with path.open("rb") as f:
        if SIZES.get(f.read(len(MAGIC))) != path.stat().st_size:
            raise SystemExit("Unrecognized packages.img. Existing disk left untouched.")


def request(src):
    # Bound both the time and space spent servicing an incomplete GET.
    signal.alarm(5)
    first = src.readline(256)
    match = REQUEST.fullmatch(first)
    if not match:
        if first.startswith((b"GET /v1/apt/", b"GET /v1/pacman/")) and first.endswith(b" HTTP/1.0\r\n"):
            return b"ERROR Invalid package name. Use 1-63 lowercase letters, digits or +._- and start with a letter or digit."
        return b"ERROR Invalid package request."
    for _ in range(24):
        line = src.readline(512)
        if line == b"\r\n":
            break
        if not re.fullmatch(rb"[A-Za-z0-9-]+:[\t\x20-\x7e]*\r\n", line):
            return b"ERROR Invalid header."
    else:
        return b"ERROR Too many headers."
    manager, name = (arg.decode("ascii") for arg in match.groups())
    tools = ("apt-get", "dpkg-deb") if manager == "apt" else ("pacman", "curl", "zstd")
    for tool in tools:
        if not shutil.which(tool):
            return f"ERROR Missing {tool} on the host. Install the required host tool.".encode("ascii")
    signal.alarm(105)
    from packages import download_delta
    with tempfile.TemporaryDirectory() as work:
        return download_delta(manager, name, Path(work))


# Only fixed guest-facing text can cross the host boundary. Package metadata,
# command arguments, URLs, exception details and stderr stay on the host.
DATABASE = b"ERROR Pacman database unavailable. Check host database access and sync status."
STALE = b"ERROR Package rejected by mirror. Check for outdated host indexes or change HTTPS mirror."
TOO_LARGE = b"ERROR Package exceeds the size limit. Choose a smaller package."
BAD_ARCHIVE = b"ERROR Invalid package archive. Check the host mirror and download again."
TIMEOUT = b"ERROR Download timed out. Check the host network and mirror."
FALLBACK = b"ERROR Package import failed. Check host package manager, network and indexes."

# Match only known failure categories from packages.py, including exceptions
# with details appended. Never forward the original message or its suffix.
PACKAGE_ERRORS = (
    ("Dependency limit exceeded", b"ERROR Too many dependencies for one installation."),
    ("Unresolved shared library", b"ERROR A required library has no supported provider. Package not installed."),
    (("Invalid ELF dependency metadata", "Unterminated ELF dynamic table"),
     b"ERROR Invalid ELF dependency information."),
    ("Unsupported Arch Python layout",
     b"ERROR Unsupported Arch Python layout. Use a Python build supported by this Usherb version."),
    ("Missing Python standard library",
     b"ERROR Missing Python standard library. Check the Python package and its version."),
    ("Python runtime too large",
     b"ERROR Python runtime too large for this guest. Use a smaller Python build."),
    ("Python requires a newer glibc",
     b"ERROR Python requires a newer glibc. Update the guest runtime or use a compatible Python build."),
    (("Pacman database unavailable", "Invalid Pacman repo"), DATABASE),
    ("Select an HTTPS Pacman mirror",
     b"ERROR Pacman needs HTTPS. Select an HTTPS mirror on the host."),
    ("Pacman archive checksum mismatch",
     b"ERROR Pacman checksum mismatch. Check host indexes and retry with another HTTPS mirror."),
    ("Need an x86_64 package with a SHA-256",
     b"ERROR Pacman requires an x86_64 package with SHA-256 metadata. Check the host sync database."),
    ("Only x86-64 packages",
     b"ERROR Wrong package architecture. Select an x86-64 package."),
    (("Invalid Pacman metadata", "Invalid package metadata", "Missing package metadata", "Invalid image path"),
     b"ERROR Invalid package metadata. Check the host package source and indexes."),
    (("Invalid package request", "Invalid package name"),
     b"ERROR Invalid package request. Check the manager and package name."),
    ("Downloaded package does not match request",
     b"ERROR Package name mismatch. Check the exact package name and host indexes."),
    ("APT did not return one .deb",
     b"ERROR APT did not return one package. Check the exact amd64 package name."),
    (("APT archive too large", "Pacman archive too large", "Package delta exceeds",
      "ELF payload exceeds", "Image too large"), TOO_LARGE),
    ("Too many package files",
     b"ERROR Too many files for the guest image. Choose a smaller package."),
    (("Could not read package", "Expected .deb or .pkg.tar.zst"), BAD_ARCHIVE),
    (("Conflicting package file", "Conflicting ELF file", "Conflicting objects"),
     b"ERROR Conflicting package files. Use packages from a consistent repository version."),
)


def download_error(exc):
    if isinstance(exc, (TimeoutError, subprocess.TimeoutExpired)):
        return TIMEOUT
    if isinstance(exc, subprocess.CalledProcessError):
        tool = exc.cmd[0] if isinstance(exc.cmd, (list, tuple)) and exc.cmd else None
        if tool == "pacman":
            return b"ERROR Pacman lookup failed. Check the package name and host sync database."
        if tool == "pacman-conf":
            return DATABASE
        if tool == "apt-get":
            return b"ERROR APT download failed. Check the amd64 package name, host indexes and network."
        if tool in ("dpkg-deb", "zstd"):
            return BAD_ARCHIVE
        if tool == "curl":
            return {22: STALE, 28: TIMEOUT, 63: TOO_LARGE}.get(
                exc.returncode, b"ERROR Mirror download failed. Check host network and HTTPS mirror.")
    if isinstance(exc, (tarfile.TarError, EOFError)):
        return BAD_ARCHIVE
    if isinstance(exc, OSError):
        if exc.filename == "pacman-conf":
            return b"ERROR Missing pacman-conf on the host. Check the Pacman installation."
        if exc.filename and str(exc.filename).endswith(".db"):
            return DATABASE
        return b"ERROR Host file access failed. Check tools, permissions and free space."
    if isinstance(exc, ValueError) and exc.args and isinstance(exc.args[0], str):
        reason = exc.args[0]
        if reason.endswith("in the local Pacman sync database"):
            return b"ERROR No matching package in the Pacman database. Refresh the host indexes."
        if reason.endswith(": no supported ELF files"):
            return b"ERROR No compatible x86-64 ELF files. Choose a supported binary package."
        for prefixes, message in PACKAGE_ERRORS:
            if reason.startswith(prefixes):
                return message
    return FALLBACK


def serve():
    # Keep the network stream out of the downloader's stdio and child fds.
    with os.fdopen(os.dup(0), "rb") as src, os.fdopen(os.dup(1), "wb") as dest:
        with open(os.devnull, "r+b") as null:
            for fd in (0, 1, 2):
                os.dup2(null.fileno(), fd)

        def expired(*_):
            raise TimeoutError()

        signal.signal(signal.SIGALRM, expired)
        try:
            body = request(src)
        except Exception as exc:
            body = download_error(exc)
        finally:
            signal.alarm(0)
        # Errors are short textual records. Successful responses are USTAR.
        dest.write(b"HTTP/1.0 200 OK\r\nConnection: close\r\n"
                   b"Content-Type: application/octet-stream\r\n"
                   + f"Content-Length: {len(body)}\r\n\r\n".encode("ascii"))
        dest.write(body)


if __name__ == "__main__":
    if sys.argv[1:] == ["--init"]:
        init_disk(Path("packages.img"))
    elif not sys.argv[1:]:
        serve()
    else:
        raise SystemExit(2)
