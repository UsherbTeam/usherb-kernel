# SPDX-License-Identifier: GPL-2.0-only
"""Start a release using only sh run.sh from outside its directory."""
from pathlib import Path
import shutil
import subprocess
import tempfile

from boot import Console, ROOT


def start(folder, expected=None, *flags):
    cmd = ["sh", str(folder / "run.sh"), *flags]
    with subprocess.Popen(cmd, cwd=folder.parent, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE) as vm:
        try:
            terminal = Console(vm, None)
            banner = terminal.expect(timeout=150)
            if "Filesystem unavailable" in banner or "recovery console" in banner:
                raise RuntimeError(banner)
            terminal.run('[[ -n "$BASH_VERSION" ]] && echo bash-ok', "bash-ok")
            if expected:
                terminal.run("cat /tmp/launch", expected)
            else:
                terminal.run("echo persisted > /tmp/launch")
                terminal.run("pkg add apt tree")
                terminal.run("pkg add pacman which")
                terminal.run("pkg pending", "pacman which")
            if expected:
                terminal.run("hello", "Hello, world!")
                terminal.run("which hello", "/usr/bin/hello")
                output = terminal.run("tree --version")
                if "tree v" not in output.lower():
                    raise RuntimeError(output)
                terminal.run("pkg clear")
        finally:
            vm.terminate()
            try:
                vm.wait(timeout=5)
            except subprocess.TimeoutExpired:
                vm.kill()
                vm.wait()


with tempfile.TemporaryDirectory() as work:
    folder = Path(work) / "Usherb Kernel"
    (folder / "build").mkdir(parents=True)
    (folder / "host").mkdir()
    for name in ("run.sh", "host/packages.py", "build/usherb.iso", "build/empty.img"):
        shutil.copyfile(ROOT / name, folder / name)
    disk = folder / "data.img"
    start(folder)
    start(folder, "persisted", "--sync")
    start(folder, "persisted")
    subprocess.run(["e2fsck", "-fn", disk], check=True)
    disk.write_bytes(b"unexpected data")
    result = subprocess.run(["sh", folder / "run.sh"], timeout=8)
    if not result.returncode or disk.read_bytes() != b"unexpected data":
        raise RuntimeError("launcher did not protect an existing disk")
    print("Release launcher passed: first boot, second boot, disk integrity and invalid disk.")
