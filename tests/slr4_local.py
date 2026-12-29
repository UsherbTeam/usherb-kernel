# SPDX-License-Identifier: GPL-2.0-only
"""Offline guest exercise of a local SLR4 installed in the Steam profile.

No application paths are supplied by the user. No Steam client, network,
account or game credentials are needed. Both programs come from the
immutable guest disk. The private destination is a disposable VM overlay.
"""
import fcntl
import hashlib
import os
import stat
import struct
import subprocess
import sys

sys.path.insert(0, "/usr/share/usherb")
import slr4_inventory as inventory
import slr4_stage as stage
sys.path.pop(0)

GAME = "/home/games"
TOOL = "/usr/lib/usherb/steam-pe64/proton"
PROGRAM = "/usr/lib/wine/x86_64-windows/beacon.exe"
ABI = "/run/host/usr/bin/slr4-abi"
UID = inventory.UID
require = inventory.require


def send(layout):
    require(os.getenv("HOME") == inventory.HOME and not os.access(GAME, os.F_OK))
    source = (inventory.HOME, inventory.ROOT, UID, inventory.EXPECTED, layout)
    # First verify the complete source. Only hashes of bounded records
    # are retained between passes. Recheck each record before transmission.
    plan = stage.plan_transfer(*source)
    # This additional reference is derived only after a complete tree match.
    # It allows a future receiver to validate a compact block manifest before
    # creating any files. No user paths or payload bytes are logged.
    digest = hashlib.sha256(b"Usherb SLR4 transfer v1\0")
    digest.update(struct.pack("<I", len(plan.parts)))
    for size, checksum in plan.parts:
        digest.update(struct.pack("<I32s", size, checksum))
    print("SLR4 local transfer manifest", len(plan.parts), digest.hexdigest(), flush=True)
    print("SLR4 local Steam inventory and transfer plan OK", flush=True)
    client = inventory.HOME + "/.local/share/Steam"
    env = dict(STEAM_COMPAT_CLIENT_INSTALL_PATH=client,
               STEAM_COMPAT_DATA_PATH=client + "/steamapps/compatdata/0",
               STEAM_COMPAT_APP_ID="0")
    with subprocess.Popen([TOOL, "waitforexitandrun", PROGRAM], env=env, close_fds=True,
                          stdin=subprocess.PIPE, bufsize=inventory.BLOCK) as process:
        try:
            with process.stdin:
                stage.transmit(plan, process.stdin, *source)
            status = process.wait(timeout=420)
        finally:
            if process.poll() is None:
                process.kill()
    require(status == 74)
    print("SLR4 verified local runtime returned Beacon Run status 74 OK", flush=True)
    return status


def receive(layout):
    require(os.getenv("HOME") == GAME and os.getcwd() == GAME
            and not os.access(inventory.HOME, os.F_OK) and not os.access("/home/guest", os.F_OK)
            and not any(k in os.environ for k in (
                "SteamAppId", "STEAM_COMPAT_APP_ID", "STEAM_COMPAT_CLIENT_INSTALL_PATH",
                "DBUS_SESSION_BUS_ADDRESS", "DISPLAY", "XAUTHORITY", "LD_PRELOAD", "PYTHONPATH")))
    require(stat.S_ISFIFO(os.fstat(0).st_mode)
            and fcntl.fcntl(0, fcntl.F_GETFL) & os.O_ACCMODE == os.O_RDONLY)
    print("SLR4 local receiver in isolated GAME with one-way input OK", flush=True)
    root = stage.receive(sys.stdin.buffer, GAME, UID, inventory.EXPECTED, layout)
    # Do not let an application inherit even the one-way transfer pipe.
    sink = os.open("/dev/null", os.O_RDONLY | os.O_CLOEXEC)
    os.dup2(sink, 0)
    os.close(sink)
    require(not stat.S_ISFIFO(os.fstat(0).st_mode))
    print("SLR4 private copy reverified and transfer input closed OK", flush=True)
    os.chdir(root)
    program = root + "/run"
    env = dict(HOME=GAME, USER="games", LOGNAME="games", SHELL="/bin/bash",
               LANG="en_US.UTF-8", PATH="/usr/lib/usherb-runtime/bin:/usr/bin:/bin",
               TMPDIR="/tmp", XDG_RUNTIME_DIR="/run/user/1000", XDG_DATA_HOME=GAME + "/.local/share",
               PRESSURE_VESSEL_GENERATE_LOCALES="0", PRESSURE_VESSEL_FILESYSTEMS_RW="/run/user/1000",
               MESA_SHADER_CACHE_DISABLE="true", LP_NUM_THREADS="1", LIBGL_ALWAYS_SOFTWARE="1")
    os.execve(program, [program, "--", ABI, "--approved"], env)
    raise AssertionError("execv returned")


def main():
    require(sys.flags.isolated and sys.flags.no_site and sys.dont_write_bytecode
            and os.getuid() == os.geteuid() == os.getgid() == os.getegid() == UID
            and os.readlink("/proc/self/exe") == "/usr/bin/python3.12")
    os.umask(0o077)
    with open("/usr/share/usherb/slr4-layout.sha256", "rb") as policy:
        layout = policy.read(33)
    require(len(layout) == 32)
    if sys.argv[1:] == ["--send"]:
        return send(layout)
    if sys.argv[1:] == ["--receive"]:
        return receive(layout)
    return 125


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        # Fixed stage, exception class and numeric errno only. Library
        # names and paths in exceptions are untrusted and may be private.
        print("SLR4 local transfer failed", type(error).__name__, getattr(error, "errno", 0),
              file=sys.stderr, flush=True)
        sys.exit(126)
