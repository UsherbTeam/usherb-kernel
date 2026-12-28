# SPDX-License-Identifier: GPL-2.0-only
"""Run the pinned Valve launcher code, without pretending a game was run."""
import importlib.machinery
import importlib.util
import os
import sys
import tempfile

TOOL = "/usr/lib/usherb/proton11"
WINE = "/usr/lib/wine/x86_64-unix/wine"


def check():
    if sys.argv[1:] not in ([], ["--wine"]):
        raise SystemExit("usage: proton-check [--wine]")
    verify_wine = bool(sys.argv[1:])
    if os.getuid() != 1000 or os.geteuid() != 1000:
        raise SystemExit("Run desktopuser /usr/bin/proton-check from root or proton-check as the user")
    sys.path.insert(0, TOOL)
    loader = importlib.machinery.SourceFileLoader("valve_proton", TOOL + "/proton")
    spec = importlib.util.spec_from_loader(loader.name, loader)
    proton = importlib.util.module_from_spec(spec)
    loader.exec_module(proton)
    if proton.CURRENT_PREFIX_VERSION != "11.0-100":
        raise RuntimeError("Unexpected Valve launcher revision")
    with tempfile.TemporaryDirectory(dir="/tmp/guest") as scratch:
        # No inherited media caches or active Wine session belong to this
        # test. Valve's init_wine can prune obsolete cache files otherwise.
        for key in ("STEAM_COMPAT_MEDIA_PATH", "STEAM_COMPAT_TRANSCODED_MEDIA_PATH",
                    "WINELOADERNOEXEC", "WINESERVERSOCKET", "WINEPRELOADRESERVE"):
            os.environ.pop(key, None)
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
    print("Steam must install the full tool and Steam Linux Runtime 4 for games.")
    return 0


if __name__ == "__main__":
    sys.exit(check())
