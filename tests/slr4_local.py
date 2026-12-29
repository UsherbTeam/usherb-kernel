# SPDX-License-Identifier: GPL-2.0-only
"""Offline guest exercise of a local SLR4 installed in the Steam profile.

No application paths are supplied by the user. No Steam client, network,
account or game credentials are needed. Both programs come from the
immutable guest disk. The private destination is a disposable VM overlay.
"""
import fcntl
import os
import stat
import subprocess
import sys

sys.path.insert(0, "/usr/share/usherb")
import slr4_inventory as inventory
import slr4_stage as stage
sys.path.pop(0)

GAME = "/home/games"
TOOL = "/usr/lib/usherb/steam-pe64/proton"
PROGRAM = "/usr/lib/wine/x86_64-windows/beacon.exe"
GDI = "/usr/lib/wine/x86_64-windows/gdi.exe"
ABI = "/run/host/usr/bin/slr4-abi"
# Compact transport reference computed for the exact release in inventory.
# Never accept a digest supplied by the process sending the files.
TRANSPORT = (19560,
             bytes.fromhex("d27b74a2224bd2eb2faab0d1dfb751c0b9325a97082aa3fcbd9e09e8d78fe351"))
UID = inventory.UID
require = inventory.require


def send(layout, window):
    require(os.getenv("HOME") == inventory.HOME and not os.access(GAME, os.F_OK))
    source = (inventory.HOME, inventory.ROOT, UID, inventory.EXPECTED, layout)
    # First verify the complete source. Only hashes of bounded records
    # are retained between passes. Recheck each record before transmission.
    plan = stage.plan_transfer(*source)
    manifest = plan.encode()
    pin = len(plan.parts), stage.fingerprint(manifest)
    require(pin == TRANSPORT)
    print("SLR4 local transfer manifest", pin[0], pin[1].hex(), flush=True)
    print("SLR4 local Steam inventory and transfer plan OK", flush=True)
    client = inventory.HOME + "/.local/share/Steam"
    env = dict(STEAM_COMPAT_CLIENT_INSTALL_PATH=client,
               STEAM_COMPAT_DATA_PATH=client + "/steamapps/compatdata/0",
               STEAM_COMPAT_APP_ID="0")
    program = GDI if window else PROGRAM
    with subprocess.Popen([TOOL, "waitforexitandrun", program], env=env, close_fds=True,
                          stdin=subprocess.PIPE, bufsize=inventory.BLOCK) as process:
        try:
            with process.stdin:
                require(process.stdin.write(manifest) == len(manifest))
                stage.transmit(plan, process.stdin, *source)
            status = process.wait(timeout=420)
        finally:
            if process.poll() is None:
                process.kill()
    if window:
        require(status == 89)
        print("SLR4 verified local runtime returned Beacon Lights status 89 OK", flush=True)
    else:
        require(status == 74)
        print("SLR4 verified local runtime returned Beacon Run status 74 OK", flush=True)
    return status


def display_env():
    authority = os.environ.get("XAUTHORITY", "")
    start = "/run/user/1000/.Xauthority-"
    suffix = authority[len(start):]
    require(os.getenv("DISPLAY") == ":8" and authority.startswith(start)
            and len(suffix) == 32 and all(ch in "0123456789abcdef" for ch in suffix))
    return dict(DISPLAY=":8", XAUTHORITY=authority, XDG_SESSION_TYPE="x11",
                XMODIFIERS="@im=local", EGL_PLATFORM="x11", GALLIUM_DRIVER="softpipe")


def receive(layout, window):
    require(os.getenv("HOME") == GAME and os.getcwd() == GAME
            and not os.access(inventory.HOME, os.F_OK) and not os.access("/home/guest", os.F_OK)
            and not any(k in os.environ for k in (
                "SteamAppId", "STEAM_COMPAT_APP_ID", "STEAM_COMPAT_CLIENT_INSTALL_PATH",
                "DBUS_SESSION_BUS_ADDRESS", "WAYLAND_DISPLAY", "LD_PRELOAD", "PYTHONPATH")))
    if window:
        # The private observer has already checked the RAM object, server
        # PID and a rejected anonymous handshake. Do not copy any cookie.
        display = display_env()
    else:
        require("DISPLAY" not in os.environ and "XAUTHORITY" not in os.environ)
        display = {}
    require(stat.S_ISFIFO(os.fstat(0).st_mode)
            and fcntl.fcntl(0, fcntl.F_GETFL) & os.O_ACCMODE == os.O_RDONLY)
    print("SLR4 local receiver in isolated GAME with one-way input OK", flush=True)
    stream = stage.VerifiedInput(sys.stdin.buffer, TRANSPORT)
    print("SLR4 local manifest verified before unpacking OK", flush=True)
    root = stage.receive(stream, GAME, UID, inventory.EXPECTED, layout)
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
    env.update(display)
    os.execve(program, [program, "--", ABI, "--window" if window else "--approved"], env)
    raise AssertionError("execv returned")


def main():
    require(sys.flags.isolated and sys.flags.no_site and sys.dont_write_bytecode
            and os.getuid() == os.geteuid() == os.getgid() == os.getegid() == UID
            and os.readlink("/proc/self/exe") == "/usr/bin/python3.12")
    os.umask(0o077)
    with open("/usr/share/usherb/slr4-layout.sha256", "rb") as policy:
        layout = policy.read(33)
    require(len(layout) == 32)
    if sys.argv[1:] in (["--send"], ["--send-window"]):
        return send(layout, sys.argv[1] == "--send-window")
    if sys.argv[1:] in (["--receive"], ["--receive-window"]):
        return receive(layout, sys.argv[1] == "--receive-window")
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
