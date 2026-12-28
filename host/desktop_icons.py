# SPDX-License-Identifier: GPL-2.0-only
"""Collect distribution artwork separately from the YDE program and font."""
import hashlib
import io
from pathlib import Path
import zipfile

from packages import ROOT, command, require
from extra_icons import DIRECTORY, include_extra_icons, raster
from panel_icons import include_panel_icons


def include_icons(files, native):
    icons = {}
    include_panel_icons(icons)
    include_extra_icons(icons, native)
    originals = {}
    version = command("dpkg-query", "-W", "-f=${Version}", "breeze-icon-theme")
    credits = [f"KDE Breeze {version}, https://invent.kde.org/frameworks/breeze-icons",
               "Application icons rasterized to PNG from the accompanying original SVGs.",
               "Breeze artwork is distributed under its accompanying license.",
               "Firefox and the Firefox logo are trademarks of the Mozilla Foundation."]
    folder = Path("/usr/share/icons/breeze/apps/48")
    # These are the Icon= IDs from KDE's desktop entries. Do not copy
    # runner-specific ~/.local overrides or use untrusted theme paths.
    for name, ids in (("dolphin", ("system-file-manager", "org.kde.dolphin", "dolphin")),
                      ("kate", ("kate", "org.kde.kate")),
                      ("konsole", ("utilities-terminal", "org.kde.konsole", "konsole"))):
        path = next((p for p in (folder / (i+".svg") for i in ids) if p.is_file()), None)
        require(path is not None, f"Missing KDE application artwork for {name}")
        data = path.read_bytes()
        icons[DIRECTORY + name + ".png"] = (False, raster(str(path), data))
        originals["Breeze/" + path.name] = data
        credits.append(f"{name}.png from {path}")
        print("Original KDE application icon", name, path)
    for name in ("GPL-3", "LGPL-3", "LGPL-2.1"):
        originals["Breeze/" + name] = (Path("/usr/share/common-licenses") / name).read_bytes()
    originals["Breeze/copyright"] = Path("/usr/share/doc/breeze-icon-theme/copyright").read_bytes()
    # Native carries its exact Firefox and Steam package icons on Desktop.
    # The smaller image has no Mozilla apt repository, so pin the release icon.
    if not native:
        upstream = ROOT / "vendor/mozilla"
        logo = (upstream / "default128.png").read_bytes()
        require(hashlib.sha256(logo).hexdigest() ==
                "9926bbb47e152c9747c8e7fbe9d7679fbcf221a4aa13400cbf1d2da3210d1b20",
                "Unexpected Mozilla artwork")
        icons[DIRECTORY + "firefox.png"] = (False, logo)
        for name in ("ORIGIN", "LICENSE"):
            originals["Mozilla/" + name] = (upstream / name).read_bytes()
    originals["README.txt"] = ("\n".join(credits) + "\n").encode()
    output = io.BytesIO()
    with zipfile.ZipFile(output, "w") as archive:
        for name, data in sorted(originals.items()):
            archive.writestr(zipfile.ZipInfo(name), data, compress_type=zipfile.ZIP_DEFLATED)
    icons[DIRECTORY + "sources.zip"] = (False, output.getvalue())
    for name, (executable, data) in icons.items():
        require(name.startswith(DIRECTORY) and "/" not in name[len(DIRECTORY):]
                and not executable and data and name not in files, "Invalid icon entry " + name)
        files[name] = (False, data)
    print("uShell 2 package artwork", sorted(icons))
