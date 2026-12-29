# SPDX-License-Identifier: GPL-2.0-only
"""Test the Valve client container and X11 before an entire client OTA.

No guest archives are extracted onto the host. The private root is made
via Usherb's actual Home code, never uploaded, and deleted at test exit.
One probe draws pixels. A separate offline probe runs the signed-off
client entry point and verifies a fresh startup. Neither test logs in.
"""
import hashlib
import os
from pathlib import Path
import re
import select
import time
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
    if len(name) + len("/home/steam/.local/share/Steam/") >= 512:
        raise ValueError("Guest path too long")
    stream.write(struct.pack("<III", kind, len(name), length))
    stream.write(name)


def populate(package, stream, client=None):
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
    if client:
        for path, data in client.items():
            if path in entries or path in dirs:
                raise ValueError("Unexpected client/runtime overlap")
            emit(stream, 4 if path == "steamrt64/steam" else 3, path, len(data))
            stream.write(data)
    stream.write(bytes(12))
    print("SteamRT pinned fixture", len(entries), "files/links,", size, "bytes", flush=True)


def client_files():
    from steam64_audit import CLIENT, RELEASES, FONTS, STRINGS, SDL, collect_ui
    release = "1797911173"
    prefix = RELEASES[release]
    work = Path.cwd()
    assets = collect_ui(work, release, prefix)
    if set(assets) != {*FONTS, STRINGS, *SDL}:
        raise AssertionError("Original Steam UI resources unavailable")
    pin, = (p for p in steam.ARCHIVES if p[0].startswith(prefix))
    archive = work / "steam64.zip"
    if not steam.acquire(archive, *pin):
        raise AssertionError("Pinned Valve client unavailable")
    with zipfile.ZipFile(archive) as package:
        member, = (m for m in package.infolist()
                   if m.filename.replace(chr(92), "/").removeprefix("./") == CLIENT)
        if not (64 <= member.file_size <= 16 << 20 and
                stat.S_IFMT(member.external_attr >> 16) in (0, stat.S_IFREG)):
            raise ValueError("Unexpected client program")
        data = package.read(member)
        if steam.inspect(work, CLIENT, data)[0] != "amd64":
            raise ValueError("Invalid amd64 client")
        assets[CLIENT] = data
    return assets


def prepare_disk(client=None):
    disk = Path.cwd() / "data.raw"
    home_disk.write_image(disk)
    helper = ROOT / "build/steam-home"
    archive = Path("runtime.zip")
    pin, = (p for p in steam.LD_ARCHIVES if "_steamrt64." in p[0])
    cache = (Path(os.environ["RUNNER_TEMP"]) / "usherb-srt.zip"
             if os.getenv("GITHUB_ACTIONS") == "true" and os.getenv("RUNNER_TEMP") else None)
    if cache and cache.is_file():
        with cache.open("rb") as src:
            if (cache.stat().st_size != pin[1] or
                    hashlib.file_digest(src, "sha256").hexdigest() != pin[2]):
                raise ValueError("SteamRT local archive verification failed")
        archive = cache
    elif not steam.acquire(archive, *pin):
        raise RuntimeError("Pinned SteamRT archive unavailable")
    with zipfile.ZipFile(archive) as package, disk.open("r+b") as output:
        fd = output.fileno()
        with sp.Popen([helper, str(fd)], stdin=sp.PIPE, pass_fds=(fd,)) as proc:
            with proc.stdin:
                populate(package, proc.stdin, client)
            if proc.wait():
                raise RuntimeError("Could not prepare SteamRT home")
    if archive != cache:
        archive.unlink()
    return disk


