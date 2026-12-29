# SPDX-License-Identifier: GPL-2.0-only
"""Valve Session.run for an approved PE64 window. No command-line entry point."""
import errno
import fcntl
import hashlib
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import time

UID = 1000
HOME = Path("/home/games")
TMP = Path("/tmp/games")
RUNTIME = Path("/usr/lib/usherb/steam-pe64/runtime")
LIB = RUNTIME / "files/lib/wine"
UNIX = LIB / "x86_64-unix"
WINDOWS = LIB / "x86_64-windows"
SERVER = RUNTIME / "files/bin/wineserver"
PROGRAMS = ("wineboot.exe", "rundll32.exe", "services.exe", "explorer.exe", "steam.exe")
SAVE_PATHS = ("Documents", "Saved Games", "AppData/Local", "AppData/Roaming")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def installed(path, limit=64 << 20):
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as stream:
        info = os.fstat(fd)
        require(stat.S_ISREG(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o222 and
                0 < info.st_size <= limit, "Untrusted Proton component")
        data = stream.read(info.st_size)
        require(len(data) == info.st_size, "Incomplete Proton component")
        return data


def parse_manifest(manifest):
    expected = {}
    for line in manifest.decode("ascii").splitlines():
        match = re.fullmatch(r"([0-9a-f]{64})  ([a-zA-Z0-9_][a-zA-Z0-9_./-]*)", line)
        require(match, "Malformed Proton runtime record")
        sha, name = match.groups()
        require(all(part not in ("", ".", "..") for part in name.split("/")) and name not in expected,
                "Invalid Proton component name")
        expected[name] = sha
    required = {SERVER, RUNTIME / "proton", RUNTIME / "filelock.py", RUNTIME / "proton_play.py",
                RUNTIME / "files/share/wine/wine.inf", UNIX / "wine", UNIX / "wine-preloader",
                LIB / "i386-unix/wine64", LIB / "i386-unix/wine64-preloader",
                UNIX / "ntdll.so", UNIX / "winex11.so", UNIX / "win32u.so", WINDOWS / "winex11.drv"}
    required.update(WINDOWS / name for name in (*PROGRAMS, "ntdll.dll", "kernelbase.dll", "kernel32.dll",
                                              "apisetschema.dll", "user32.dll", "cryptbase.dll"))
    require("user_settings.py" not in expected and "manifest.sha256" not in expected,
            "Unexpected Valve settings or manifest")
    require(all(str(path.relative_to(RUNTIME)) in expected for path in required),
            "Incomplete Valve runtime")
    return expected


def verify_runtime():
    manifest = installed(RUNTIME / "manifest.sha256", 65536)
    adapter = installed(RUNTIME / "proton_play.py", 65536)
    stamp = f"{digest(manifest)}  manifest.sha256\n{digest(adapter)}  proton_play.py\n"
    require(installed(RUNTIME.with_suffix(".sha256"), 512) == stamp.encode("ascii"),
            "Unexpected Proton runtime inventory")
    expected = parse_manifest(manifest)
    # Inventory all directories, including Python's import root. Never import
    # a user_settings.py, an extra DLL or a program from a writable prefix.
    seen, pending = set(), [RUNTIME]
    while pending:
        parent = pending.pop()
        info = parent.lstat()
        require(stat.S_ISDIR(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o022,
                "Untrusted Valve runtime directory")
        for path in parent.iterdir():
            if stat.S_ISDIR(path.lstat().st_mode):
                pending.append(path)
                continue
            name = str(path.relative_to(RUNTIME))
            require(name == "manifest.sha256" or name in expected, "Unexpected Valve runtime file")
            if name in expected:
                require(digest(installed(path)) == expected[name], "Proton component digest mismatch")
                seen.add(name)
    require(seen == expected.keys(), "Unexpected Valve runtime layout")
    return expected


def check_window(tool, app, directory, game_root, prefix):
    launcher = "/usr/share/usherb/proton_steam.py"
    require(type(app) is str and re.fullmatch(r"[1-9][0-9]{0,9}", app) and int(app) < 0xffffffff,
            "Expected an approved nonzero AppID")
    require(Path(__file__) == RUNTIME / "proton_play.py" and sys.flags.isolated and sys.flags.no_site
            and sys.flags.dont_write_bytecode
            and getattr(tool, "__file__", None) == launcher and sys.argv == [launcher, "--play-window", app]
            and tool.GAME, "Expected the installed Steam Play entry point")
    require(os.getuid() == os.geteuid() == os.getgid() == os.getegid() == UID and
            os.environ.get("HOME") == str(HOME) and os.environ.get("TMPDIR") == str(TMP)
            and TMP.samefile("/tmp") and not os.path.lexists("/home/steam")
            and not os.path.lexists("/home/guest"), "Isolated GAME profile required")
    require(os.environ.get("SteamAppId") == app and "SteamGameId" not in os.environ
            and "DBUS_SESSION_BUS_ADDRESS" not in os.environ and os.environ.get("DISPLAY") == ":7",
            "Unexpected game display or application")
    # The static launcher checked the X server's grant. Preserve only its
    # validated path and never read or forward the contents of the cookie.
    auth = os.environ.get("XAUTHORITY", "")
    require(re.fullmatch(r"/run/user/1000/\.Xauthority-[0-9a-f]{32}", auth), "Missing private X display")
    fd = os.open(auth, os.O_RDONLY | os.O_CLOEXEC | os.O_NONBLOCK | os.O_NOFOLLOW)
    try:
        info = os.fstat(fd)
        require(stat.S_ISREG(info.st_mode) and info.st_uid == UID and info.st_nlink == 1 and
                stat.S_IMODE(info.st_mode) == 0o600 and info.st_size > 0 and
                fcntl.fcntl(fd, fcntl.F_GET_SEALS) & 47 == 47, "Unsealed private display")
    finally:
        os.close(fd)
    require(directory == HOME / ".local/share/Steam/steamapps/compatdata" / app / "usherb-pe64"
            and game_root.parent == directory and re.fullmatch(r"play-[a-z0-9_]{8}", game_root.name)
            and prefix.name == "pfx" and prefix.parent.parent == directory
            and re.fullmatch(r"run-[a-z0-9_]{8}", prefix.parent.name), "Unexpected game layout")
    for path in (directory, game_root, prefix.parent):
        require(not tool.owned_dir(path).lstat().st_mode & 0o077, "Private game directories required")
    require(not any(prefix.parent.iterdir()), "Expected a new compatibility prefix")
    return auth


def checked_target(tool, game_root, program, snapshot):
    """Bind the final DOS path and all staged files to the sealed payload."""
    require(type(snapshot) is bytes and 256 <= len(snapshot) <= tool.game_bundle.MAX_BYTES,
            "Invalid game snapshot")
    parts = program.relative_to(game_root).parts
    require(parts and ".." not in parts and program.suffix.lower() == ".exe" and
            program.name.lower() not in ("steam.exe", "dotnetfx35.exe", "dotnetfx35setup.exe"),
            "Unexpected Steam Play program")
    if snapshot.startswith(b"PK\x03\x04"):
        # pack checks Windows path rules, regular files, single links,
        # traversal, ownership, the selected first PE and every sibling.
        require(tool.game_bundle.pack(game_root.parent, program, UID) == snapshot,
                "Changed game directory")
    else:
        require(program == game_root / "game.exe" and list(game_root.iterdir()) == [program]
                and tool.read_regular(program, 16 << 20, private=True) == snapshot, "Changed game image")
        tool.game_bundle._check_pe(snapshot)
    return "G:\\" + "\\".join(parts)


def prepare(tool, directory, prefix, game_root, expected):
    system = prefix / "drive_c/windows/system32"
    prefix.mkdir(mode=0o700)
    system.mkdir(mode=0o700, parents=True)
    (system.parent / "temp").mkdir(mode=0o700)
    (prefix.parent / "client").mkdir(mode=0o700)
    devices = prefix / "dosdevices"
    devices.mkdir(mode=0o700)
    (devices / "c:").symlink_to("../drive_c")
    (devices / "g:").symlink_to(game_root)
    profile = tool.save_drive(directory, devices)
    # Wineboot can regenerate USERPROFILE from the Windows account name.
    # Persist only the save folders of this AppID, never registry or startup
    # files from an old prefix.
    user = prefix / "drive_c/users/Player"
    (user / "AppData").mkdir(mode=0o700, parents=True)
    for name in SAVE_PATHS:
        target = tool.owned_dir(directory / "saves/Player" / name)
        require(not target.lstat().st_mode & 0o077, "Private game saves required")
        (user / name).symlink_to(target)
    for name in PROGRAMS:
        dest, src = system / name, WINDOWS / name
        with dest.open("xb") as stream:
            stream.write(installed(src))
        require(digest(tool.read_regular(dest, 64 << 20, private=True)) == expected[str(src.relative_to(RUNTIME))],
                "Incorrect Wine system program")
    require({p.name for p in devices.iterdir()} == {"c:", "g:", "s:"}, "Unexpected DOS drive")
    return profile


def wait_server(env, identity):
    subprocess.run([SERVER, "-w"], env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL, timeout=30, check=True)
    # A successful -w alone does not guarantee that the server socket
    # and every detached child of the static subreaper are gone.
    socket = TMP / f".wine-{UID}/server-{identity.st_dev:x}-{identity.st_ino:x}/socket"
    deadline = time.monotonic() + 10
    while True:
        try:
            os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            if not os.path.lexists(socket):
                return
        require(time.monotonic() < deadline, "Valve session still active")
        time.sleep(0.02)


def launch(app, prefix, program_nt, game_root, auth, profile):
    work = prefix.parent
    os.environ.clear()
    os.environ.update(HOME=str(HOME), USER="Player", TMPDIR=str(TMP), PATH="/usr/bin:/bin",
                      LC_ALL="en_US.UTF-8", HOST_LC_ALL="en_US.UTF-8", SteamAppId=app,
                      STEAM_COMPAT_DATA_PATH=str(work), STEAM_COMPAT_CLIENT_INSTALL_PATH=str(work / "client"),
                      WINEPREFIX=str(prefix), WINEDEBUG="-all", PROTON_USE_WINED3D="1",
                      DISPLAY=":7", XAUTHORITY=auth, XMODIFIERS="@im=local",
                      GALLIUM_DRIVER="llvmpipe", LP_NUM_THREADS="1", LIBGL_ALWAYS_SOFTWARE="1",
                      MESA_SHADER_CACHE_DISABLE="true", WINE_D3D_CONFIG="renderer=gl,csmt=0x0")
    os.environ.update(profile)
    # Load the pinned launcher and filelock from the read-only volume.
    # No game folder or site package is on the isolated interpreter path.
    os.chdir(prefix / "drive_c")
    sys.path.insert(0, str(RUNTIME))
    try:
        loader = importlib.machinery.SourceFileLoader("valve_proton", str(RUNTIME / "proton"))
        spec = importlib.util.spec_from_loader(loader.name, loader)
        proton = importlib.util.module_from_spec(spec)
        loader.exec_module(proton)
    finally:
        sys.path.pop(0)
    require(Path(sys.modules["filelock"].__file__) == RUNTIME / "filelock.py",
            "Unexpected Valve support module")
    proton.g_proton = proton.Proton(str(RUNTIME))
    proton.g_compatdata = proton.CompatData(str(work))
    session = proton.g_session = proton.Session()
    session.init_wine()
    session.init_session(update_prefix_files=False)
    env = session.env
    require(Path(env["WINEPREFIX"]) == prefix and proton.g_proton.host_pe_arch == "x86_64-windows"
            and not session.cmdlineappend and not session.remote_debug_cmd and "SteamGameId" not in env
            and env.get("SteamAppId") == app, "Unexpected Valve launch settings")
    env.update(WINELOADERNOEXEC="1", WINESERVER=str(SERVER), WINEBOOTSTRAPMODE="1",
               WINEDLLPATH=str(LIB), LD_LIBRARY_PATH=str(UNIX), WINEDEBUG="-all",
               WINEPATH=r"\\?\unix" + str(WINDOWS).replace("/", "\\"))
    identity = prefix.lstat()
    wait_server(env, identity)
    argv = sys.argv
    try:
        os.chdir(game_root)
        sys.argv = [str(RUNTIME / "proton"), "waitforexitandrun", program_nt]
        status = session.run()
    finally:
        sys.argv = argv
        os.chdir(work.parent)
        wait_server(env, identity)
    require(type(status) is int and -127 <= status <= 255, "Unexpected Valve process status")
    return status if status >= 0 else 128 - status


def retire(tool, directory, prefix, identity, expected):
    # The game could have saved files on C:. Remove only known, unchanged
    # service images and our links. Never walk into a save directory.
    require(os.path.samestat(tool.owned_dir(prefix).lstat(), identity), "Replaced game prefix")
    system = tool.owned_dir(prefix / "drive_c/windows/system32")
    for name in PROGRAMS:
        path = system / name
        if os.path.lexists(path):
            original = expected[str((WINDOWS / name).relative_to(RUNTIME))]
            if digest(tool.read_regular(path, 64 << 20, private=True)) != original:
                return
            path.unlink()
    user = tool.owned_dir(prefix / "drive_c/users/Player")
    tool.owned_dir(user / "AppData")
    for name in SAVE_PATHS:
        link = user / name
        if not link.is_symlink() or link.readlink() != directory / "saves/Player" / name:
            return
        link.unlink()
    # Normal Windows registry and device cleanup uses the same no-follow
    # descriptor walk as runinprefix. Unexpected files remain in GAME Home.
    for path in (user / "AppData", user, user.parent, system.parent / "temp"):
        try:
            path.rmdir()
        except FileNotFoundError:
            pass
    stamp = prefix / ".update-timestamp"
    if os.path.lexists(stamp) and tool.read_regular(stamp, 64, private=True).strip().isdigit():
        stamp.unlink()
    tool.retire(prefix)
    (prefix.parent / "client").rmdir()
    prefix.parent.rmdir()


def run(*, app, game_root, program, prefix, directory, snapshot):
    """Use one sealed, already approved application. No extra arguments.

    The caller owns a fresh play-* staging directory and an empty run-*
    parent for the absent pfx. It retires the staged game after we return.
    """
    tool = sys.modules["__main__"]
    auth = check_window(tool, app, directory, game_root, prefix)
    os.umask(0o077)
    expected = verify_runtime()
    with tool.session_lock(directory, True):
        require(not any(prefix.parent.iterdir()), "Reused Valve session")
        target = checked_target(tool, game_root, program, snapshot)
        profile = prepare(tool, directory, prefix, game_root, expected)
        identity = prefix.lstat()
        status = launch(app, prefix, target, game_root, auth, profile)
        try:
            retire(tool, directory, prefix, identity, expected)
        except OSError as error:
            if error.errno not in (errno.ENOTEMPTY, errno.EEXIST):
                raise
        return status
