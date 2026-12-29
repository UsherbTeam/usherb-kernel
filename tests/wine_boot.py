# SPDX-License-Identifier: GPL-2.0-only
"""Isolated guest diagnostics for the Valve Wine preloader and wineboot."""
import hashlib
import importlib.machinery
import importlib.util
import os
import re
from pathlib import Path
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time

BASE = Path("/usr/lib/usherb/wineboot")
PROTON = Path("/usr/lib/usherb/proton11")
SYSTEM = Path("/usr/lib/wine")
HOME = Path("/home/games")
TMP = Path("/tmp/games")
BOOT = BASE / "lib/wine"
WINDOWS = "x86_64-windows"
UNIX = "x86_64-unix"


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def nt(path):
    return r"\\?\unix" + os.fspath(path).replace("/", "\\")


def environment(scratch, boot):
    # Use Valve's own environment setup without claiming that the full
    # Steam helper, Proton distribution or runtime is available.
    client = scratch / "client"
    client.mkdir(mode=0o700)
    os.environ.clear()
    os.environ.update(HOME=str(HOME), TMPDIR=str(TMP), PATH="/usr/bin:/bin",
                      LC_ALL="en_US.UTF-8", HOST_LC_ALL="en_US.UTF-8",
                      STEAM_COMPAT_DATA_PATH=str(scratch),
                      STEAM_COMPAT_CLIENT_INSTALL_PATH=str(client))
    sys.path.insert(0, str(PROTON))
    loader = importlib.machinery.SourceFileLoader("valve_proton", str(PROTON / "proton"))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    proton = importlib.util.module_from_spec(spec)
    loader.exec_module(proton)
    proton.g_proton = proton.Proton(str(PROTON))
    proton.g_compatdata = proton.CompatData(str(scratch))
    proton.g_session = proton.Session()
    proton.g_session.init_wine()
    proton.g_session.init_session(update_prefix_files=False)
    env = proton.g_session.env
    require(Path(env["WINEPREFIX"]) == scratch / "pfx", "Unexpected prefix")
    require("SteamGameId" not in env and "SteamAppId" not in env, "Expected offline test")
    # Wine imports WINEPATH as Windows PATH. The test executable has
    # no adjacent DLLs. No DLLs are copied into a writable directory.
    roots = [BOOT, SYSTEM] if boot else [SYSTEM]
    env.update(WINELOADERNOEXEC="1", WINESERVER="/usr/bin/wineserver",
               WINEDLLPATH=":".join(str(root) for root in roots),
               LD_LIBRARY_PATH=":".join(str(root / UNIX) for root in roots),
               WINEPATH=";".join(nt(root / WINDOWS) for root in roots),
               WINEDEBUG="-all,err+all,trace+loaddll,trace+wineboot,trace+rundll32,trace+process")
    return proton


def wait_server(env, identity):
    subprocess.run(["/usr/bin/wineserver", "-w"], env=env, check=True, timeout=30)
    socket = TMP / f".wine-1000/server-{identity.st_dev:x}-{identity.st_ino:x}/socket"
    deadline = time.monotonic() + 10
    while True:
        try:
            os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            if not os.path.lexists(socket):
                return
        require(time.monotonic() < deadline, "Wine descendants still present")
        time.sleep(0.02)


def copy_program(source, directory, *, name=None):
    # The read-only source was SHA-256 checked when packaging the image.
    # Check the copy before handing the prefix to any Wine process.
    target = directory / (name or source.name)
    data = source.read_bytes()
    with target.open("xb") as f:
        f.write(data)
    require(data and hashlib.sha256(target.read_bytes()).digest() == hashlib.sha256(data).digest(),
            f"Wine test program copy mismatch for {source.name}")


def check_layout(prefix):
    devices = prefix / "dosdevices"
    require(not devices.is_symlink() and (devices / "c:").readlink() == Path("../drive_c") and
            not os.path.lexists(devices / "z:"), "Unexpected Wine drive mapping")
    for folder in (BASE / "apps", prefix / "drive_c/windows/system32"):
        require(not any(p.suffix.lower() == ".dll" for p in folder.iterdir()),
                "Expected a DLL-free application directory and system32")


