# SPDX-License-Identifier: GPL-2.0-only
"""Run the pinned Valve launcher code, without pretending a game was run."""
import importlib.machinery
import importlib.util
import os
import sys
import tempfile

TOOL = "/usr/lib/usherb/proton11"


def check():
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
    print("Valve Proton 11 launcher, prefix lock and Wine environment OK")
    print("This check covers the launcher only. Steam must install the full tool and Steam Linux Runtime 4.")
    return 0


if __name__ == "__main__":
    sys.exit(check())
