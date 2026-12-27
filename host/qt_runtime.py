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
    # Only use ldd on our own executable just built from examples/qtplot.cpp.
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


def include_qt(files, manifest):
    program = ROOT / "build/qtplot"
    files["usr/bin/qtplot"] = (True, program.read_bytes())
    packages = set()
    for name, path in linked_libraries(program):
        key = library_path(name)
        if key in files:
            continue
        package = owner(path.resolve())
        packages.add(package)
        files[key] = (False, path.read_bytes())
    for name in ("libQt5Core.so.5", "libQt5Gui.so.5", "libwayland-client.so.0"):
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
    for package in sorted({owner(path.resolve()) for _, path in linked_libraries(ROOT / "build/qtplot")}):
        print(package)