def test(session, runtime_abi):
    obj = (ROOT / "build/steam-test.so").read_bytes()
    if not 25 << 20 < len(obj) < 26 << 20:
        raise ValueError("Invalid large DSO test")
    disk = prepare_disk({"steamrt64/steam-test.so": obj})
    with session(disk) as vm:
        try:
            result = vm.run("desktopuser --steam /usr/bin/desktopbus -- /usr/bin/xsession --steamrt-probe"
                            "; echo SRT-STATUS=$?", "SRT-STATUS=0", timeout=250)
            if not all(s in result.splitlines() for s in (
                    "X11 anonymous setup refused", "X11 pathname peer verified", "SteamRT 3c X11 draw and readback OK",
                    "SteamRT sh, bash and dirname OK", "SteamRT aliases readable",
                    "SteamRT X11 input context OK",
                    "SteamRT libdbus unique name and Peer.Ping OK",
                    "SteamRT private D-Bus ListNames OK", "SteamRT private D-Bus Peer.Ping OK",
                    "Vulkan 64-bit CPU render pass and 1024 pixels OK",
                    "Vulkan 32-bit CPU render pass and 1024 pixels OK",
                    "Vulkan 64-bit X11 swapchain and 1024 window pixels OK",
                    "Vulkan 32-bit X11 swapchain and 1024 window pixels OK",
                    "SteamRT Vulkan 64-bit spawn 0 wait 0", "SteamRT Vulkan 32-bit spawn 0 wait 0",
                    "Shift Lane X11 display page resident",
                    "Shift Lane GLES2 X11 title, gate and pause pixels OK",
                    "SteamRT Shift Lane spawn 0 wait 0",
                    "SteamRT 25 MiB dlopen, alias and private BSS OK",
                    "SteamRT private XDG runtime directory OK",
                    "SteamRT two independent 25 MiB IPC channels OK",
                    "lsof identified both TCP owners and respected dumpability OK",
                    "SteamRT profile lock, cookies and session socket OK",
                    "SteamRT nested PID rendezvous and child IPC OK",
                    "SteamRT histogram and read-only field trial across fork OK",
                    "SteamRT nested process descriptor audit OK",
                    "SteamRT 128 KiB shared IPC, descriptor passing and epoll OK",
                    "SteamRT user, PID, network, filesystem and credentials OK")):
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
        # A concurrent Xvfb or Mesa fork can retain much more. Count
        # only the child that actually ran the large DSO's code.
        pid, = map(int, re.findall(r"^SteamRT DSO child (\d+)\r?$", result, re.M))
        shared_kib, = (units * 64 for p, event, _, units in events
                       if p == pid and event == 0x7f0e)
        if shared_kib < 24 * 1024:
            raise AssertionError("Large read-only file was copied eagerly on fork")
        print("SteamRT large DSO fork retained KiB", shared_kib)
        avoided = sum(units * 64 for p, event, _, units in events
                      if p == pid and event == 0x7f18)
        if avoided < 24 * 1024:
            raise AssertionError("Guest read an already mapped library again from IDE")
        print("SteamRT second DSO mapping reused KiB", avoided)
        sequence = iter(k for _, k in stages)
        if not all(want in sequence for want in (10, 4, 2, 3)):
            raise AssertionError("Expected srt-client-container, wrap, bwrap and pv-adverb")
        print("Valve client container and X11 end-to-end OK")

    # Reuse the installed runtime from Home with the normal launcher. This
    # boot uses the ordinary desktop account and has no network interface.
    from xdesktop import run_shift_lane
    with session(disk, as_user=True) as vm:
        run_shift_lane(vm, runtime=True)


def offline_client(session, runtime_abi, issue, read_logs):
    """Diagnose the final executable in the real mount tree without
    simulating the install database, updater flags or network. The full
    F3 run from an empty Home remains the only online UI check."""
    disk = prepare_disk(client_files())
    cmd = "desktopuser --steam /usr/bin/desktopbus -- /usr/bin/xsession --steamrt-client"
    with session(disk) as vm:
        vm.process.stdin.write((cmd + "; echo CLIENT-STATUS=$?\n").encode())
        vm.process.stdin.flush()
        log = bytearray()
        deadline = time.monotonic() + 160
        while time.monotonic() < deadline:
            if not select.select([vm.process.stdout], [], [], .25)[0]:
                continue
            data = os.read(vm.process.stdout.fileno(), 8192)
            if not data:
                raise AssertionError("Guest stopped in the SteamRT client check")
            log.extend(data)
            if b"CPU fault vector=" in log or len(log) > 1024 * 1024:
                raise AssertionError("Guest fault or excessive diagnostic output")
            if b"\nCLIENT-STATUS=" in log:
                break
        for line in log.decode("ascii", "replace").splitlines():
            if message := issue(line):
                print("SteamRT client stage", message)
        trace = Path("trace.bin").read_bytes()
        events = list(struct.iter_unpack("<HHhH", trace[:len(trace)//8*8]))
        stages = [(p, k) for p, nr, _, k in events if nr == 0x7ff7]
        print("SteamRT client exec classes", stages)
        print("SteamRT client statuses", [(p, k) for p, nr, _, k in events if nr == 0x7ff6][-36:])
        runtime_abi(events)
        for pid, kind in stages[-10:]:
            if kind in (1, 5):
                print("SteamRT client failures", pid,
                      [(k, rc) for p, nr, rc, k in events if p == pid and nr == 0x7ff5][-40:])
    counts = read_logs(disk)
    sequence = iter(k for _, k in stages)
    if not all(want in sequence for want in (10, 4, 2, 3, 1)):
        raise AssertionError("Valve client was not executed inside SteamRT")
    if b"User fault vector=" in log or b"Fatal Assertion Failed" in log:
        raise AssertionError("Valve client faulted inside SteamRT")
    # This disk has no installed manifest and intentionally has no NIC.
    # Require the actual updater exchange and matching wait statuses, not
    # just exec of the main binary or a nonempty log left by the launcher.
    clients = [p for p, k in stages if k == 1]
    status = {p: k for p, nr, _, k in events if nr == 0x7ff6}
    if not any(counts.values()) and b"Steam Client launched with:" not in log:
        if not (len(clients) >= 2 and status.get(clients[0]) == 254 << 8 and
                status.get(clients[1]) == 0 and
                log.count(b"CProcessEnvironmentManager is ready") >= 2 and
                b"No more messages are expected" in log):
            raise AssertionError("Missing Steam client and updater handshake")
        print("SteamRT offline bootstrap and UI child finished (254/0). No installed client tested.")
    else:
        print("SteamRT client wrote startup logs. No login or download tested.")
