# SPDX-License-Identifier: GPL-2.0-only
"""Collect the Valve launcher with its matching filelock and Python runtime.

Steam must still supply Wine and Steam Linux Runtime. Do not register an
incomplete tool or substitute a different build under Valve's name.
"""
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