def prepare_prefix(scratch, mode):
    prefix = scratch / "pfx"
    system32 = prefix / "drive_c/windows/system32"
    system32.mkdir(mode=0o700, parents=True)
    # Wine creates Z: pointing at / if it must create dosdevices itself.
    # Prepare only the private C: before any Wine invocation in every mode.
    devices = prefix / "dosdevices"
    devices.mkdir(mode=0o700)
    (devices / "c:").symlink_to("../drive_c")
    if mode != "--preloader":
        # Wine always starts wineboot --init, even for Session.run.
        # The bootstrap and helper tests use a private loader for Win64 children.
        for name in ("wine64", "wine64-preloader"):
            require((BOOT / "i386-unix" / name).is_file(), f"Missing Win64 child loader {name}")
        (system32.parent / "temp").mkdir(mode=0o700)
        for name in ("wineboot.exe", "rundll32.exe", "services.exe"):
            copy_program(BOOT / WINDOWS / name, system32)
        if mode in ("--helper", "--session-beacon", "--session-lights"):
            copy_program(BOOT / WINDOWS / "steam.exe", system32)
        if mode == "--session-lights":
            copy_program(SYSTEM / WINDOWS / "explorer.exe", system32)
        if mode == "--helper":
            copy_program(BASE / "apps/child.exe", system32)
    check_layout(prefix)
    return prefix


def run_helper(scratch, prefix, mode, lights=None):
    """Run Session.run, its preloader, Valve steam.exe and one fixed child.

    No SteamAppId, account, Steam client data, launch arguments from outside
    the test, or third-party game. The prefix contains no writable DLLs.
    """
    identity = prefix.lstat()
    proton = environment(scratch, True)
    env = proton.g_session.env
    env.update(WINEBOOTSTRAPMODE="1", WINEDEBUG=env["WINEDEBUG"] + ",trace+steam")
    cwd = prefix / "drive_c"
    if mode == "--session-lights":
        # No paths, launch arguments or environment settings come from the
        # payload. The board and save drive were verified before this call.
        folder, auth, profile = lights
        env.update(profile)
        env.update(DISPLAY=":7", XAUTHORITY=auth, XMODIFIERS="@im=local",
                   GALLIUM_DRIVER="llvmpipe", LP_NUM_THREADS="1", LIBGL_ALWAYS_SOFTWARE="1",
                   MESA_SHADER_CACHE_DISABLE="true", WINEDEBUG="-all")
        cwd = scratch / "game"
        args = [r"G:\bin\board.exe"] if folder else [r"G:\game.exe", "--play"]
        require(proton.g_proton.host_pe_arch == WINDOWS and not proton.g_session.cmdlineappend
                and not proton.g_session.remote_debug_cmd, "Unexpected Valve launch options")
    elif mode == "--session-beacon":
        args = [nt(SYSTEM / WINDOWS / "beacon.exe")]
    else:
        require(mode == "--helper", "Unknown Valve helper test")
        args = [r"C:\windows\system32\child.exe", "board one", "", "Маяк"]
    # Use the private distribution tree instead of modifying the system
    # layout or invoking the customer's client. Preserve Session.run itself.
    proton.g_proton.lib_dir = str(BOOT.parent)
    old_cwd, argv = os.getcwd(), sys.argv
    try:
        os.chdir(cwd)
        sys.argv = [str(PROTON / "proton"), "waitforexitandrun", *args]
        wait_server(env, identity)
        rc = proton.g_session.run()
        if lights is None:
            print("Valve Proton Session.run child status", rc, file=sys.stderr, flush=True)
        wait_server(env, identity)
    finally:
        sys.argv = argv
        os.chdir(old_cwd)
    if mode != "--helper":
        require(isinstance(rc, int) and 0 <= rc <= 255, "Unexpected Valve helper status")
        return rc
    result = prefix / "drive_c/child-result.dat"
    require(rc == 80 and stat.S_ISREG(result.lstat().st_mode) and
            result.read_bytes() == b"Proton PE64 child and Unicode arguments OK\n",
            "The original Valve helper did not complete the Win32 child")
    return 0


