# SPDX-License-Identifier: GPL-2.0-only
"""Guest-only Steam compatibility tool for the packaged x86-64 PE programs."""
from contextlib import contextmanager
import errno
import fcntl
import hashlib
import os
from pathlib import Path
import re
import runpy
import stat
import subprocess
import sys
import tempfile
import time

# -I -S deliberately omits the script directory. Import only this
# co-installed helper from the immutable volume, never from a game.
sys.path.insert(0, "/usr/share/usherb")
import game_bundle
import steam_library
import beacon_demo
sys.path.pop(0)

UID = 1000
# This is selected only by the static, uid-checked guest entry point.
# Security comes from the kernel handoff, never from an environment name.
GAME = sys.argv[1:2] in (["--isolated-game"], ["--play-window"])
HOME = Path("/home/games" if GAME else "/home/steam")
TMP = Path("/tmp/games" if GAME else "/tmp/steam")
CLIENT = HOME / ".local/share/Steam"
COMMON = CLIENT / "steamapps/common"
COMPAT = CLIENT / "steamapps/compatdata"
TOOL = Path("/usr/lib/usherb/steam-pe64")
VALVE = Path("/usr/lib/usherb/proton11")
WINDOWS = Path("/usr/lib/wine/x86_64-windows")
SERVER = VALVE / "files/bin/wineserver"
UNIX_DEVICE = "\\\\?\\unix"


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def owned_dir(path, *, create=False):
    """Refuse foreign directories and symlink components, including dangling ones."""
    relative = path.relative_to(HOME)
    require(".." not in relative.parts, "Invalid Steam directory")
    current = HOME
    for part in relative.parts:
        current /= part
        if create:
            try:
                current.mkdir(mode=0o700)
            except FileExistsError:
                pass
        info = current.lstat()
        require(stat.S_ISDIR(info.st_mode) and info.st_uid == UID and not info.st_mode & 0o022,
                "Unsafe Steam directory")
    return current


def steam_path(raw):
    """Accept the two client aliases only when they still refer to this profile."""
    path = Path(raw)
    require(path.is_absolute() and ".." not in path.parts, "Expected an absolute Steam path")
    for alias in (HOME / ".steam/root", HOME / ".steam/steam"):
        if path.is_relative_to(alias):
            require(alias.samefile(CLIENT), "Unexpected Steam client alias")
            return CLIENT / path.relative_to(alias)
    return path


def read_regular(path, limit, *, private=False):
    # A FIFO substituted after a directory check must not block open().
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as stream:
        info = os.fstat(fd)
        require(stat.S_ISREG(info.st_mode) and 0 < info.st_size <= limit, "Invalid input file")
        if private:
            require(info.st_uid == UID and info.st_nlink == 1 and not info.st_mode & 0o077,
                    "Expected a private descriptor with one link")
        data = stream.read(limit + 1)
        require(len(data) == info.st_size, "Input changed during read")
        return data


def install():
    root = owned_dir(CLIENT / "compatibilitytools.d", create=True)
    descriptor = root / "usherb-pe64.vdf"
    expected = (TOOL / "compatibilitytool.vdf").read_bytes()
    if not os.path.lexists(descriptor):
        # Publish exactly once. A competing writer cannot leave a partial
        # descriptor under its final name, or make us overwrite their copy.
        fd, tmp = tempfile.mkstemp(prefix=".pe64-", dir=root)
        try:
            with os.fdopen(fd, "wb") as stream:
                stream.write(expected)
                stream.flush()
                os.fsync(stream.fileno())
            try:
                os.link(tmp, descriptor)
            except FileExistsError:
                pass
        finally:
            os.unlink(tmp)
    # The first Native preview used a different human-readable label.
    # Accept that exact descriptor without rewriting existing user files.
    legacy = expected.replace(b"(experimental, approved games only)",
                              b"(experimental, bundled programs only)")
    actual = read_regular(descriptor, max(len(expected), len(legacy)), private=True)
    require(actual in (expected, legacy), "Existing Steam tool descriptor differs from the system copy")
    directory = re.search(rb'"install_path"\s+"([^"]+)"', actual)
    require(directory and directory[1] == bytes(TOOL), "Unexpected compatibility tool directory")
    manifest = (TOOL / "toolmanifest.vdf").read_bytes()
    command = re.search(rb'"commandline"\s+"([^"]+)"', manifest)
    require(command and command[1] == b"/proton %verb%", "Unexpected tool command line")
    entry = Path(os.fsdecode(directory[1]) + os.fsdecode(command[1].split()[0]))
    require(os.access(entry, os.X_OK), "Missing executable compatibility tool")
    return entry


