# SPDX-License-Identifier: GPL-2.0-only
"""Exercise guest Linux ABI probes on a disposable v1 disk, including SIGILL recovery."""
import io
import os
from pathlib import Path
import struct
import subprocess
import tarfile
import tempfile

from boot import boot, ROOT


def make_disk(path, extras=()):
    subprocess.run(["gcc", "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none",
                    str(ROOT / "tests/abi.S"), "-o", "abi"], check=True)
    for probe in ("fbabi", "inputabi", "taskabi", "ipcabi"):
        subprocess.run(["gcc", "-Os", "-nostdlib", "-static", "-fno-stack-protector",
                        "-ffreestanding", "-no-pie", "-mgeneral-regs-only", "-mno-red-zone",
                        "-Wl,--build-id=none", str(ROOT / f"tests/{probe}.c"), "-o", probe],
                       check=True)
    subprocess.run(["gcc", "-Os", "-Wall", "-Wextra", "-no-pie", "-pthread",
                    str(ROOT / "tests/threads.c"), "-o", "threads"], check=True)
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for name, body, mode in (("etc/usherb.packages", b"test abi 1\n", 0o444),
                                 ("usr/bin/abi", Path("abi").read_bytes(), 0o555),
                                 ("usr/bin/fbabi", Path("fbabi").read_bytes(), 0o555),
                                 ("usr/bin/inputabi", Path("inputabi").read_bytes(), 0o555),
                                 ("usr/bin/threads", Path("threads").read_bytes(), 0o555),
                                 ("usr/bin/taskabi", Path("taskabi").read_bytes(), 0o555),
                                 ("usr/bin/ipcabi", Path("ipcabi").read_bytes(), 0o555), *extras):
            item = tarfile.TarInfo(name)
            item.size, item.mode = len(body), mode
            tar.addfile(item, io.BytesIO(body))
    block = data.getvalue()
    checksum = 2166136261
    for byte in block:
        checksum = ((checksum ^ byte) * 16777619) & 0xffffffff
    with path.open("wb") as disk:
        disk.write(struct.pack("<16sII", b"USHERB-PKG-1", len(block), checksum))
        disk.seek(512)
        disk.write(block)
        disk.truncate((24 << 20) + 512)


with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    disk = Path("packages.img")
    make_disk(disk, [("usr/bin/grep", b"#!/bin/bash\necho packaged-grep\n", 0o555)])
    subprocess.run(["sh", str(ROOT / "mkfs.sh"), "data.img"], check=True)
    with boot("data.img", disk) as vm:
        vm.expect(timeout=45)
        vm.run("pkg list", "test abi 1")
        vm.run("grep", "packaged-grep")
        if vm.run("ls /usr/bin").splitlines().count("grep") != 1:
            raise AssertionError("Package should override BusyBox alias")
        # Each probe exits with both event nodes open. Check release on exit.
        for _ in range(2):
            vm.run("inputabi; echo input-status=$?", "input-status=0")
        vm.run("taskabi; echo task-status=$?", "task-status=0", timeout=40)
        vm.run("ipcabi; echo ipc-status=$?", "ipc-status=0", timeout=40)
        vm.run("threads", "pthread: 24 joins, 6000 increments, TLS, fd and TIDs OK", timeout=45)
        vm.run("echo pthread-status=$?", "pthread-status=0")
        vm.run("fbabi; echo status=$?", "status=132")
        vm.run("fbtest info", "800x600 32bpp BGRX stride=3200")
        vm.run("abi; echo status=$?", "status=132")
        vm.run("echo shell-ok", "shell-ok")
        vm.run("hello", "Hello, world!")
    # The Linux fbdev probe dies with SIGILL while holding a mapping. The
    # last reference must restore VGA and allow a fresh SVGA FIFO on reopen.
    with boot("data.img", disk, video="vmware") as vm:
        if "Graphics: VMware SVGA II" not in vm.expect(timeout=45):
            raise AssertionError("Missing SVGA II during fbdev probe")
        vm.run("fbabi; echo status=$?", "status=132")
        vm.run("fbtest info", "800x600 32bpp BGRX stride=3200")
        vm.run("echo shell-ok", "shell-ok")
    with disk.open("r+b") as f:
        f.seek(512)
        f.write(b"!")
    before = disk.read_bytes()
    with boot("data.img", disk) as vm:
        if "Package disk invalid" not in vm.expect(timeout=45):
            raise AssertionError("Corruption not detected")
        vm.run("type -P abi || echo rejected", "rejected")
        vm.run("hello", "Hello, world!")
    assert disk.read_bytes() == before
    # A perfectly checksummed USTAR cannot mix cache entries or PID 1
    # scripts with installed package contents, even on an old package disk.
    for path in ("etc/runit/2", "var/cache/usherb/mixed.deb"):
        make_disk(disk, [(path, b"#!/bin/bash\nexit 1\n", 0o555)])
        with boot("data.img", disk) as vm:
            if "Package disk invalid" not in vm.expect(timeout=45):
                raise AssertionError(f"Accepted restricted payload {path}")
            vm.run("busybox readlink /proc/1/exe", "/sbin/runit")
            vm.run("type -P abi || echo rejected", "rejected")
    print("Legacy disk, child fault recovery and damaged package checks passed.")
