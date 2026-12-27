# SPDX-License-Identifier: GPL-2.0-only
"""Inspect and validate the actual Python package on an isolated Pacman DB."""
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import packages


def inspect(path):
    with subprocess.Popen(["zstd", "-dc", "--", path], stdout=subprocess.PIPE) as proc:
        with tarfile.open(fileobj=proc.stdout, mode="r|") as archive:
            for entry in archive:
                if not re.fullmatch(r"usr/(bin/python[\d.]*|lib/libpython[^/]*\.so.*|"
                                    r"lib/python[\d.]+/lib-dynload/math\..+\.so)", entry.name):
                    continue
                print(entry.name, entry.size, entry.linkname, flush=True)
                if entry.isfile():
                    data = archive.extractfile(entry).read()
                    versions = re.findall(rb"GLIBC_(\d+)\.(\d+)\x00", data)
                    if versions:
                        print("Max GLIBC version", max((int(a), int(b)) for a, b in versions))
                    print("Libraries", sorted(set(re.findall(rb"lib[a-z0-9._-]+\.so[\d.]*\x00", data)))[:12])
        while proc.stdout.read(65536):
            pass
        assert proc.wait() == 0


with tempfile.TemporaryDirectory() as work:
    package = packages.fetch("pacman", "python", Path(work))
    inspect(package)
    manager, name, version, files = packages.read_package(package)
    print(manager, name, version, len(files), sum(len(data) for _, data in files.values()))
    print("commands", [path for path, (exe, _) in files.items() if exe])
    print("libraries", [path for path in files if "libpython" in path])
    assert "usr/bin/python" in files
    assert "usr/bin/python3" in files
    assert any("encodings/__init__.py" in item or item.endswith(".zip") for item in files)
