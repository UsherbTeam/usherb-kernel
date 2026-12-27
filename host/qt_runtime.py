# SPDX-License-Identifier: GPL-2.0-only
"""Collect Qt's transitive runtime libraries from the Ubuntu build environment."""
from pathlib import Path
import re
import sys
import subprocess

from packages import ROOT, command, library_path, require


def owner(path):
    # dpkg metadata can use pre-usrmerge paths even on usrmerged hosts.
    for name in dict.fromkeys((str(path), str(path.resolve()), str(path.resolve()).removeprefix("/usr"))):
        match = subprocess.run(["dpkg-query", "-S", name], capture_output=True, text=True)
        for row in match.stdout.splitlines():
            package, _, item = row.partition(": ")
            if item == name and re.fullmatch(r"[a-z0-9+.-]+(:amd64)?", package):
                return package
    raise ValueError(f"No dpkg owner for {path}")


def linked_libraries(program):
    # Only run ldd on our built executables and the Ubuntu platform plugin.
    # User-supplied packages are always read as data by packages.py.
    dependencies = command("ldd", program).splitlines()
    for line in dependencies:
        require("not found" not in line, f"Qt runtime dependency missing: {line}")
        if "=>" not in line:
            continue
        name, _, raw, *_ = line.split()
        path = Path(raw)
        require(path.is_absolute() and path.resolve().is_relative_to("/usr/lib/x86_64-linux-gnu")
                and re.fullmatch(r"[a-zA-Z0-9+_.-]+", name), f"Unexpected Qt library {line}")
        yield name, path


MINIMAL = Path("/usr/lib/x86_64-linux-gnu/qt6/plugins/platforms/libqminimal.so")


def libraries():
    for obj in (ROOT / "build/qtplot", ROOT / "build/qt6pad", MINIMAL):
        # Qt GUI also supplies libpng for the YDE theme loader.
        yield from linked_libraries(obj)


def include_qt(files, manifest):
    program = ROOT / "build/qtplot"
    files["usr/bin/qtplot"] = (True, program.read_bytes())
    files["usr/lib/usherb-qt6/platforms/libqminimal.so"] = (False, MINIMAL.read_bytes())
    packages = {owner(MINIMAL)}
    for name, path in libraries():
        key = library_path(name)
        if key in files:
            continue
        package = owner(path.resolve())
        packages.add(package)
        files[key] = (False, path.read_bytes())
    for name in ("libpng16.so.16", "libQt6Widgets.so.6", "libQt6Core.so.6", "libQt6Gui.so.6", "libQt5Core.so.5", "libQt5Gui.so.5", "libwayland-client.so.0"):
        require(library_path(name) in files, f"Missing Qt dependency {name}")
    sources = set()
    docs = ROOT / "build/qt-notices"
    docs.mkdir(exist_ok=True)
    for package in sorted(packages):
        name = package.split(":")[0]
        version = command("dpkg-query", "-W", "--showformat=${Version}", package)
        source = command("dpkg-query", "-W", "--showformat=${source:Package}=${source:Version}", package)
        sources.add(source)
        manifest.append(f"apt {name} {version}")
        info = Path("/usr/share/doc") / name / "copyright"
        (docs / (name + ".copyright")).write_bytes(info.read_bytes())
    (ROOT / "build/qt-sources").write_text("".join(s + "\n" for s in sorted(sources)))
    print("Qt runtime:", ", ".join(sorted(packages)))


if __name__ == "__main__" and sys.argv[1:] == ["--list-packages"]:
    for package in sorted({owner(MINIMAL)} | {owner(path.resolve()) for _, path in libraries()}):
        print(package)
