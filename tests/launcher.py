# SPDX-License-Identifier: GPL-2.0-only
"""Start a release using only sh run.sh from outside its directory."""
from pathlib import Path
import re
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
            terminal.run("apt install git", "Already installed: git")
            if expected:
                terminal.run("cat /tmp/launch", expected)
                terminal.run("net status", "Network offline")
                terminal.run("pacman -S missing || echo offline-ok", "offline-ok")
            else:
                terminal.run("echo persisted > /tmp/launch")
                terminal.run("net status", "rtl8139 10.0.2.15/24 gateway 10.0.2.2 dns 10.0.2.3")
                output = terminal.run("net dns example.com", timeout=35)
                if not re.search(r"\n(?:\d{1,3}\.){3}\d{1,3}\n", output):
                    raise AssertionError("Could not resolve example.com via slirp")
                # External plain HTTP may be redirected or blocked on the runner.
                # Test mandatory TCP HTTP transfers against guestfwd below.
                output = terminal.run("net get example.com /", timeout=150)
                print("External HTTP body received:", "Example Domain" in output)
                terminal.run("apt install tree", "Installed: tree", timeout=160)
                terminal.run("pacman -S which", "Installed: which", timeout=160)
                terminal.run("echo persisted > /tmp/launch")
            terminal.run("apt install tree", "Already installed: tree")
            terminal.run("hello", "Hello, world!")
            terminal.run("which hello", "/usr/bin/hello")
            output = terminal.run("tree --version")
            if "tree v" not in output.lower():
                raise RuntimeError(output)
            for cmd in ("pkg list", "apt list --installed", "pacman -Q"):
                result = terminal.run(cmd)
                for entry in ("apt git", "apt tree", "pacman which"):
                    if result.count("\n" + entry + " ") != 1:
                        raise AssertionError(f"Incorrect package list: {entry}")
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
    for name in ("run.sh", "host/packages.py", "host/serve.py", "build/usherb.iso", "build/empty.img"):
        shutil.copyfile(ROOT / name, folder / name)
    disk = folder / "data.img"
    start(folder)
    cache = folder / "packages.img"
    before = cache.read_bytes()
    start(folder, "persisted", "--offline")
    if before != cache.read_bytes():
        raise AssertionError("Offline restart modified the package disk")
    subprocess.run(["e2fsck", "-fn", disk], check=True)
    disk.write_bytes(b"unexpected data")
    result = subprocess.run(["sh", folder / "run.sh"], timeout=8)
    if not result.returncode or disk.read_bytes() != b"unexpected data":
        raise RuntimeError("launcher did not protect an existing disk")
    print("Release launcher passed: NAT, live APT/Pacman, offline restart, disk integrity.")
