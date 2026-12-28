# SPDX-License-Identifier: GPL-2.0-only
"""Test the Valve client container and X11 before an entire client OTA.

No guest archives are extracted onto the host. The private root is made
via Usherb's actual Home code, never uploaded, and deleted at test exit.
Only the pinned SteamRT archive is used here. No Steam client or account.
"""
from pathlib import Path
import stat
import struct
import subprocess as sp
import sys
import zipfile

from boot import ROOT

sys.path.insert(0, str(ROOT / "host"))
import home_disk
import steam_client as steam


def emit(stream, kind, path, length=0):
    name = path.encode("utf-8")
    if len(name) + len("/home/guest/.local/share/Steam/") >= 512:
        raise ValueError("Guest path too long")
    stream.write(struct.pack("<III", kind, len(name), length))
    stream.write(name)


def populate(package, stream):
    entries = {}
    dirs = {"steamrt64"}
    size = 0
    for member in package.infolist():
        path = member.filename.replace("\\", "/").removeprefix("./").rstrip("/")
        if not path.startswith("steamrt64/"):
            continue
        parts = path.split("/")
        if any(p in ("", ".", "..") or len(p.encode()) > 255 for p in parts):
            raise ValueError("Unexpected SteamRT path component")
        for i in range(2, len(parts)):
            dirs.add("/".join(parts[:i]))
        mode = member.external_attr >> 16
        if stat.S_ISDIR(mode) or member.filename.endswith(("/", "\\")):
            dirs.add(path)
            continue
        if path in entries or stat.S_IFMT(mode) not in (0, stat.S_IFREG, stat.S_IFLNK):
            raise ValueError("Unexpected SteamRT object")
        size += member.file_size
        if member.file_size > 128 << 20 or size > 1 << 30:
            raise ValueError("Unexpected SteamRT tree size")
        entries[path] = member
    if dirs.intersection(entries) or len(entries) + len(dirs) > 40000:
        raise ValueError("Ambiguous or oversized SteamRT tree")
    expected = [steam.RUNTIME + "run", steam.LIBEXEC + "srt-client-container",
                steam.PV + "bin/pressure-vessel-wrap", steam.LIBEXEC + "pv-adverb"]
    if any(path not in entries for path in expected):
        raise ValueError("Incomplete SteamRT container")
    for path in sorted(dirs - {"steamrt64"}):
        emit(stream, 1, path)
    for path, member in entries.items():
        mode = member.external_attr >> 16
        if stat.S_ISLNK(mode):
            if not 0 < member.file_size < 512:
                raise ValueError("Unexpected SteamRT link size")
            kind = 2
        else:
            kind = 4 if mode & 0o111 or path in steam.PROGRAMS or path in steam.SCRIPTS else 3
        emit(stream, kind, path, member.file_size)
        with package.open(member) as content:
            while chunk := content.read(128 << 10):
                stream.write(chunk)
    stream.write(bytes(12))
    print("SteamRT pinned fixture", len(entries), "files/links,", size, "bytes", flush=True)


def test(session, runtime_abi):
    disk = Path.cwd() / "data.raw"
    home_disk.write_image(disk)
    helper = ROOT / "build/steam-home"
    archive = Path("runtime.zip")
    pin, = (p for p in steam.LD_ARCHIVES if "_steamrt64." in p[0])
    if not steam.acquire(archive, *pin):
        raise RuntimeError("Pinned SteamRT archive unavailable")
    with zipfile.ZipFile(archive) as package, disk.open("r+b") as output:
        fd = output.fileno()
        with sp.Popen([helper, str(fd)], stdin=sp.PIPE, pass_fds=(fd,)) as proc:
            with proc.stdin:
                populate(package, proc.stdin)
            if proc.wait():
                raise RuntimeError("Could not prepare SteamRT home")
    archive.unlink()
    with session(disk) as vm:
        try:
            result = vm.run("desktopuser /usr/bin/desktopbus -- /usr/bin/xsession --steamrt-probe"
                            "; echo SRT-STATUS=$?", "SRT-STATUS=0", timeout=250)
            if not all(s in result.splitlines() for s in (
                    "X11 pathname peer verified", "SteamRT 3c X11 draw and readback OK")):
                raise AssertionError("Container display or pixel check missing")
        finally:
            trace = Path("trace.bin").read_bytes()
            events = list(struct.iter_unpack("<HHhH", trace[:len(trace)//8*8]))
            stages = [(p, k) for p, nr, _, k in events if nr == 0x7ff7]
            runtime_abi(events)
            print("SteamRT helpers", stages)
            print("SteamRT process statuses", [(p, k) for p, nr, _, k in events
                                               if nr == 0x7ff6 and k][-32:])
            print("SteamRT private syscall errors", [(p, k, rc) for p, nr, rc, k in events
                                                     if nr == 0x7ff5][-36:])
        sequence = iter(k for _, k in stages)
        if not all(want in sequence for want in (10, 4, 2, 3)):
            raise AssertionError("Expected srt-client-container, wrap, bwrap and pv-adverb")
        print("Valve client container and X11 end-to-end OK")
