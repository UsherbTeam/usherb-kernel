# SPDX-License-Identifier: GPL-2.0-only
"""Run the project's Beacon Run through the unmodified Proton 11 entry point.

Only the isolated, offline diagnostic image installs this file, under
/run/host inside the guest's Valve game runtime. The host never runs it.
"""
import hashlib
import os
from pathlib import Path
import runpy
import select
import stat
import subprocess
import sys
import time

DIST = Path("/run/host/usr/lib/usherb/slr4-proton11")
PYTHON = "/run/host/usr/bin/python3.12"
PROGRAM = r"\\?\unix\run\host\usr\lib\wine\x86_64-windows\beacon.exe"
GAMES = Path("/home/games")
SERVER = "/run/host/usr/bin/wineserver"


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def inside():
    require(os.getuid() == os.geteuid() == os.getgid() == os.getegid() == 1000
            and sys.flags.isolated and sys.flags.no_site and sys.dont_write_bytecode
            and os.readlink("/proc/self/exe") == PYTHON and Path(__file__) == DIST / "beacon.py"
            and os.getenv("HOME") == str(GAMES), "SLR4 Python pivot")
    require(os.getenv("LD_LIBRARY_PATH") == str(DIST / "python-libs"), "SLR4 library path")
    for path in ("/home/steam", "/home/guest", "/run/host/home/steam", "/run/host/home/guest"):
        require(not os.access(path, os.F_OK), "Unexpected client or desktop profile")
    for key in ("SteamAppId", "STEAM_COMPAT_APP_ID", "STEAM_COMPAT_CLIENT_INSTALL_PATH",
                "DBUS_SESSION_BUS_ADDRESS", "LD_PRELOAD", "PYTHONPATH", "DISPLAY", "XAUTHORITY"):
        require(key not in os.environ, "Unexpected inherited environment")


def verify_program():
    # The same immutable guest volume is visible through /run/host after
    # pivot_root. No client filenames, directory handles or payload FDs are
    # passed through the container. Check the exact approved bytes again.
    base = Path("/run/host/usr/lib")
    pe = base / "wine/x86_64-windows/beacon.exe"
    approval = base / "usherb/steam-pe64/approved-pe64"
    require(pe.is_file() and not pe.is_symlink() and 256 <= pe.stat().st_size <= 16 << 20
            and approval.is_file() and not approval.is_symlink()
            and 0 < approval.stat().st_size <= 4096,
            "Missing SLR4 immutable PE64 input")
    data = pe.read_bytes()
    record = f"{hashlib.sha256(data).hexdigest()} {len(data)} beacon.exe"
    matches = [line for line in approval.read_text(encoding="ascii").splitlines()
               if line.endswith(" beacon.exe")]
    require(matches == [record], "SLR4 approved PE64 changed after pivot")
    print("SLR4 approved PE64 after pivot SHA256 OK", flush=True)


def check_drives(prefix):
    devices = prefix / "dosdevices"
    info = devices.lstat()
    require(stat.S_ISDIR(info.st_mode) and info.st_uid == os.getuid()
            and not info.st_mode & 0o077 and os.listdir(devices) == ["c:"]
            and os.readlink(devices / "c:") == "../drive_c",
            "Unexpected SLR4 diagnostic DOS drive")


def child():
    # The runner pre-created this disposable prefix. Execute Valve's real
    # __main__ with its own filelock module and no implicit user imports.
    check_drives(Path(os.environ["WINEPREFIX"]))
    sys.path.insert(0, str(DIST))
    sys.argv = [str(DIST / "proton"), "runinprefix", PROGRAM]
    runpy.run_path(sys.argv[0], run_name="__main__")
    raise RuntimeError("Missing Proton exit status")


