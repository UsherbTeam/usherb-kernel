# SPDX-License-Identifier: GPL-2.0-only
"""Put the distribution's PID 1 and Usherb's stage scripts in the GRUB module."""
from pathlib import Path, PurePosixPath
import io
import os
import subprocess
import zipfile
import sys
import tarfile

from packages import ROOT, append, command, read_package, require, save
from python_runtime import PythonRuntime
from qt_runtime import include_qt
from qt_repo import include_repo
from desktop_icons import include_icons


def import_init(path, files, manifest):
    require(command("dpkg-deb", "-f", path, "Architecture") == "amd64", "Expected amd64 runit")
    version = command("dpkg-deb", "-f", path, "Version")
    # Read the package as data. Never install an init package on the build host.
    with subprocess.Popen(["dpkg-deb", "--fsys-tarfile", path], stdout=subprocess.PIPE) as proc:
        with tarfile.open(fileobj=proc.stdout, mode="r|") as archive:
            for member in archive:
                if str(PurePosixPath(member.name)) not in (
                        "sbin/runit", "usr/sbin/runit", "usr/bin/runit", "bin/runit",
                        "lib/runit/runit", "usr/lib/runit/runit"):
                    continue
                if not member.isfile():
                    continue
                require(member.mode & 0o111 and 64 <= member.size <= 2**20, "Invalid runit program")
                data = archive.extractfile(member).read()
                require(data.startswith(b"\x7fELF\x02\x01\x01") and data[18:20] == b"\x3e\x00",
                        "Expected x86-64 runit")
                require("sbin/runit" not in files, "Duplicate runit")
                files["sbin/runit"] = (True, data)
        while proc.stdout.read(65536):
            pass
        require(proc.wait() == 0, "Could not read runit package")
    require("sbin/runit" in files, "Missing runit binary in package")
    print("PID 1: Ubuntu runit", version)
    manifest.append("apt runit " + version)


def include_calculator(files, runtime, binaries):
    """Ship the contributor's original script plus a private minimal CPython."""
    python = binaries.get("usr/bin/python3.12")
    require(python and python[0] and runtime.version == "python3.12",
            "Missing calculator interpreter")
    require({"encodings/__init__.py", "encodings/utf_8.py", "os.py"} <= runtime.sources.keys(),
            "Missing calculator codecs")
    output = io.BytesIO()
    with zipfile.ZipFile(output, "w", compression=zipfile.ZIP_STORED) as target:
        for path, data in sorted(runtime.sources.items()):
            # No site, pip, third-party extensions or scripts from the package.
            if path.startswith("encodings/") or path in (
                    "os.py", "io.py", "abc.py", "codecs.py", "stat.py", "posixpath.py",
                    "genericpath.py", "_collections_abc.py", "_sitebuiltins.py"):
                target.writestr(zipfile.ZipInfo(path), data)
    files["usr/lib/usherb-calc/python"] = python
    files["usr/lib/usherb-calc/lib/python312.zip"] = (False, output.getvalue())
    files["usr/share/usherb/hrghuiet.py"] = (False, (ROOT / "hrghuiet.py").read_bytes())
    files["usr/bin/calc"] = (True, (ROOT / "user/calc").read_bytes())


def build(target, archives):
    files, manifest = {}, []
    runtime, binaries = PythonRuntime(), {}
    for archive in archives:
        package = command("dpkg-deb", "-f", archive, "Package")
        if package in ("python3.12-minimal", "libpython3.12-minimal"):
            _, _, version, entries = read_package(archive, runtime)
            binaries.update(entries)
            manifest.append(f"apt {package} {version}")
        elif package == "runit":
            import_init(archive, files, manifest)
        else:
            append(files, manifest, archive)
    require("sbin/runit" in files, "Missing runit package")
    for stage in "123":
        script = (ROOT / "init" / stage).read_bytes()
        # A missing application or data disk must never select the live
        # image's unauthenticated console on the installed Native system.
        native = b"1" if os.environ.get("NATIVE_DESKTOP") == "1" else b"0"
        files["etc/runit/" + stage] = (True, script.replace(b"@NATIVE_DESKTOP@", native))
    include_calculator(files, runtime, binaries)
    include_icons(files, native=(native == b"1"))
    # The USTAR writer stores the executable once and deduplicates aliases.
    desktop = (True, (ROOT / "build/yde").read_bytes())
    files["usr/share/usherb/ushell2.png"] = (False, (ROOT / "examples/ushell2.png").read_bytes())
    for name in ("yde", "ude", "ushell", "ushow", "ushell2"):
        files["usr/bin/" + name] = desktop
    files["usr/bin/wmtest"] = (True, (ROOT / "build/wmtest").read_bytes())
    files["usr/bin/wlrun"] = (True, (ROOT / "build/wlrun").read_bytes())
    files["usr/bin/wltest"] = (True, (ROOT / "build/wltest").read_bytes())
    files["usr/bin/wlserver"] = (True, (ROOT / "build/wlserver").read_bytes())
    for name in ("libwayland-client.so.0", "libwayland-server.so.0", "libffi.so.8"):
        require("lib/x86_64-linux-gnu/" + name in files, "Missing " + name)
    include_qt(files, manifest)
    include_repo(files)
    files["usr/bin/xdgtest"] = (True, (ROOT / "build/xdgtest").read_bytes())
    save(target, files, manifest)


if __name__ == "__main__":
    build(Path(sys.argv[1]), [Path(arg).resolve() for arg in sys.argv[2:]])