def check(scratch, prefix, boot):
    identity = prefix.lstat()
    if boot:
        wine = BOOT / UNIX / "wine"
        args = [nt(BASE / "apps/prefix.exe"), "--check"]
        result = 79
        message = b"Wineboot Win32 paths and volatile environment OK\r\n"
    else:
        wine = SYSTEM / UNIX / "wine"
        args = [nt(BASE / "apps/argv.exe"), "two words", "", "$HOME; $(exit 9)", 'say"hi', "Маяк"]
        result = 78
        message = b"Wine MSVCRT Unicode argv OK\r\n"
    env = environment(scratch, boot).g_session.env
    # This is the explicit ELF preloader + loader invocation used by
    # Session.run, with just our own approved PE in place of steam.exe.
    with (scratch / "stdout").open("x+b", buffering=0) as capture:
        proc = subprocess.Popen([BASE / "wine-preloader", wine, *args], env=env,
                                cwd=prefix / "drive_c", stdout=capture, stdin=subprocess.DEVNULL,
                                start_new_session=True)
        try:
            rc = proc.wait(timeout=240 if boot else 100)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait(timeout=5)
            raise
        wait_server(env, identity)
        capture.seek(0)
        data = capture.read(256)
    if boot and rc in (72, 73, 74):
        missing = {72: "PreInstall winsysdir", 73: "DefaultInstall SystemRoot", 74: "volatile CLIENTNAME"}
        raise ValueError(f"PE status {rc}, missing or incorrect {missing[rc]}")
    require(rc == result and data == message, f"PE status {rc}, output length {len(data)}")
    if boot:
        timestamp = (prefix / ".update-timestamp").read_bytes()
        require(timestamp.strip().isdigit() and (prefix / "system.reg").stat().st_size > 128,
                "Wineboot did not persist its installation")
    sys.stdout.buffer.write(data)
    sys.stdout.flush()


