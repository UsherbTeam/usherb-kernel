#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""QEMU guestfwd handler. One private stdio connection, never a TCP listener."""
import os
from pathlib import Path
import re
import shutil
import signal
import sys
import tempfile

MAGIC = b"USHERB-PKG-1".ljust(16, b"\0")
SIZE = (24 << 20) + 512
REQUEST = re.compile(rb"GET /v1/(apt|pacman)/([a-z0-9][a-z0-9+._-]{0,62}) HTTP/1\.0\r\n")


def init_disk(path):
    if not os.path.lexists(path):
        with tempfile.NamedTemporaryFile(dir=path.parent) as tmp:
            tmp.write(MAGIC)
            tmp.truncate(SIZE)
            tmp.flush()
            os.fsync(tmp.fileno())
            os.link(tmp.name, path)
    if (path.is_symlink() or not path.is_file() or path.stat().st_size != SIZE or
            not os.access(path, os.W_OK)):
        raise SystemExit("Expected a writable Usherb packages.img. Existing disk left untouched.")
    with path.open("rb") as f:
        if f.read(len(MAGIC)) != MAGIC:
            raise SystemExit("Unrecognized packages.img. Existing disk left untouched.")


def request(src):
    # Bound both the time and space spent servicing an incomplete GET.
    signal.alarm(5)
    match = REQUEST.fullmatch(src.readline(256))
    if not match:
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
            return f"ERROR Missing {tool} on the host. Try the other manager.".encode()
    signal.alarm(105)
    from packages import download_delta
    with tempfile.TemporaryDirectory() as work:
        return download_delta(manager, name, Path(work))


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
        except TimeoutError:
            body = b"ERROR Download timed out."
        except ValueError:
            body = b"ERROR Unsupported package, size, metadata or checksum."
        except Exception:
            body = b"ERROR Download failed. Check package name, host connection and indexes."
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
