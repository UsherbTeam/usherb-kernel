# SPDX-License-Identifier: GPL-2.0-only
"""Collect the Valve launcher with its matching filelock and Python runtime.

A Wine-enabled image also offers a distinct, explicitly limited Usherb
compatibility tool. It never replaces Valve's full distribution.
"""
import hashlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def add_proton(volume):
    python = Path("/usr/bin/python3.12")
    volume.add(python)
    volume.add(python, "/usr/bin/python3")
    volume.dependencies(python)
    stdlib = Path("/usr/lib/python3.12")
    for path in sorted(stdlib.rglob("*.py")):
        if path.is_file() and not path.is_symlink() and "test" not in path.relative_to(stdlib).parts:
            volume.add(path)
    for path in sorted((stdlib / "lib-dynload").glob("*.so")):
        volume.add(path)
        volume.dependencies(path)
    target = "/usr/lib/usherb/proton11/"
    for name in ("proton", "filelock.py", "LICENSE", "LICENSE.proton", "ORIGIN"):
        volume.files[target + name] = (ROOT / "vendor/valve-proton" / name).read_bytes()
    volume.files["/usr/share/usherb/proton_check.py"] = (ROOT / "examples/proton_check.py").read_bytes()
    volume.files["/usr/bin/proton-check"] = (
        b"#!/bin/bash\n"
        b'exec /usr/bin/python3.12 -I -B -S /usr/share/usherb/proton_check.py "$@"\n')


def add_compat_tool(volume):
    """Call after valve_wine.add_runtime has verified these build outputs."""
    valve = "/usr/lib/usherb/proton11/"
    tool = "/usr/lib/usherb/steam-pe64/"
    windows = "/usr/lib/wine/x86_64-windows/"
    files = volume.files
    for target in (tool + "proton", valve + "proton", "/usr/bin/wineserver",
                   "/usr/lib/wine/x86_64-unix/wine", windows + "msvcrt.dll"):
        if not files.get(target):
            raise ValueError(f"Missing component for Usherb PE64: {target}")

    # Valve supports an absolute install_path when the VDF itself is in
    # compatibilitytools.d. Only this small descriptor goes into Home.
    files[tool + "compatibilitytool.vdf"] = b'''"compatibilitytools"
{
  "compat_tools"
  {
    "usherb-pe64"
    {
      "install_path" "/usr/lib/usherb/steam-pe64"
      "display_name" "Usherb PE64 (experimental, approved games only)"
      "from_oslist" "windows"
      "to_oslist" "linux"
    }
  }
}
'''
    files[tool + "toolmanifest.vdf"] = b'''"manifest"
{
  "version" "2"
  "commandline" "/proton %verb%"
}
'''
    files["/usr/bin/steam-game"] = files[tool + "proton"]
    for script in ("proton_steam.py", "game_bundle.py", "steam_library.py", "beacon_demo.py"):
        files["/usr/share/usherb/" + script] = (ROOT / "examples" / script).read_bytes()
    # Our own small allowlist is derived only from the verified PE files.
    # A guest's mutable data never becomes a source of approval.
    records = []
    for name in ("hello.exe", "beacon.exe", "argv.exe"):
        data = files[windows + name]
        records.append(f"{hashlib.sha256(data).hexdigest()} {len(data)} {name}\n")
    files[tool + "approved-pe64"] = "".join(records).encode("ascii")

    # The unmodified launcher uses files/bin/wine for runinprefix. Keep
    # Wine next to ntdll.so, where its own loader resolves the Unix DLL.
    files[valve + "files/bin/wine"] = (
        b'#!/bin/bash\nexec /usr/lib/wine/x86_64-unix/wine "$@"\n')
    files[valve + "files/bin/wineserver"] = files["/usr/bin/wineserver"]
    # runinprefix needs a prepared prefix. This is the minimal directory
    # skeleton we instantiate, with no mutable registry or external links.
    # PE modules are resolved beside the application on the read-only disk.
    files[valve + "files/share/default_pfx/drive_c/windows/system32/README"] = (
        b"Usherb PE64 directory template for runinprefix only. No wineboot or desktop DLLs.\n")

    # argv.exe includes the MinGW-w64 startup code.
    for package in ("mingw-w64-common", "mingw-w64-x86-64-dev"):
        notice = Path("/usr/share/doc") / package / "copyright"
        if notice.is_file():
            volume.add(notice)
