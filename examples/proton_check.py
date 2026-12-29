# SPDX-License-Identifier: GPL-2.0-only
"""Validate Valve's launcher and run the fixed PE64 demo in a private prefix."""
from contextlib import nullcontext
import importlib.machinery
import importlib.util
import os
import stat
import sys
import tempfile

TOOL = "/usr/lib/usherb/proton11"
WINE = "/usr/lib/wine/x86_64-unix/wine"



def game_prefix():
    """Only winepetest's new, private pfx/drive_c and its FIFO channels."""
    prefix = os.environ.get("WINEPREFIX", "")
    scratch, leaf = os.path.split(prefix)
    parent, name = os.path.split(scratch)
    if (parent != "/tmp/guest" or leaf != "pfx" or not name.startswith("wine-pe-") or
            len(name) != len("wine-pe-XXXXXX") or not name[-6:].isalnum() or
            not os.path.samefile(".", os.path.join(prefix, "drive_c"))):
        raise SystemExit("Expected a fresh winepetest prefix")
    for path in (scratch, prefix, os.path.join(prefix, "drive_c")):
        info = os.lstat(path)
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != 1000 or info.st_mode & 0o077:
            raise SystemExit("Insecure Beacon Run prefix")
    for fd, channel in enumerate(("input", "output")):
        stream = os.fstat(fd)
        fifo = os.lstat(os.path.join(prefix, channel))
        if (not stat.S_ISFIFO(stream.st_mode) or stream.st_uid != 1000 or
                not os.path.samestat(stream, fifo) or stream.st_mode & 0o077):
            raise SystemExit("Expected private Beacon Run pipes")
    if os.path.lexists(os.path.join(scratch, "pfx.lock")):
        raise SystemExit("Prefix was already used")
    return scratch


def check():
    game = sys.argv[1:] == ["--beacon-child"]
    if sys.argv[1:] in (["--install"], ["--steam"]):
        entry = "/usr/lib/usherb/steam-pe64/proton"
        if not os.access(entry, os.X_OK):
            raise SystemExit("This image has no Usherb PE64 compatibility tool")
        os.execv(entry, [entry, sys.argv[1]])
    if not game and sys.argv[1:] not in ([], ["--wine"]):
        raise SystemExit("usage: proton-check [--wine | --install | --steam]")
    verify_wine = sys.argv[1:] == ["--wine"]
    if os.getuid() != 1000 or os.geteuid() != 1000:
        raise SystemExit("Run desktopuser /usr/bin/proton-check from root or proton-check as the user")
    sys.path.insert(0, TOOL)
    loader = importlib.machinery.SourceFileLoader("valve_proton", TOOL + "/proton")
    spec = importlib.util.spec_from_loader(loader.name, loader)
    proton = importlib.util.module_from_spec(spec)
    loader.exec_module(proton)
    if proton.CURRENT_PREFIX_VERSION != "11.0-100":
        raise RuntimeError("Unexpected Valve launcher revision")
    # The C launcher owns the game prefix until the Wine server exits.
    # It removes only the expected files and never traverses dosdevices.
    work = nullcontext(game_prefix()) if game else tempfile.TemporaryDirectory(dir="/tmp/guest")
    with work as scratch:
        # No inherited media caches or active Wine session belong to this
        # test. Valve's init_wine can prune obsolete cache files otherwise.
        for key in ("STEAM_COMPAT_MEDIA_PATH", "STEAM_COMPAT_TRANSCODED_MEDIA_PATH",
                    "WINELOADERNOEXEC", "WINESERVERSOCKET", "WINEPRELOADRESERVE"):
            os.environ.pop(key, None)
        if game:
            os.environ["HOST_LC_ALL"] = "en_US.UTF-8"
            os.environ.pop("SteamGameId", None)
            os.environ.pop("SteamAppId", None)
        os.environ["WINEPREFIX"] = os.path.join(scratch, "pfx")
        os.environ["STEAM_COMPAT_CLIENT_INSTALL_PATH"] = "/home/guest/.local/share/Steam"
        os.environ["STEAM_COMPAT_DATA_PATH"] = scratch
        proton.g_proton = proton.Proton(TOOL)
        proton.g_compatdata = proton.CompatData(scratch)
        with proton.g_compatdata.prefix_lock.acquire(timeout=3):
            proton.g_session = proton.Session()
            proton.g_session.init_wine()
            env = proton.g_session.env
            if (env["PATH"].split(":")[0] != TOOL + "/files/bin/" or
                    env["WINEDLLPATH"].split(":")[:2] != [TOOL + "/files/lib/vkd3d", TOOL + "/files/lib/wine"] or
                    env["WINE_GST_REGISTRY_DIR"] != scratch + "/gstreamer-1.0/" or
                    env.get("DBUS_SESSION_BUS_ADDRESS") != os.getenv("DBUS_SESSION_BUS_ADDRESS")):
                raise RuntimeError("Incorrect Proton environment")
            if game:
                # The launcher API used by runinprefix. Use this build's
                # Wine gitlink directly, without registering a Steam tool.
                proton.g_session.init_session(update_prefix_files=False)
                if env["WINEPREFIX"].rstrip("/") != os.path.join(scratch, "pfx"):
                    raise RuntimeError("Unexpected game prefix")
                program = r"\\?\unix\usr\lib\wine\x86_64-windows\beacon.exe"
                status = proton.g_session.run_proc([WINE, program])
                print("Valve Proton 11 Session.run_proc Beacon Run exit", status,
                      file=sys.stderr, flush=True)
                return status if status in (74, 75, 76, 77) else 1
            if verify_wine:
                # The companion Unix loader is built at this Proton revision's
                # Wine gitlink. Keep it separate from Steam's full tool layout.
                with open(os.path.join(scratch, "loader-output"), "x+b", buffering=0) as capture:
                    proton.g_session.log_file = capture
                    try:
                        status = proton.g_session.run_proc([WINE, "--version"])
                    finally:
                        proton.g_session.log_file = None
                    capture.seek(0)
                    if status or capture.read(128) != b"wine-11.0\n":
                        raise RuntimeError("Valve Wine loader version or exit status mismatch")
    print("Valve Proton 11 launcher, prefix lock and Wine environment OK")
    if verify_wine:
        print("Valve Proton Session.run_proc loaded wine-11.0 OK")
    print("Full Valve Proton games still require the complete tool and Steam Linux Runtime 4.")
    return 0


if __name__ == "__main__":
    sys.exit(check())