def verified_program(path):
    """Never use a mutable executable or its containing directory as a DLL search path."""
    if path.parent != WINDOWS:
        require(path.is_relative_to(COMMON), "Expected an executable in the Steam library")
        owned_dir(path.parent)
    require(path.suffix.lower() == ".exe", "Expected a PE executable")
    approved = {}
    for line in (TOOL / "approved-pe64").read_text(encoding="ascii").splitlines():
        digest, size, name = line.split()
        approved[(int(size), digest)] = WINDOWS / name
    data = read_regular(path, max(size for size, _ in approved))
    match = approved.get((len(data), hashlib.sha256(data).hexdigest()))
    require(match is not None, "Unsupported PE64. Only the exact bundled programs can run.")
    # Return the system path even for a byte-for-byte match in Home.
    # A rename after verification must not change any executable input.
    return match


def compat_path():
    root = steam_path(os.environ.get("STEAM_COMPAT_CLIENT_INSTALL_PATH", ""))
    require(root == CLIENT, "Unexpected Steam client directory")
    data = steam_path(os.environ.get("STEAM_COMPAT_DATA_PATH", ""))
    require(data.parent == COMPAT and re.fullmatch(r"[0-9]{1,20}", data.name),
            "Expected this library's numeric compatdata directory")
    app = os.environ.get("SteamAppId", "")
    require(app in ("", "0", data.name), "SteamAppId and compatdata disagree")
    return data / "usherb-pe64"


def nt_path(path):
    return UNIX_DEVICE + os.fspath(path).replace("/", "\\")


@contextmanager
def session_lock(directory, wait):
    # filelock.py opens existing lock files with O_TRUNC. This is a guest-
    # writable directory, so take a non-truncating, no-follow lock instead.
    fd = os.open(directory / "pfx.lock", os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW |
                 os.O_NONBLOCK, 0o600)
    with os.fdopen(fd, "r+b", buffering=0):
        info = os.fstat(fd)
        require(stat.S_ISREG(info.st_mode) and info.st_uid == UID and info.st_nlink == 1
                and not info.st_mode & 0o077, "Unsafe prefix lock")
        deadline = time.monotonic() + (180 if wait else 0)
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                require(time.monotonic() < deadline, "Steam compatibility session is busy")
                time.sleep(0.1)
        yield


def wait_server(prefix):
    subprocess.run([SERVER, "-w"], check=True, timeout=30)
    # Wine's -w command exits zero even on a failed F_SETLKW. Confirm
    # socket teardown independently before removing anything.
    info = prefix.lstat()
    path = TMP / f".wine-{UID}/server-{info.st_dev:x}-{info.st_ino:x}/socket"
    deadline = time.monotonic() + 10
    while True:
        try:
            os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            if not os.path.lexists(path):
                return
        require(time.monotonic() < deadline, "Wine server busy, retaining prefix")
        time.sleep(0.02)


