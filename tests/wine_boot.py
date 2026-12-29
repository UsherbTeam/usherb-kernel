# SPDX-License-Identifier: GPL-2.0-only
"""Isolated guest diagnostics for the Valve Wine preloader and wineboot."""
import importlib.machinery
import importlib.util
import os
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
    os.environ.clear()
    os.environ.update(HOME=str(HOME), TMPDIR=str(TMP), PATH="/usr/bin:/bin",
                      LC_ALL="en_US.UTF-8", HOST_LC_ALL="en_US.UTF-8",
                      STEAM_COMPAT_DATA_PATH=str(scratch),
                      STEAM_COMPAT_CLIENT_INSTALL_PATH=str(HOME))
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
    # Wine imports WINEPATH as Windows PATH. The test executable has
    # no adjacent DLLs. No DLLs are copied into a writable directory.
    roots = [BOOT, SYSTEM] if boot else [SYSTEM]
    env.update(WINELOADERNOEXEC="1", WINESERVER="/usr/bin/wineserver",
               WINEDLLPATH=":".join(str(root) for root in roots),
               LD_LIBRARY_PATH=":".join(str(root / UNIX) for root in roots),
               WINEPATH=";".join(nt(root / WINDOWS) for root in roots),
               WINEDEBUG="-all,err+all,trace+loaddll,trace+wineboot,trace+process")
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


def check_helper(scratch):
    """Run Session.run, its preloader, Valve steam.exe and one fixed child.

    No SteamAppId, account, Steam client data, launch arguments from outside
    the test, or third-party game. The prefix contains no writable DLLs.
    """
    prefix = scratch / "pfx"
    system32 = prefix / "drive_c/windows/system32"
    system32.mkdir(mode=0o700, parents=True)
    devices = prefix / "dosdevices"
    devices.mkdir(mode=0o700)
    (devices / "c:").symlink_to("../drive_c")
    for src, name in ((BOOT / WINDOWS / "steam.exe", "steam.exe"),
                      (BASE / "apps/child.exe", "child.exe")):
        with src.open("rb") as source, (system32 / name).open("xb") as target:
            shutil.copyfileobj(source, target)
    identity = prefix.lstat()
    proton = environment(scratch, True)
    env = proton.g_session.env
    env.update(WINEBOOTSTRAPMODE="1",
               WINEDEBUG="-all,err+all,trace+loaddll,trace+steam,trace+process")
    # Use the private distribution tree instead of modifying the system
    # layout or invoking the customer's client. Preserve Session.run itself.
    proton.g_proton.lib_dir = str(BOOT.parent) + "/"
    require("SteamGameId" not in env and "SteamAppId" not in env, "Expected offline test")
    old_cwd, argv = os.getcwd(), sys.argv
    try:
        os.chdir(prefix / "drive_c")
        sys.argv = [str(PROTON / "proton"), "waitforexitandrun",
                    r"C:\windows\system32\child.exe", "board one", "", "Маяк"]
        wait_server(env, identity)
        rc = proton.g_session.run()
        print("Valve Proton Session.run child status", rc, flush=True)
        wait_server(env, identity)
    finally:
        sys.argv = argv
        os.chdir(old_cwd)
    result = prefix / "drive_c/child-result.dat"
    require(rc == 80 and result.read_bytes() == b"Proton PE64 child and Unicode arguments OK\n",
            "The original Valve helper did not complete the Win32 child")


def check(scratch, boot):
    prefix = scratch / "pfx"
    system32 = prefix / "drive_c/windows/system32"
    system32.mkdir(mode=0o700, parents=True)
    identity = prefix.lstat()
    if boot:
        devices = prefix / "dosdevices"
        devices.mkdir(mode=0o700)
        (devices / "c:").symlink_to("../drive_c")
        # Only this private loader has a wineboot.exe and a data tree
        # with our minimal directory-only wine.inf. Wine's own ntdll
        # starts wineboot --init during initial process creation.
        (system32.parent / "temp").mkdir(mode=0o700)
        for name in ("wineboot.exe", "rundll32.exe", "services.exe"):
            src = BOOT / WINDOWS / name
            with src.open("rb") as source, (system32 / name).open("xb") as target:
                shutil.copyfileobj(source, target)
        wine = BOOT / UNIX / "wine"
        args = [nt(BASE / "apps/prefix.exe"), "--check"]
        result = 79
        message = b"Wineboot Win32 paths and volatile environment OK\r\n"
    else:
        wine = SYSTEM / UNIX / "wine"
        args = [nt(BASE / "apps/argv.exe"), "two words", "", "$HOME; $(exit 9)", 'say"hi', "Маяк"]
        result = 78
        message = b"Wine MSVCRT Unicode argv OK\r\n"
    require(not any((BASE / "apps").glob("*.dll")) and not any(system32.glob("*.dll")),
            "Expected a DLL-free application directory and system32")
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
    require(rc == result and data == message, f"PE status {rc}, output length {len(data)}")
    if boot:
        timestamp = (prefix / ".update-timestamp").read_bytes()
        require(timestamp.strip().isdigit() and (prefix / "system.reg").stat().st_size > 128,
                "Wineboot did not persist its installation")
    sys.stdout.buffer.write(data)
    sys.stdout.flush()


def main():
    require(sys.argv[1:] in (["--preloader"], ["--prefix"], ["--helper"]), "Expected one test mode")
    require(os.getuid() == os.geteuid() == os.getgid() == os.getegid() == 1000 and
            TMP.samefile("/tmp") and HOME.is_dir() and not os.path.lexists("/home/steam") and
            not os.path.lexists("/home/guest"), "Expected the private game profile")
    boot = sys.argv[1] == "--prefix"
    require(not boot or (BOOT / WINDOWS / "wineboot.exe").is_file(), "No prefix test in this build")
    os.umask(0o077)
    scratch = Path(tempfile.mkdtemp(prefix="valve-boot-", dir=TMP))
    before = scratch.lstat()
    require(stat.S_ISDIR(before.st_mode) and before.st_uid == 1000 and not before.st_mode & 0o077,
            "Unexpected scratch directory")
    try:
        if sys.argv[1] == "--helper":
            check_helper(scratch)
        else:
            check(scratch, boot)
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
    print("Valve Proton Session.run steam.exe PE64 child OK" if sys.argv[1] == "--helper" else
          "Valve Wine minimal wineboot prefix OK" if boot else "Valve Wine preloader PE64 OK")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"wineboottest: {error}", file=sys.stderr)
        sys.exit(1)
