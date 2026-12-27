# SPDX-License-Identifier: GPL-2.0-only
"""Build a small x86-64 pacman repository. Also include offline packages."""
import hashlib
import io
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile

from dependencies import resolve
from linux_apps import NAMES
from packages import ROOT, DELTA_LIMIT, read_package, register_qt_clients, require, save

# A new client built with qtwindow.cpp can opt into either delivery path.
APPS = {"qtcalc": "Calculator", "qtclock": "UTC clock", "qtpaint": "Pixel editor",
        "qt6pad": "Qt 6 Widgets counter"}
OFFLINE = {"qtcalc", "qtclock", "qt6pad"}


def pack(name, version, description, binary, target):
    metadata = f"""pkgname = {name}
pkgbase = {name}
pkgver = {version}
pkgdesc = Usherb {description}
arch = x86_64
builddate = 0
packager = Usherb Team
license = GPL-2.0-only
size = {len(binary)}
depend = {"qt6-base" if name == "qt6pad" else "qt5-base"}
depend = wayland
""".encode("ascii")
    payload = io.BytesIO()
    with tarfile.open(fileobj=payload, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        notices = (ROOT / "examples/YDE-FONTS.txt").read_bytes()
        for path, data, mode in ((".PKGINFO", metadata, 0o644),
                                 ("usr/bin/" + name, binary, 0o755),
                                 ("usr/share/licenses/" + name + "/YDE-FONTS.txt", notices, 0o644)):
            info = tarfile.TarInfo(path)
            info.size, info.mode = len(data), mode
            tar.addfile(info, io.BytesIO(data))
    subprocess.run(["zstd", "-q", "-f", "-o", target, "-"], input=payload.getvalue(), check=True)


def include_repo(files):
    native = os.environ.get("NATIVE_DESKTOP") == "1"
    version = (ROOT / "VERSION").read_text(encoding="ascii").strip() + "-1"
    repo = ROOT / "build/qt-repo"
    repo.mkdir(exist_ok=True)
    records, listing = [], []
    for name, description in sorted(APPS.items()):
        binary = (ROOT / "build" / name).read_bytes()
        package = repo / f"{name}-{version}-x86_64.pkg.tar.zst"
        pack(name, version, description, binary, package)
        digest = hashlib.sha256(package.read_bytes()).hexdigest()
        records.append(f"{name} {version} {digest}\n")
        # Round-trip even the bundled programs through the Arch importer.
        manager, actual, release, items = read_package(package)
        path = "usr/bin/" + name
        require((manager, actual, release) == ("pacman", name, version) and
                items == {path: (True, binary)}, f"Bad Qt package {name}")
        require(not resolve(manager, items, lambda _: None), f"Missing dependencies for {name}")
        register_qt_clients(items, [path])
        require(path + ".qtapp" in items, "Not a Qt Wayland client")
        mode = "offline" if native or name in OFFLINE else "online"
        listing.append(f"usherb-qt {name} {version} {mode}\n")
        if mode == "offline":
            with tempfile.TemporaryDirectory() as work:
                delta = Path(work) / "qt.tar"
                save(delta, items, [f"{manager} {name} {version}"], DELTA_LIMIT)
                files[f"usr/lib/usherb-repo/{name}.tar"] = (False, delta.read_bytes())
    if native:
        listing.extend(f"native {name} bundled\n" for name in ("firefox", "dolphin", "kate", "konsole"))
    else:
        listing.extend(f"linux-apps {name} Arch container\n" for name in NAMES)
    files["usr/lib/usherb-repo/index"] = (False, "".join(listing).encode("ascii"))
    (repo / "index").write_text("".join(records), encoding="ascii")