def retire(prefix):
    """Clean up only our own known files after the Wine server has stopped."""
    # Do not recurse into dosdevices or follow a replaced directory.
    flags = os.O_DIRECTORY | os.O_NOFOLLOW | os.O_RDONLY
    root = os.open(prefix, flags)
    try:
        try:
            devices = os.open("dosdevices", flags, dir_fd=root)
        except FileNotFoundError:
            pass
        else:
            try:
                for link in ("c:", "g:", "s:", "z:"):
                    try:
                        os.unlink(link, dir_fd=devices)
                    except FileNotFoundError:
                        pass
            finally:
                os.close(devices)
            os.rmdir("dosdevices", dir_fd=root)
        for name in ("system.reg", "user.reg", "userdef.reg"):
            try:
                os.unlink(name, dir_fd=root)
            except FileNotFoundError:
                pass
        drive = os.open("drive_c", flags, dir_fd=root)
        try:
            windows = os.open("windows", flags, dir_fd=drive)
            try:
                sysdir = os.open("system32", flags, dir_fd=windows)
                try:
                    try:
                        os.unlink("explorer.exe", dir_fd=sysdir)
                    except FileNotFoundError:
                        pass
                finally:
                    os.close(sysdir)
                os.rmdir("system32", dir_fd=windows)
            finally:
                os.close(windows)
            os.rmdir("windows", dir_fd=drive)
        finally:
            os.close(drive)
        os.rmdir("drive_c", dir_fd=root)
    finally:
        os.close(root)
    prefix.rmdir()


def read_library_program(path):
    require(path.is_relative_to(COMMON) and len(path.relative_to(COMMON).parts) >= 2
            and path.suffix.casefold() == ".exe" and "\\" not in str(path)
            and not any(ord(ch) < 32 for ch in str(path)), "Expected a single Steam library EXE")
    owned_dir(path.parent)
    data = read_regular(path, 16 << 20)
    # The kernel revalidates the sealed copy before it can reach the game.
    require(len(data) >= 256 and data.startswith(b"MZ"), "Not a Windows executable")
    pe = int.from_bytes(data[60:64], "little")
    require(64 <= pe <= len(data) - 96 and data[pe:pe+6] == b"PE\0\0\x64\x86" and
            data[pe+24:pe+26] == b"\x0b\x02" and data[pe+22] & 2 and not data[pe+23] & 32,
            "Expected an x86-64 PE32+ application")
    return data


def read_library_folder(path):
    owned_dir(COMMON)
    return game_bundle.pack(COMMON, path, UID)


def offer(app, data):
    # No Home handle, path, environment, Steam login or forwarded command
    # arguments are accepted by the independent viewer. Transfer only data.
    require(re.fullmatch(r"0|[1-9][0-9]{0,9}", app) and int(app) < 0xffffffff,
            "Invalid application identifier")
    require((WINDOWS / "winex11.drv").is_file() and (WINDOWS / "explorer.exe").is_file()
            and os.access(WINDOWS.parent / "i386-unix/wine64", os.X_OK),
            "This image has no Wine desktop service")
    fd = os.memfd_create("win64-game", os.MFD_CLOEXEC | os.MFD_ALLOW_SEALING | 8)
    duped = False
    try:
        remaining = memoryview(data)
        while remaining:
            n = os.write(fd, remaining[:1 << 20])
            require(n > 0, "Empty write to PE snapshot")
            remaining = remaining[n:]
        fcntl.fcntl(fd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_WRITE | fcntl.F_SEAL_GROW |
                    fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_SEAL)
        if fd != 5:
            os.dup2(fd, 5)
            duped = True
        os.set_inheritable(5, True)
        command = str(TOOL / "proton")
        os.execve(command, [command, "--offer", app], {})
    finally:
        os.close(fd)
        if duped:
            os.close(5)