def play(proc):
    moves = b"LSRRS"
    prompt = b"Move > "
    transcript = bytearray()
    sent = 0
    poll = select.poll()
    poll.register(proc.stdout, select.POLLIN)
    deadline = time.monotonic() + 120
    while len(transcript) < 4096:
        remaining = int(1000 * (deadline - time.monotonic()))
        require(remaining > 0 and poll.poll(remaining), "Beacon Run response timeout")
        block = os.read(proc.stdout.fileno(), 4096 - len(transcript))
        if not block:
            break
        transcript.extend(block)
        if transcript.endswith(prompt):
            require(sent < len(moves) and transcript.count(prompt) == sent + 1,
                    "Unexpected game input request")
            require(os.write(proc.stdin.fileno(), moves[sent:sent + 1]) == 1, "Game input failed")
            sent += 1
        if transcript.endswith(b"BEACON RUN WIN 3/3\r\n"):
            break
    code = proc.wait(timeout=45)
    print("SLR4 Beacon Run moves", sent, "bytes", len(transcript), "exit", code, flush=True)
    require(code == 74 and sent == 5 and transcript.startswith(b"BEACON RUN   /   Usherb PE64\r\n")
            and b"Gate 1/5    Beacons 0/3\r\n" in transcript
            and b"Gate 5/5    Beacons 2/3\r\n" in transcript
            and transcript.count(b"Beacon collected!\r\n") == 3
            and transcript.endswith(b"BEACON RUN WIN 3/3\r\n"), "Incomplete PE64 game")
    return code


def probe():
    os.umask(0o077)
    compat = GAMES / (".slr4-beacon-" + os.urandom(8).hex())
    prefix = compat / "pfx"
    cwd = prefix / "drive_c"
    for path in (compat, prefix, cwd, cwd / "windows", cwd / "windows/system32"):
        path.mkdir(mode=0o700)
    # A missing dosdevices directory can trigger Wine's default Z: -> /.
    # This fresh prefix needs only its private C: path, even before -w.
    devices = prefix / "dosdevices"
    devices.mkdir(mode=0o700)
    (devices / "c:").symlink_to("../drive_c")
    check_drives(prefix)
    env = dict(HOME=str(GAMES), TMPDIR="/tmp", PATH="/usr/bin:/bin",
               LD_LIBRARY_PATH=str(DIST / "python-libs"),
               STEAM_COMPAT_DATA_PATH=str(compat), WINEPREFIX=str(prefix),
               LC_ALL="C.UTF-8", HOST_LC_ALL="C.UTF-8",
               WINEARCH="win64", WINESERVER=SERVER, WINEDEBUG="-all,err+all")
    print("SLR4 isolated Proton 11 runinprefix starting", flush=True)
    command = [PYTHON, "-I", "-B", "-S", str(DIST / "beacon.py"), "--child"]
    with subprocess.Popen(command, env=env, cwd=cwd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          bufsize=0, close_fds=True) as proc:
        try:
            code = play(proc)
        finally:
            if proc.poll() is None:
                proc.kill()
    # Do not recurse into a Wine-created directory. The disposable VM
    # volume, including this private prefix, is discarded after the test.
    subprocess.run([SERVER, "-w"], env=env, cwd=cwd, timeout=30, check=True)
    info = prefix.lstat()
    socket = f"/tmp/.wine-1000/server-{info.st_dev:x}-{info.st_ino:x}/socket"
    deadline = time.monotonic() + 10
    while os.path.lexists(socket):
        require(time.monotonic() < deadline, "Wine server busy")
        time.sleep(0.02)
    check_drives(prefix)
    print("SLR4 private C drive only OK", flush=True)
    print("SLR4 Proton 11 runinprefix Beacon Run five moves exit 74 OK", flush=True)
    return code


if __name__ == "__main__":
    inside()
    if sys.argv[1:] == ["--child"]:
        child()
    approved = sys.argv[1:] == ["--approved"]
    require(approved or len(sys.argv) == 1, "Unexpected arguments")
    verify_program()
    status = probe()
    if approved:
        sys.exit(status)