def run_private(mode, lights=None):
    require(os.getuid() == os.geteuid() == os.getgid() == os.getegid() == 1000 and
            TMP.samefile("/tmp") and HOME.is_dir() and not os.path.lexists("/home/steam") and
            not os.path.lexists("/home/guest"), "Expected the private game profile")
    os.umask(0o077)
    scratch = Path(tempfile.mkdtemp(prefix="valve-boot-", dir=TMP))
    before = scratch.lstat()
    require(stat.S_ISDIR(before.st_mode) and before.st_uid == 1000 and not before.st_mode & 0o077,
            "Unexpected scratch directory")
    try:
        prefix = prepare_prefix(scratch, mode)
        if mode == "--session-lights":
            code = run_lights(scratch, prefix, *lights)
        elif mode in ("--helper", "--session-beacon"):
            code = run_helper(scratch, prefix, mode)
        else:
            check(scratch, prefix, mode == "--prefix")
            code = 0
        check_layout(prefix)
        # Work only beneath the original parent, after Wine has stopped.
        # The prefix can contain drive symlinks. Never descend into them.
        parent = os.open(TMP, os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            now = os.stat(scratch.name, dir_fd=parent, follow_symlinks=False)
            require(os.path.samestat(before, now) and shutil.rmtree.avoids_symlink_attacks,
                    "Refusing unsafe cleanup")
            shutil.rmtree(scratch.name, dir_fd=parent)
        finally:
            os.close(parent)
    except Exception:
        print(f"Retaining test prefix {scratch}", file=sys.stderr)
        raise
    return code


def beacon_session():
    """Only the tool's fixed, SHA-checked offline Beacon Run handoff."""
    require(Path(__file__) == BASE / "test.py" and sys.flags.isolated and sys.flags.no_site and
            sys.argv == ["/usr/share/usherb/proton_steam.py", "--isolated-game", "--session-beacon"],
            "Expected the packaged compatibility tool")
    require(all(stat.S_ISFIFO(os.fstat(fd).st_mode) for fd in (0, 1)),
            "Expected private Beacon Run pipes")
    verify_valve()
    return run_private("--session-beacon")


def verify_valve():
    # git hash-object identities from ValveSoftware/Proton at e78e1232.
    for name, expected in (("proton", "268d6e0039278633fc4aaee3c230643743203fcb"),
                           ("filelock.py", "4c981672bc5b97bfff0ddb8aad9402c61c39d1bf")):
        path = PROTON / name
        info = path.lstat()
        require(stat.S_ISREG(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o222,
                f"Expected an immutable copy of {name}")
        data = path.read_bytes()
        header = f"blob {len(data)}\0".encode("ascii")
        require(hashlib.sha1(header + data).hexdigest() == expected, f"Unexpected Valve {name}")


def run_lights(scratch, prefix, directory, board, auth):
    """Run exactly one of the packaged graphical fixtures on xsession's :7."""
    tool = sys.modules["__main__"]
    game = scratch / "game"
    game.mkdir(mode=0o700)
    devices = prefix / "dosdevices"
    (devices / "g:").symlink_to(game)
    profile = {}
    folder = board is not None
    if folder:
        binary = game / "bin"
        binary.mkdir(mode=0o700)
        copy_program(SYSTEM / WINDOWS / "folder.exe", binary, name="board.exe")
        with (binary / "board.bin").open("xb") as stream:
            stream.write(board)
        profile = tool.save_drive(directory, devices)
        saved = directory / "saves/Player/Saved Games"
        path = saved / "board.sav"
        if board == b"LOAD v1":
            require(tool.read_regular(path, 6, private=True) == b"WIN3/3", "Missing prior save")
        else:
            require(not os.path.lexists(path), "Refusing to overwrite an existing save")
    else:
        copy_program(SYSTEM / WINDOWS / "gdi.exe", game, name="game.exe")

    # The viewer deliberately discards game output. Verify the PE's own
    # completion records here, without forwarding text to the desktop.
    expected = (b"Wine GDI DIB PatBlt BitBlt GetPixel OK\r\n"
                b"Beacon Lights Win32 three clicks OK\r\n")
    with (scratch / "stdout").open("x+b", buffering=0) as capture:
        previous = os.dup(1)
        try:
            os.dup2(capture.fileno(), 1)
            rc = run_helper(scratch, prefix, "--session-lights", (folder, auth, profile))
        finally:
            os.dup2(previous, 1)
            os.close(previous)
        capture.seek(0)
        require(rc == (0 if folder else 89) and capture.read(len(expected) + 1) == expected,
                "Valve graphical child did not complete")
    require((devices / "g:").readlink() == game, "Unexpected game drive")
    if folder:
        require((devices / "s:").readlink() == directory / "saves" and
                tool.owned_dir(saved) == saved and tool.read_regular(path, 6, private=True) == b"WIN3/3",
                "The Win32 board did not preserve its private save")
    return 0


def lights_session(data):
    """Entry only from the tool's verified, sealed, offline play-window handoff."""
    tool = sys.modules["__main__"]
    launcher = "/usr/share/usherb/proton_steam.py"
    require(Path(__file__) == BASE / "test.py" and tool.__file__ == launcher and
            sys.flags.isolated and sys.flags.no_site and tool.GAME and
            sys.argv in ([launcher, "--play-window", "0"], [launcher, "--play-window", "4294967294"]),
            "Expected the diagnostic Steam Play viewer")
    auth = os.environ.get("XAUTHORITY", "")
    require(os.environ.get("DISPLAY") == ":7" and
            re.fullmatch(r"/run/user/1000/\.Xauthority-[0-9a-f]{32}", auth) and
            not any(key in os.environ for key in ("SteamAppId", "SteamGameId", "DBUS_SESSION_BUS_ADDRESS")),
            "Missing private game display")
    verify_valve()
    # This file is present only on images explicitly built for the GUI
    # diagnostic. The authenticated X server and sealed fd were checked by
    # the static tool before starting the isolated Python interpreter.
    manifest = BASE / "session-play.sha256"
    files = (SYSTEM / WINDOWS / "gdi.exe", SYSTEM / WINDOWS / "folder.exe",
             BOOT / WINDOWS / "steam.exe", SYSTEM / WINDOWS / "explorer.exe")
    for path in (manifest, *files):
        info = path.lstat()
        require(stat.S_ISREG(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o222,
                "Expected read-only diagnostic files")
    hashes = "".join(f"{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.name}\n" for path in files)
    require(manifest.read_bytes() == hashes.encode("ascii"), "Unexpected Wine diagnostic binary")

    # Never extract caller-controlled names. Only one fixed PE and the two
    # seven-byte states of the synthetic board are admitted. Copy the
    # executable from the verified system volume even after an exact match.
    app = sys.argv[2]
    board = None
    if app == "0":
        require(data == files[0].read_bytes(), "Unexpected Beacon Lights image")
    else:
        require(len(data) <= files[1].stat().st_size + 4096, "Unexpected board bundle size")
        records = tool.game_bundle._inspect(data)
        require([(parts, folder) for parts, folder, _ in records] ==
                [(("bin", "board.exe"), False), (("bin",), True), (("bin", "board.bin"), False)]
                and records[0][2] == files[1].read_bytes()
                and records[2][2] in (b"L R L 3", b"LOAD v1"), "Unexpected bundled board")
        board = bytes(records[2][2])
    directory = tool.owned_dir(tool.COMPAT / app / "usherb-pe64", create=True)
    require(not directory.lstat().st_mode & 0o077, "Expected private diagnostic compatdata")
    with tool.session_lock(directory, True):
        return run_private("--session-lights", (directory, board, auth))


def main():
    require(sys.argv[1:] in (["--preloader"], ["--prefix"], ["--helper"]), "Expected one test mode")
    mode = sys.argv[1]
    run_private(mode)
    print("Valve Proton Session.run steam.exe PE64 child OK" if mode == "--helper" else
          "Valve Wine minimal wineboot prefix OK" if mode == "--prefix" else "Valve Wine preloader PE64 OK")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"wineboottest: {error}", file=sys.stderr)
        sys.exit(1)