def play_window(app):
    require(re.fullmatch(r"0|[1-9][0-9]{0,9}", app) and int(app) < 0xffffffff and
            os.environ.get("DISPLAY") == ":7" and not os.path.lexists("/home/steam") and
            not os.path.lexists("/home/guest"), "Isolated game window required")
    with os.fdopen(5, "rb") as stream:
        os.set_inheritable(5, False)
        info = os.fstat(5)
        require(stat.S_ISREG(info.st_mode) and not info.st_nlink and 256 <= info.st_size <= game_bundle.MAX_BYTES
                and fcntl.fcntl(5, fcntl.F_GET_SEALS) & 47 == 47, "Unsealed game payload")
        data = stream.read(info.st_size)
        require(len(data) == info.st_size, "Incomplete game image")
        # Only the diagnostic boot image carries this immutable, exact policy.
        probe = Path("/usr/lib/usherb/wineboot/test.py")
        marker = probe.parent / "session-play.sha256"
        if app in ("0", "4294967294") and os.path.lexists(marker):
            for path in (probe, marker):
                info = path.lstat()
                require(stat.S_ISREG(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o222,
                        "Expected an immutable Session.run diagnostic")
            stream.close()
            return runpy.run_path(str(probe))["lights_session"](data)
        if app == "0":
            require(data == (WINDOWS / "gdi.exe").read_bytes(), "Unexpected test program")
            return _play_copy(app, data, stream)
    return _play_copy(app, data)


def _play_copy(app, data, demo=None):
    if app != "0":
        os.environ["SteamAppId"] = app
    directory = owned_dir(COMPAT / app / "usherb-pe64", create=True)
    # Never run in a directory next to DLLs supplied by the Steam profile.
    # A new inbox protects against stale registry and application files.
    inbox = Path(tempfile.mkdtemp(prefix="play-", dir=directory))
    folder = app != "0" and data.startswith(b"PK\x03\x04")
    if folder:
        program = game_bundle.extract(data, inbox)
    else:
        require(len(data) <= 16 << 20 and data.startswith(b"MZ"), "Not a single PE image")
        program = inbox / "game.exe"
        with program.open("xb") as target:
            target.write(data)
    # Only retire a completed run. Leave any new saves or modified files
    # untouched. Never re-use a writable staging directory.
    runtime = TOOL / "runtime"
    stamp = TOOL / "runtime.sha256"
    if app != "0" and (os.path.lexists(runtime) or os.path.lexists(stamp)):
        info = runtime.lstat()
        require(demo is None and stat.S_ISDIR(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o022,
                "Expected an immutable game runtime")
        manifest, adapter = runtime / "manifest.sha256", runtime / "proton_play.py"
        for path in (manifest, adapter, stamp):
            info = path.lstat()
            require(stat.S_ISREG(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o222,
                    "Expected a system Valve component")
        expected = (f"{hashlib.sha256(read_regular(manifest, 65536)).hexdigest()}  manifest.sha256\n"
                    f"{hashlib.sha256(read_regular(adapter, 65536)).hexdigest()}  proton_play.py\n")
        require(read_regular(stamp, 512) == expected.encode("ascii"), "Unexpected Valve runtime")
        run = runpy.run_path(str(adapter))["run"]
        prefix = Path(tempfile.mkdtemp(prefix="run-", dir=directory)) / "pfx"
        code = run(app=app, game_root=inbox, program=program, prefix=prefix, directory=directory, snapshot=data)
    else:
        code = run_game("waitforexitandrun", program, ["--play"] if app == "0" else [],
                        directory, game_root=inbox, demo=demo)
    if folder:
        if not game_bundle.cleanup(data, program, inbox):
            print("Game files retained in private Home", flush=True)
    else:
        try:
            if read_regular(program, 16 << 20, private=True) == data:
                program.unlink()
                inbox.rmdir()
        except (ValueError, OSError):
            pass
    if app == "0":
        require(code == 89, f"Sample did not finish, status {code}")
        return 0
    return code


def launch(verb, path, args):
    data = compat_path()
    if not GAME and data.parent.name != "0":
        # Do not silently drop command lines or pass game tickets to it.
        app = data.parent.name
        require(verb == "waitforexitandrun" and os.environ.get("SteamAppId") == app and
                os.environ.get("STEAM_COMPAT_APP_ID") == app, "Not a game launch for this AppID")
        require(path.is_relative_to(COMMON) and len(path.relative_to(COMMON).parts) >= 2,
                "No Steam game folder")
        install_root = os.environ.get("STEAM_COMPAT_INSTALL_PATH")
        if install_root:
            require(steam_path(install_root) == COMMON / path.relative_to(COMMON).parts[0],
                    "Unexpected game installation path")
        require(not args, "This compatibility tool accepts no external launch arguments")
        snapshot = read_library_folder if os.environ.get("USHERB_PLAY_FOLDER") == "1" else read_library_program
        return offer(data.parent.name, snapshot(path))
    program = verified_program(path)
    # A caller cannot turn a path next to an executable into a DLL source.
    # After exec, recheck the selected immutable system program and never
    # hand the original library directory to Wine.
    if not GAME:
        command = str(TOOL / "proton")
        os.execv(command, [command, "--isolated-game", data.parent.name,
                           verb, str(program), *args])
        raise AssertionError("execv returned")
    # Optional runtime adapters must live on the read-only system volume.
    # No Home or user-supplied executable selects an adapter. Both passes
    # have already checked the bundled PE against the approved manifest.
    bridge = TOOL / "steamrt4" / program.stem
    if (verb == "waitforexitandrun" and not args and data.parent.name == "0" and
            program.parent == WINDOWS and os.access(bridge, os.X_OK)):
        print("SteamRT4 approved PE64 handoff OK", flush=True)
        os.execv(bridge, [str(bridge), verb, str(program)])
        raise AssertionError("execv returned")
    return run_game(verb, program, args, owned_dir(data, create=True))


def save_drive(directory, devices):
    """Only per-AppID user data persists. Nothing here enters the DLL search path."""
    root = owned_dir(directory / "saves", create=True)
    require(not root.lstat().st_mode & 0o077, "Private save directory required")
    for child in ("Documents", "Saved Games", "AppData/Local", "AppData/Roaming"):
        owned_dir(root / "Player" / child, create=True)
    (devices / "s:").symlink_to(root)
    return {"USERPROFILE": r"S:\Player", "APPDATA": r"S:\Player\AppData\Roaming",
            "LOCALAPPDATA": r"S:\Player\AppData\Local",
            "HOMEDRIVE": "S:", "HOMEPATH": r"\Player"}


def prepare_display(prefix):
    """Populate only Wine's desktop service in a new private C: drive."""
    # The window station uses an absolute path, even if the PE itself
    # lives on G:. Never copy a service from a game's search path.
    source = WINDOWS / "explorer.exe"
    target = prefix / "drive_c/windows/system32" / source.name
    data = read_regular(source, 32 << 20)
    with target.open("xb") as stream:
        stream.write(data)
    require(hashlib.sha256(read_regular(target, len(data), private=True)).digest()
            == hashlib.sha256(data).digest(), "Wine desktop service copy failed")


def run_game(verb, program, args, directory, game_root=None, demo=None):
    display = game_root is not None
    require(not directory.lstat().st_mode & 0o077, "Private compatdata required")
    wait = verb == "waitforexitandrun"
    with session_lock(directory, wait):
        # A previous crash may have left untrusted Wine registry or startup
        # files. Never adopt or delete a pre-existing prefix.
        # A terminated game can leave an interrupted prefix. Give each
        # graphical launch its own directory, never loading old startup data.
        run_root = Path(tempfile.mkdtemp(prefix="run-", dir=directory)) if display else directory
        prefix = run_root / "pfx"
        prefix.mkdir(mode=0o700)
        profile = {}
        template = VALVE / "files/share/default_pfx"
        for name in ("drive_c", "drive_c/windows", "drive_c/windows/system32"):
            require((template / name).is_dir(), "Incomplete PE64 template")
            (prefix / name).mkdir(mode=0o700)
        program_nt = nt_path(program)
        # With no dosdevices folder Wine also creates a Z: drive pointing
        # at the whole visible root. Select only our private drives, even
        # for the offline command-line programs.
        devices = prefix / "dosdevices"
        devices.mkdir(mode=0o700)
        (devices / "c:").symlink_to("../drive_c")
        if display:
            prepare_display(prefix)
            # A separate drive lets the PE find adjacent assets and DLLs.
            (devices / "g:").symlink_to(game_root)
            if os.environ.get("SteamAppId") not in (None, "0"):
                profile = save_drive(directory, devices)
            program_nt = "G:\\" + str(program.relative_to(game_root)).replace("/", "\\")
        os.chdir(game_root if display else prefix / "drive_c")
        # No inherited caches, media pruning, appcache mirroring, global
        # Wine session, user settings or alternate DLL search directories.
        app = os.environ.get("SteamAppId")
        auth = os.environ["XAUTHORITY"] if display else None
        os.environ.clear()
        os.environ.update(HOME=str(HOME), PATH="/usr/bin:/bin", TMPDIR=str(TMP),
                          LC_ALL="en_US.UTF-8", HOST_LC_ALL="en_US.UTF-8",
                          STEAM_COMPAT_CLIENT_INSTALL_PATH=str(CLIENT),
                          STEAM_COMPAT_DATA_PATH=str(run_root), WINEPREFIX=str(prefix))
        os.environ.update(profile)
        if display:
            os.environ.update(WINEPATH=nt_path(WINDOWS), WINEBOOTSTRAPMODE="1",
                              DISPLAY=":7", XAUTHORITY=auth, XMODIFIERS="@im=local",
                              LD_LIBRARY_PATH="/usr/lib/wine/x86_64-unix",
                              WINEDEBUG="-all", GALLIUM_DRIVER="llvmpipe",
                              LP_NUM_THREADS="1", LIBGL_ALWAYS_SOFTWARE="1",
                              MESA_SHADER_CACHE_DISABLE="true", PROTON_USE_WINED3D="1",
                              WINE_D3D_CONFIG="renderer=gl,csmt=0x0")
        if app:
            os.environ["SteamAppId"] = app
        if wait:
            wait_server(prefix)

        # Execute the pinned, unmodified Valve __main__. Its normal
        # Session.run needs steam.exe and wine-preloader. runinprefix
        # uses the real Wine loader directly with this prepared prefix.
        sys.path.insert(0, str(VALVE))
        sys.argv = [str(VALVE / "proton"), "runinprefix", program_nt, *args]
        try:
            with beacon_demo.channel(demo):
                runpy.run_path(sys.argv[0], run_name="__main__")
        except SystemExit as result:
            code = result.code
        else:
            raise RuntimeError("Valve launcher did not return an exit status")
        finally:
            os.chdir(directory)
            wait_server(prefix)
            try:
                retire(prefix)
                require(not os.path.lexists(prefix), "Wine prefix still active")
                if display:
                    run_root.rmdir()
            except OSError as exc:
                if not display or exc.errno not in (errno.ENOTEMPTY, errno.EEXIST):
                    raise
                # Do not recursively erase unknown saves created on C:.
                # This directory cannot become a subsequent launch prefix.
                print("Additional game files retained in private Home", flush=True)
        require(isinstance(code, int), "Invalid Valve launcher status")
        return code if code >= 0 else 128 - code


def check():
    """Exercise the command from the installed descriptor in an offline guest."""
    entry = install()
    # Zero is reserved for this local check. Do not invent a Steam product,
    # write an appmanifest or consult an account's library or login data.
    env = dict(os.environ, STEAM_COMPAT_CLIENT_INSTALL_PATH=str(CLIENT),
               STEAM_COMPAT_DATA_PATH=str(COMPAT / "0"))
    env.pop("SteamAppId", None)

    def invoke(verb, target, *arguments, data=b""):
        return subprocess.run([entry, verb, target, *arguments], input=data,
                              stdout=subprocess.PIPE, env=env, timeout=100)

    owned_dir(COMMON, create=True)
    with tempfile.TemporaryDirectory(prefix="Usherb PE64 ", dir=COMMON) as work:
        source = (WINDOWS / "argv.exe").read_bytes()
        sample = Path(work) / "With spaces.exe"
        with sample.open("xb") as f:
            f.write(source)
        altered = Path(work) / "Changed.exe"
        with altered.open("xb") as f:
            f.write(source[:-1] + bytes([source[-1] ^ 1]))
        rejected = invoke("run", altered)
        require(rejected.returncode == 126 and not rejected.stdout, "Changed PE was not rejected")
        nt = invoke("getcompatpath", sample)
        require(not nt.returncode and nt.stdout == os.fsencode(nt_path(sample)) + b"\n",
                "Unix to NT path conversion failed")
        unix = invoke("getnativepath", nt_path(sample))
        require(not unix.returncode and unix.stdout == bytes(sample) + b"\n",
                "NT to Unix path conversion failed")
        # A DLL beside the writable input must not supply the C runtime.
        with (Path(work) / "msvcrt.dll").open("xb") as f:
            f.write(b"invalid")
        # The same tree, including the neighboring inert data, must now
        # be bound as a unit. Never execute the extracted copy in this test.
        snapshot = read_library_folder(sample)
        require(snapshot == read_library_folder(sample), "Unstable game folder")
        # The private /tmp dirfd already names this profile's temporary
        # directory. Walking "steam" again below it would select a child.
        with tempfile.TemporaryDirectory(prefix="bundle-", dir="/tmp") as root:
            staged = Path(root) / "game"
            staged.mkdir(mode=0o700)
            target = game_bundle.extract(snapshot, staged)
            require(target.read_bytes() == source and
                    (staged / "msvcrt.dll").read_bytes() == b"invalid",
                    "Game folder did not survive the round trip")
            (staged / "save.dat").write_bytes(b"score")
            require(not game_bundle.cleanup(snapshot, target, staged) and
                    (staged / "save.dat").read_bytes() == b"score", "Game save lost")
            (staged / "save.dat").unlink()
            require(game_bundle.cleanup(snapshot, target, staged), "Game cleanup failed")
        print("Steam folder snapshot, preserved save and cleanup OK", flush=True)
        result = invoke("run", sample, "two words", "", "$HOME; $(exit 9)", 'say"hi', "Маяк")
        require(result.returncode == 78 and result.stdout == b"Wine MSVCRT Unicode argv OK\r\n",
                f"MinGW argument check failed, status {result.returncode}")
        sys.stdout.buffer.write(result.stdout)
        sys.stdout.flush()
    result = invoke("waitforexitandrun", WINDOWS / "beacon.exe", data=b"LSRRS")
    require(result.returncode == 74 and result.stdout.count(b"Move > ") == 5
            and result.stdout.count(b"Beacon collected!") == 3
            and result.stdout.endswith(b"BEACON RUN WIN 3/3\r\n"),
            f"Beacon Run did not complete, status {result.returncode}")
    sys.stdout.buffer.write(result.stdout)
    sys.stdout.flush()
    require(not os.path.lexists("/home/games"), "Steam can see the game profile")
    print("Usherb Steam tool PE64 OK")


def main(argv):
    require(os.getuid() == os.geteuid() == os.getgid() == os.getegid() == UID and
            os.environ.get("HOME") == str(HOME) and os.environ.get("TMPDIR") == str(TMP)
            and TMP.samefile("/tmp"), "Use the private Steam desktop session")
    os.umask(0o077)
    if GAME:
        if argv == ["--isolated-game", "--session-beacon"]:
            # This diagnostic has no externally selectable path or game arguments.
            require(not os.path.lexists("/home/steam") and not os.path.lexists("/home/guest"),
                    "Expected the private game profile")
            target = WINDOWS / "beacon.exe"
            require(verified_program(target) == target, "Unexpected bundled game")
            probe = Path("/usr/lib/usherb/wineboot/test.py")
            for path in (probe, probe.parent / "lib/wine/x86_64-windows/steam.exe"):
                info = path.lstat()
                require(stat.S_ISREG(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o222,
                        "Expected an immutable diagnostic build with the Valve helper")
            return runpy.run_path(str(probe))["beacon_session"]()
        if len(argv) == 2 and argv[0] == "--play-window":
            return play_window(argv[1])
        require(len(argv) >= 4 and argv[0] == "--isolated-game" and
                re.fullmatch(r"[0-9]{1,20}", argv[1]) and
                argv[2] in ("run", "waitforexitandrun") and
                Path(argv[3]).parent == WINDOWS, "Invalid isolated game handoff")
        app, verb, program = argv[1:4]
        require(not os.path.lexists("/home/steam"), "Game can see the client profile")
        os.environ.update(STEAM_COMPAT_CLIENT_INSTALL_PATH=str(CLIENT),
                          STEAM_COMPAT_DATA_PATH=str(COMPAT / app))
        if app != "0":
            os.environ["SteamAppId"] = app
        return launch(verb, Path(program), argv[4:])
    if argv == ["--list"]:
        for line in steam_library.catalog(HOME, UID):
            print(line)
        return 0
    if argv == ["--sample"]:
        return offer("0", read_regular(WINDOWS / "gdi.exe", 16 << 20))
    if len(argv) in (2, 3) and argv[0] == "--local":
        app = argv[1]
        require(re.fullmatch(r"[1-9][0-9]{0,9}", app) and int(app) < 0xffffffff,
                "Invalid local application identifier")
        relative = argv[2] if len(argv) == 3 else steam_library.unique_path(HOME, UID, app)
        require(not Path(relative).is_absolute() and ".." not in Path(relative).parts,
                "Expected a relative Steam library path")
        # No client process or Steam login is required for a standalone
        # title. Use the same entry point, launch verb and approval check.
        path = str(TOOL / "proton")
        os.execve(path, [path, "waitforexitandrun", str(COMMON / relative)],
                  dict(SteamAppId=app, STEAM_COMPAT_APP_ID=app, STEAM_COMPAT_CLIENT_INSTALL_PATH=str(CLIENT),
                       STEAM_COMPAT_DATA_PATH=str(COMPAT / app)))
    if len(argv) == 2 and argv[0] in ("--inspect", "--inspect-folder"):
        relative = argv[1]
        if re.fullmatch(r"[0-9]+", relative):
            relative = steam_library.unique_path(HOME, UID, relative)
        require(not Path(relative).is_absolute(), "Expected a relative Steam library path")
        folder = argv[0] == "--inspect-folder"
        data = (read_library_folder if folder else read_library_program)(COMMON / relative)
        print("Folder PE64, bytes" if folder else "Single-file PE64, bytes", len(data))
        print("SHA-256", hashlib.sha256(data).hexdigest())
        return 0
    if argv == ["--install"]:
        install()
        print("Usherb PE64 descriptor installed. Restart Steam to rescan custom tools.")
        return 0
    if argv == ["--steam"]:
        check()
        return 0
    require(len(argv) >= 2, "Expected a Steam verb and program path")
    verb, target, *args = argv
    if verb in ("getcompatpath", "getnativepath"):
        require(not args and not any(c in target for c in "\r\n"), "Expected one path")
        if verb == "getnativepath":
            require(target.startswith(UNIX_DEVICE + "\\"), "Expected a Wine Unix device path")
            target = target[len(UNIX_DEVICE):].replace("\\", "/")
        require("\\" not in target, "Invalid Unix path")
        path = steam_path(target)
        require(path.is_relative_to(CLIENT) or path.is_relative_to(WINDOWS),
                "Path is outside this tool's library")
        print(nt_path(path) if verb == "getcompatpath" else path)
        return 0
    require(verb in ("run", "waitforexitandrun"), "Unsupported Steam compatibility verb")
    return launch(verb, steam_path(target), args)


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"Usherb PE64: {error}", file=sys.stderr)
        sys.exit(126)
