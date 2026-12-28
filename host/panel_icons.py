# SPDX-License-Identifier: GPL-2.0-only
"""Rasterize the distribution's KDE Breeze artwork for the uShell 2 panel."""
import io
from pathlib import Path
import subprocess
import sys
import zipfile


THEME = Path("/usr/share/icons/breeze")
OUT = "usr/share/usherb/icons/"
# Order matches u2_icon() in examples/ushell2.h. These names are present in
# KDE/breeze-icons v5.115.0. Use a second ID for distribution symlink aliases.
ICONS = (
    ("devices/16/network-wireless",),
    ("devices/64/cpu",),
    ("devices/64/memory",),
    ("devices/16/computer",),
    ("actions/16/games-config-theme", "actions/16/draw-brush"),
    ("actions/16/notifications",),
    ("actions/16/dialog-ok", "actions/16/checkmark"),
    ("actions/16/notifications-disabled",),
)


def coverage(svg, shaded):
    png = subprocess.check_output(["rsvg-convert", "-w", "16", "-h", "16"], input=svg)
    rgba = subprocess.check_output(["convert", "png:-", "-depth", "8", "rgba:-"], input=png)
    if len(rgba) != 16 * 16 * 4 or not any(rgba[3::4]):
        raise ValueError("Invalid 16px Breeze panel raster")
    if not shaded:
        return rgba[3::4]
    # Breeze ships CPU and memory only as shaded device images. Preserve
    # their interior detail as luminance against the black status bar.
    return bytes((a * (r + 2*g + b) + 510) // 1020
                 for r, g, b, a in zip(rgba[::4], rgba[1::4], rgba[2::4], rgba[3::4]))


def include_panel_icons(files):
    if not THEME.is_dir():
        print("Breeze icon theme unavailable, using panel text labels", file=sys.stderr)
        return
    masks = bytearray()
    source = io.BytesIO()
    with zipfile.ZipFile(source, "w") as archive:
        def add(name, data):
            archive.writestr(zipfile.ZipInfo(name), data, compress_type=zipfile.ZIP_DEFLATED)

        add("README.txt", b"KDE Breeze Icons, copyright 2014 Uri Herrera and others.\n"
            b"LGPL-3.0-or-later. Original SVG files from the Ubuntu breeze-icon-theme package.\n"
            b"Usherb renders 16x16 monochrome panel masks using the included generator.\n"
            b"https://invent.kde.org/frameworks/breeze-icons\n")
        add("copyright", Path("/usr/share/doc/breeze-icon-theme/copyright").read_bytes())
        for license_name in ("LGPL-3", "GPL-3"):
            add(license_name, (Path("/usr/share/common-licenses") / license_name).read_bytes())
        add("panel_icons.py", Path(__file__).read_bytes())
        for names in ICONS:
            for name in names:
                path = THEME / (name + ".svg")
                if path.is_file():
                    svg = path.read_bytes()
                    add("icons/" + name + ".svg", svg)
                    masks.extend(coverage(svg, name.startswith("devices/64/")))
                    break
            else:
                print(f"Breeze {names[0]} unavailable, using a text label", file=sys.stderr)
                masks.extend(bytes(16 * 16))
    files[OUT + "panel-source.zip"] = (False, source.getvalue())
    files[OUT + "panel.a8"] = (False, bytes(masks))
