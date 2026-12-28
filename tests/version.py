# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the release target in a disposable tree, never the checkout."""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    (root / "host").mkdir()
    for name in ("Makefile", "host/version.py"):
        shutil.copyfile(ROOT / name, root / name)
    version = root / "VERSION"
    header = root / "build/usherb_version.h"
    for old, new in (("0.6.1", "0.6.2"), ("0.6.9", "0.6.10"), ("0.6.10", "0.6.11"), ("0.6.11", "0.6.12"), ("0.7.0", "0.7.1"), ("0.7.1", "0.7.2"), ("0.7.2", "0.7.3")):
        version.write_text(old + "\n")
        subprocess.run(["make", "-s", "build/usherb_version.h"], cwd=root, check=True)
        assert version.read_text() == old + "\n"
        assert header.read_text() == f'#define USHERB_VERSION "{old}"\n'
        subprocess.run(["make", "-s", "bump-patch"], cwd=root, check=True)
        subprocess.run(["make", "-s", "build/usherb_version.h"], cwd=root, check=True)
        assert version.read_text() == new + "\n"
        assert header.read_text() == f'#define USHERB_VERSION "{new}"\n'
    for invalid in ("0.6", "0.06.1", "0.6.x", "0.6.1\nother"):
        version.write_text(invalid)
        check = subprocess.run(["python3", "host/version.py", "--bump-patch"],
                               cwd=root, capture_output=True)
        assert check.returncode and version.read_text() == invalid
    print("Release validation and patch increments passed.")
