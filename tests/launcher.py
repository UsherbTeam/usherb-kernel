# SPDX-License-Identifier: GPL-2.0-only
"""Start a release using only sh run.sh from outside its directory."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile

from boot import BANNER, Console, ROOT, RELEASE


def check_python_ipc(terminal):
    # The same program in the original distro interpreters, including offline.
    terminal.run("python3 -c 'import os, socket, select; a,b=socket.socketpair(); "
                 "p=os.fork(); (a.send(bytes([42])),os._exit(0)) if p==0 else None; "
                 "r=select.select([b],[],[],5)[0]; assert r == [b]; print(b.recv(1)[0],os.waitpid(p,0)[1])'",
                 "42 0", timeout=60)
    terminal.run("python3 -c 'import threading as t; a=[]; "
                 "w=t.Thread(target=lambda: a.append(t.get_native_id())); w.start(); w.join(); "
                 "assert a and a[0]!=t.get_native_id(); print(6*7, len(a))'",
                 "42 1", timeout=60)


def check_neofetch(terminal):
    terminal.run("type -P neofetch", "/usr/bin/neofetch")
    # Upstream 7.x exits with 1 on --version, so verify its output.
    if not re.search(r"\nNeofetch \d+\.", terminal.run("neofetch --version", timeout=40)):
        raise AssertionError("Missing packaged Neofetch")
    output = terminal.run("neofetch", timeout=60)
    if not all(token in output for token in ("OS:", "Usherb", "Kernel:", RELEASE, "Shell:", "bash")):
        raise AssertionError(output)


def start(folder, expected=None, *flags):
    cmd = ["sh", str(folder / "run.sh"), *flags]
    env = os.environ.copy()
    if expected == "no-pacman":
        env.pop("USHERB_PACMAN_CONFIG", None)
        tools = folder / "minimal-bin"
        tools.mkdir()
        for tool in ("sh", "wc", "python3", "qemu-system-x86_64", "mktemp", "cp", "ln", "rm"):
            (tools / tool).symlink_to(shutil.which(tool))
        env["PATH"] = str(tools)
    with subprocess.Popen(cmd, env=env, cwd=folder.parent, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE) as vm:
        try:
            terminal = Console(vm, None)
            banner = terminal.expect(timeout=150)
            if BANNER not in banner or "Filesystem unavailable" in banner or "recovery console" in banner:
                raise RuntimeError(banner)
            terminal.run('[[ -n "$BASH_VERSION" ]] && echo bash-ok', "bash-ok")
            terminal.run("apt install git", "Already installed: git")
            if expected == "no-pacman":
                terminal.run("pacman -S which", "Installed: which", timeout=175)
                terminal.run("which hello", "/usr/bin/hello")
                terminal.run("pacman -S neofetch", "Installed: neofetch", timeout=175)
                check_neofetch(terminal)
                print("Verified Arch x86_64 and any without host pacman, curl or zstd CLI.")
                return
            if expected == "debian":
                terminal.run("apt install neofetch", "Installed: neofetch", timeout=150)
                check_neofetch(terminal)
                # libmagic is not in the built-in provider table.
                terminal.run("apt install fbset", "Installed: fbset", timeout=175)
                mode = terminal.run("fbset -s")
                if not re.search(r"geometry\s+800\s+600\s+800\s+600\s+32", mode):
                    raise AssertionError("Linux fbset could not read the graphics mode")
                terminal.run("apt install file", "Installed: file", timeout=175)
                if "file-" not in terminal.run("file --version"):
                    raise AssertionError("file failed to load libmagic")
                terminal.run("apt install python3 sqlite3", "Installed: sqlite3", timeout=360)
                terminal.run("pacman -S jq", "Installed: jq", timeout=180)
                terminal.run("jq -n '6 * 7'", "42")
                terminal.run("sqlite3 :memory: 'select 21*2;'", "42")
                terminal.run("python3 -c 'import math; print(math.factorial(6))'", "720", timeout=45)
                check_python_ipc(terminal)
                terminal.calculator(40, 2, "+", 42)
                return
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
                terminal.run("apt download tree", "Downloaded: /var/cache/usherb/tree.deb", timeout=160)
                terminal.run("pacman -Sw which", "Downloaded: /var/cache/usherb/which.pkg.tar.zst", timeout=160)
                terminal.run("type -P tree || echo cache-only", "cache-only")
                terminal.run("type -P which || echo cache-only", "cache-only")
                if any(name in terminal.run("pkg list") for name in ("apt tree ", "pacman which ")):
                    raise AssertionError("Download must not count as installed")
                terminal.run("pacman -S qtpaint", "Installed: qtpaint", timeout=150)
                terminal.run("apt install tree", "Installed: tree", timeout=160)
                terminal.run("pacman -S neofetch", "Installed: neofetch", timeout=160)
                terminal.run("pacman -S which", "Installed: which", timeout=160)
                terminal.run("apt install jq", "Installed: jq", timeout=170)
                terminal.run("pacman -S python", "Installed: python", timeout=250)
                terminal.run("echo 'import math; print(math.isqrt(1764))' > /tmp/calc.py")
                terminal.run("echo persisted > /tmp/launch")
            terminal.run("apt download tree", "Already downloaded: /var/cache/usherb/tree.deb")
            terminal.run("pacman -Sw which", "Already downloaded: /var/cache/usherb/which.pkg.tar.zst")
            terminal.run("ls /var/cache/usherb", "tree.deb")
            terminal.run("ls /var/cache/usherb", "which.pkg.tar.zst")
            terminal.run("type -P qtpaint", "/usr/bin/qtpaint")
            check_neofetch(terminal)
            terminal.run("apt install tree", "Already installed: tree")
            terminal.run("hello", "Hello, world!")
            if "git version " not in terminal.run("git --version"):
                raise AssertionError("Git unavailable after package imports")
            terminal.run("type -P python", "/usr/bin/python")
            if not re.search(r"\nPython 3\.[0-9]+\.", terminal.run("python --version", timeout=40)):
                raise AssertionError("Python did not start")
            terminal.run("python -c 'print(6 * 7)'", "42", timeout=45)
            terminal.run("python3 /tmp/calc.py", "42", timeout=45)
            check_python_ipc(terminal)
            terminal.calculator(43, 1, "-", 42)
            terminal.run("python /root/pixels.py < /tmp/launch && echo pixels-ok",
                         "pixels-ok", timeout=45)
            terminal.run("python -c 'import sys; print(sys.stdin.isatty())'", "True", timeout=45)
            terminal.run("python -c 'import sys; print(sys.stdin.isatty())' < /tmp/calc.py",
                         "False", timeout=45)
            if not expected:
                # A session at the real CPython prompt, then back to Bash.
                vm.stdin.write(b"python -q\n")
                vm.stdin.flush()
                terminal.expect(b">>> ", timeout=45)
                vm.stdin.write(b"6 * 7\n")
                vm.stdin.flush()
                if "42" not in terminal.expect(b">>> ", timeout=20).splitlines()[1:-1]:
                    raise AssertionError("Interactive calculation failed")
                vm.stdin.write(b"exit()\n")
                vm.stdin.flush()
                terminal.expect(timeout=25)
            terminal.run("python -c 'import json; print(json.dumps([2, 3]))'", "[2, 3]", timeout=45)
            terminal.run("pacman -S python", "Already installed: python")
            terminal.run("jq -n '6 * 7'", "42")
            terminal.run("jq -C -n '7 * 6'", "42")
            terminal.run("pacman -S python which", "Already installed: which")
            terminal.run("which hello", "/usr/bin/hello")
            output = terminal.run("tree --version")
            if "tree v" not in output.lower():
                raise RuntimeError(output)
            for cmd in ("pkg list", "apt list --installed", "pacman -Q"):
                result = terminal.run(cmd)
                for entry in ("apt git", "apt tree", "pacman which", "apt jq", "apt libjq1",
                              "apt libonig5", "pacman python", "pacman glibc"):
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
    for name in ("run.sh", "host/packages.py", "host/serve.py",
                 "host/dependencies.py", "host/ports.py", "host/providers.py",
                 "host/archmirror.py", "host/zstd_stream.py", "host/python_runtime.py", "build/usherb.iso", "build/empty.img"):
        shutil.copyfile(ROOT / name, folder / name)
    qt_repo = ROOT / "qt-repo"
    shutil.copytree(qt_repo if qt_repo.is_dir() else ROOT / "build/qt-repo", folder / "qt-repo")
    disk = folder / "data.img"
    start(folder)
    cache = folder / "packages.img"
    before = cache.read_bytes()
    start(folder, "persisted", "--offline")
    if before != cache.read_bytes():
        raise AssertionError("Offline restart modified the package disk")
    cache.rename(folder / "arch.img")
    start(folder, "debian")
    cache.rename(folder / "ubuntu.img")
    start(folder, "no-pacman")
    subprocess.run(["e2fsck", "-fn", disk], check=True)
    disk.write_bytes(b"unexpected data")
    result = subprocess.run(["sh", folder / "run.sh"], timeout=8)
    if not result.returncode or disk.read_bytes() != b"unexpected data":
        raise RuntimeError("launcher did not protect an existing disk")
    print("Release launcher passed: NAT, live APT/Pacman, offline restart, disk integrity.")
