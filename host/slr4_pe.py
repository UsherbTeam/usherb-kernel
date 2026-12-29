# SPDX-License-Identifier: GPL-2.0-only
"""Optional diagnostic-only Proton bridge for the Usherb guest's /run/host."""
import hashlib
import os
from pathlib import Path

from steam_game_runtime import BUILD, disk_path, paired


def add_probe(volume):
    # Reuse the checked production inputs. Nothing below replaces the
    # standard launcher, Wine, the PE approval policy or the SLR4 depot.
    if (os.getenv("USHERB_SLR4_PE") != "1" or os.getenv("USHERB_WINE_TEST") != "1"
            or not disk_path().is_file()):
        raise ValueError("SLR4 PE requires the isolated CI runtime and the tested Wine build")
    files = volume.files
    normal = "/usr/lib/usherb/proton11/"
    probe = "/usr/lib/usherb/slr4-proton11/"
    if any(key.startswith(probe) for key in files):
        raise ValueError("Unexpected second SLR4 Proton install")
    for path in ("/usr/bin/python3.12", "/usr/bin/wineserver", "/usr/lib/wine/x86_64-unix/wine",
                 "/usr/lib/wine/x86_64-unix/ntdll.so", normal + "files/bin/wine",
                 "/usr/share/usherb/slr4-release.sha256", "/usr/bin/slr4-abi"):
        if not files.get(path):
            raise ValueError(f"Missing guest component {path}")
    if b"/run/host/usr/lib/usherb/slr4-proton11/files/bin/wine" not in files["/usr/bin/slr4-abi"]:
        raise ValueError("SLR4 amd64 probe requires -DUSHERB_SLR4_PE")
    pe = files["/usr/lib/wine/x86_64-windows/beacon.exe"]
    record = f"{hashlib.sha256(pe).hexdigest()} {len(pe)} beacon.exe".encode("ascii")
    if record not in files["/usr/lib/usherb/steam-pe64/approved-pe64"].splitlines():
        raise ValueError("Unapproved diagnostic PE")
    # Select a system mediator for this specific approved offline PE only.
    # The compatibility tool, original Proton tree and Wine remain unchanged.
    bridge = "/usr/lib/usherb/steam-pe64/steamrt4/beacon"
    if (bridge in files or b"SteamRT4 approved PE64 handoff OK" not in
            files["/usr/share/usherb/proton_steam.py"]):
        raise ValueError("Missing or ambiguous approved game handoff")
    files[bridge] = files["/usr/bin/slr4-test"]
    if os.getenv("USHERB_SLR4_GDI") == "1":
        if not paired() or os.getenv("USHERB_WINE_GDI") != "1":
            raise ValueError("SLR4 GDI requires the paired private runtime and the Wine X11 build")
        # Only the disposable image adds this project-owned PE and its
        # exact system mediator. A normal VM uses its standard manifest.
        window = "/usr/lib/usherb/steam-pe64/steamrt4/gdi"
        approval = "/usr/lib/usherb/steam-pe64/approved-pe64"
        for component in ("x86_64-windows/gdi.exe", "x86_64-windows/explorer.exe",
                          "x86_64-windows/winex11.drv", "x86_64-windows/gdi32.dll",
                          "x86_64-windows/user32.dll", "x86_64-unix/win32u.so",
                          "x86_64-unix/winex11.so", "i386-unix/wine64"):
            if not files.get("/usr/lib/wine/" + component):
                raise ValueError(f"Missing Wine desktop component {component}")
        if (window in files or not files[approval].endswith(b"\n")
                or any(line.endswith(b" gdi.exe") for line in files[approval].splitlines())):
            raise ValueError("Ambiguous SLR4 diagnostic GDI approval")
        gdi = files["/usr/lib/wine/x86_64-windows/gdi.exe"]
        files[approval] += f"{hashlib.sha256(gdi).hexdigest()} {len(gdi)} gdi.exe\n".encode("ascii")
        files[window] = files["/usr/bin/slr4-test"]
        volume.add(BUILD / "slr4-x11", "/usr/bin/slr4-x11")
        volume.dependencies(BUILD / "slr4-x11")
    source = Path(__file__).resolve().parents[1]
    for script in ("slr4_inventory.py", "slr4_stage.py"):
        files["/usr/share/usherb/" + script] = (source / "examples" / script).read_bytes()
    files["/usr/share/usherb/slr4_local.py"] = (source / "tests/slr4_local.py").read_bytes()
    for name in ("proton", "filelock.py", "LICENSE", "LICENSE.proton", "ORIGIN",
                 "files/bin/wineserver", "files/share/default_pfx/drive_c/windows/system32/README"):
        files[probe + name] = files[normal + name]
    # pv-adverb can select a graphics provider's zlib outside the default
    # search path. Python needs zlib and wine/ntdll.so needs libgcc_s.
    # Use only packaged support libraries, never a foreign libc, loader,
    # Home path or ambient LD_LIBRARY_PATH.
    required = ("libz.so.1", "libgcc_s.so.1")
    for name in (*required, "libexpat.so.1", "libffi.so.8", "libuuid.so.1",
                 "libbz2.so.1.0", "liblzma.so.5", "libcrypto.so.3"):
        origin = "/lib/x86_64-linux-gnu/" + name
        if origin in files:
            files[probe + "python-libs/" + name] = files[origin]
        elif name in required:
            raise ValueError(f"Missing packaged SLR4 diagnostic dependency {name}")
    # The original production helper opens /usr/lib/wine. Inside Valve's
    # pivot that path belongs to the runtime. Use a separate fixed adapter.
    volume.add(BUILD / "slr4-proton", probe + "files/bin/wine")
    files[probe + "beacon.py"] = (Path(__file__).resolve().parents[1] /
                                  "tests/slr4_beacon.py").read_bytes()
