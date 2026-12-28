# SPDX-License-Identifier: GPL-2.0-only
"""Collect original application artwork for the guest, without installing apps."""
import io
from pathlib import Path, PurePosixPath
import shlex
import struct
import subprocess as sp
import sys
import tarfile
import tempfile
import zipfile

from packages import archive_stream, command, fetch, require
from qt_runtime import owner


DIRECTORY = "usr/share/usherb/icons/"
HICOLOR = "usr/share/icons/hicolor/"
QT_LOGO = ":/qt-project.org/qmessagebox/images/qtlogo-64.png"


def qt_logo(work):
    # This is the resource used by QMessageBox::aboutQt. Link Widgets even
    # though only QtCore's QFile is called, so its resources are registered.
    flags = shlex.split(command("pkg-config", "--cflags", "--libs", "Qt6Widgets"))
    tool, target = work / "read-qt-logo", work / "qtlogo-64.png"
    source = """#include <QFile>
#include <QString>
int main(int argc, char **argv) {
    return argc == 3 && QFile::copy(QString::fromLocal8Bit(argv[1]),
                                    QString::fromLocal8Bit(argv[2])) ? 0 : 1;
}
"""
    sp.run(["c++", "-std=c++17", "-fPIC", "-Wl,--no-as-needed", "-x", "c++", "-",
            "-o", tool, *flags], input=source, text=True, check=True)
    sp.run([tool, QT_LOGO, target], check=True)
    libdir = Path(command("pkg-config", "--variable=libdir", "Qt6Widgets"))
    package = owner((libdir / "libQt6Widgets.so.6").resolve())
    version = command("dpkg-query", "-W", "--showformat=${Version}", package)
    doc = Path("/usr/share/doc") / package.split(":")[0] / "copyright"
    return QT_LOGO, target.read_bytes(), doc.read_bytes(), f"{package} {version}"


def candidates(app):
    if app == "xterm":
        return [HICOLOR + "48x48/apps/xterm-color.png",
                HICOLOR + "48x48/apps/xterm-color_48x48.png",
                HICOLOR + "48x48/apps/xterm-color.xpm",
                HICOLOR + "48x48/apps/xterm-color_48x48.xpm",
                HICOLOR + "48x48/apps/xterm.png",
                "usr/share/pixmaps/xterm-color_48x48.xpm",
                "usr/share/pixmaps/xterm-color.xpm",
                "usr/share/pixmaps/xterm.xpm"]
    icon = "org.xfce.mousepad" if app == "mousepad" else app
    return [HICOLOR + f"scalable/apps/{icon}.svg",
            HICOLOR + f"128x128/apps/{icon}.png",
            HICOLOR + f"48x48/apps/{icon}.png"]


def packaged_icon(work, app):
    # Geany splits program and data between two packages. A doc directory
    # can be a symlink to its counterpart, so read only regular files.
    packages = ("geany-common", "geany") if app == "geany" else (app,)
    paths = candidates(app)
    docs = [f"usr/share/doc/{p}/copyright" for p in packages]
    wanted = set(paths + docs)
    entries, versions = {}, []
    for package in packages:
        deb = fetch("apt", package, work)
        require(command("dpkg-deb", "-f", deb, "Package") == package, "Wrong icon package")
        versions.append(package + " " + command("dpkg-deb", "-f", deb, "Version"))
        with archive_stream(["dpkg-deb", "--fsys-tarfile", deb]) as stream:
            with tarfile.open(fileobj=stream, mode="r|") as archive:
                for member in archive:
                    name = str(PurePosixPath(member.name))
                    if member.isfile() and name in wanted and 0 < member.size <= 2**20:
                        entries[name] = archive.extractfile(member).read()
        icon = next((name for name in paths if name in entries), None)
        notice = next((name for name in docs if name in entries), None)
        if icon and notice:
            return icon, entries[icon], entries[notice], ", ".join(versions)
    raise ValueError(f"No original icon and copyright for {app}")


def breeze_xterm(_work, _app):
    # KDE ships a dedicated xterm icon in Breeze 5.115.
    path = Path("/usr/share/icons/breeze/apps/48/xterm.svg")
    notice = Path("/usr/share/doc/breeze-icon-theme/copyright")
    version = command("dpkg-query", "-W", "--showformat=${Version}", "breeze-icon-theme")
    return str(path), path.read_bytes(), notice.read_bytes(), f"breeze-icon-theme {version}"


def raster(source, data):
    kind = PurePosixPath(source).suffix[1:]
    if kind == "svg":
        data = sp.check_output(["rsvg-convert", "-a", "-w", "128", "-h", "128"], input=data)
        kind = "png"
    # Preserve the packaged raster dimensions and transparency. Force
    # 8-bit RGBA even for indexed PNGs such as Qt's original logo.
    png = sp.check_output(["convert", kind + ":-", "-strip", "PNG32:-"], input=data)
    require(png.startswith(b"\x89PNG\r\n\x1a\n") and len(png) >= 26, "Invalid icon")
    w, h = struct.unpack_from(">II", png, 16)
    require(0 < w == h <= 256 and png[24:26] == b"\x08\x06", "Unsupported icon format")
    return png


def include_extra_icons(files, native: bool):
    originals = {}
    credits = ["Original artwork distributed separately under the accompanying notices.",
               "PNG copies use 8-bit RGBA. SVG artwork was rasterized at 128 px.",
               "Qt is a trademark of The Qt Company Ltd."]
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)

        def add(app, artwork):
            path, data, notice, package = artwork
            png = raster(path, data)
            files[DIRECTORY + app + ".png"] = (False, png)
            originals[app + "/" + PurePosixPath(path).name] = data
            originals[app + "/copyright"] = notice
            credits.append(f"{app}.png  Ubuntu {package}  {path}")
            if app == "mousepad":
                credits.append("Mousepad uses the GNOME Design Team Adwaita icon template, "
                               "https://creativecommons.org/licenses/by-sa/4.0/")
            print(f"Launcher icon {app} from {package} {path}")

        try:
            add("qt", qt_logo(work))
        except (OSError, ValueError, sp.SubprocessError) as error:
            print(f"Qt resource unavailable, retaining the original UDE glyph: {error}",
                  file=sys.stderr)
        if not native:
            for app in ("mousepad", "galculator", "xterm", "geany"):
                readers = (packaged_icon, breeze_xterm) if app == "xterm" else (packaged_icon,)
                for reader in readers:
                    try:
                        add(app, reader(work, app))
                        break
                    except (OSError, ValueError, sp.SubprocessError, tarfile.TarError) as error:
                        print(f"Optional {app} icon via {reader.__name__} failed: {error}",
                              file=sys.stderr)

    # One deterministic archive keeps the small boot package table available
    # for applications. Retain the source images and distro attribution.
    originals["SOURCE.txt"] = ("\n".join(credits) + "\n").encode()
    licenses = ["GPL-3", "LGPL-3"]
    if not native:
        licenses.extend(["GPL-2", "LGPL-2.1"])
    for name in licenses:
        originals["licenses/" + name] = (Path("/usr/share/common-licenses") / name).read_bytes()
    output = io.BytesIO()
    with zipfile.ZipFile(output, "w") as archive:
        for name, data in sorted(originals.items()):
            archive.writestr(zipfile.ZipInfo(name), data, compress_type=zipfile.ZIP_DEFLATED)
    files[DIRECTORY + "extra-sources.zip"] = (False, output.getvalue())
