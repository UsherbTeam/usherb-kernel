# SPDX-License-Identifier: GPL-2.0-only
"""Check an independent production kernel with the guest window observers.

The release kernel has neither the syscall trace nor the diagnostic PIIX3
DMA path. Keep the two observer programs from the test image, so no client
screen ever has to leave this disposable VM. Do not modify the build tree.
"""
from pathlib import Path
import hashlib
import os
import select
import shutil
import subprocess
import sys
import time

from boot import ROOT
from steam_hover import SteamHover


def release_image(work):
    work.mkdir()
    for source in ROOT.iterdir():
        if source.name in ("Makefile", "VERSION") or source.suffix in (".c", ".h", ".S", ".inc", ".ld"):
            shutil.copyfile(source, work / source.name)
    shutil.copytree(ROOT / "user", work / "user")
    (work / "host").mkdir()
    shutil.copyfile(ROOT / "host/version.py", work / "host/version.py")
    subprocess.run(["make", "-j2", "NATIVE_DESKTOP=1", "NATIVE_DIAGNOSTICS=0",
                    "build/usherb.elf"], cwd=work, check=True)
    elf = work / "build/usherb.elf"
    if elf.read_bytes() == (ROOT / "build/usherb.elf").read_bytes():
        raise AssertionError("Expected distinct diagnostic and production kernels")
    print("Steam release kernel SHA256", hashlib.sha256(elf.read_bytes()).hexdigest(), flush=True)
    # Keep the two guest display observers in YDE and xsession.
    # All disk writes including the local account are private to the test.
    iso = work / "iso"
    shutil.copytree(ROOT / "build/iso", iso)
    shutil.copyfile(elf, iso / "boot/usherb.elf")
    image = work / "release.iso"
    subprocess.run(["grub-mkrescue", "-d", "/usr/lib/grub/i386-pc", "-o", image, iso],
                   cwd=work, check=True)
    sys.path.insert(0, str(ROOT / "host"))
    try:
        from native_vm import write_system
    finally:
        sys.path.pop(0)
    target = work / "system.raw"
    write_system(target, image, ROOT / "build/empty.img")
    return target


def check(session, home, presented, close_client):
    from xdesktop import launch
    system = release_image(Path.cwd() / "release-test")
    desktop = None
    if os.getenv("USHERB_VERIFY_STEAM_LAUNCHER") == "1":
        desktop = ROOT / "build/desktop-release.img"
        if not desktop.is_file():
            raise AssertionError("Missing second Desktop disk with production launcher")
    with session(home, system=system, desktop=desktop, nat=True, video="vmware",
                 as_user=True, prefer_kvm=True) as vm:
        log, _, _ = launch(vm, 4)
        start = time.monotonic()
        limit = start + 420
        hover = None
        while time.monotonic() < limit and len(log) <= 1024 * 1024:
            if any(marker in log for marker in (b"native exit /usr/bin/steam ", b"CPU fault",
                                                 b"User fault", b"Halted.")):
                raise AssertionError("Client stopped on production kernel")
            if presented(log):
                if hover is None:
                    print("Steam release kernel: sign-in presented after",
                          round(time.monotonic() - start, 1), "seconds", flush=True)
                    hover = SteamHover()
                    limit = time.monotonic() + 55
                if hover.observe(vm, log):
                    break
            if select.select([vm.process.stdout], [], [], .25)[0]:
                data = os.read(vm.process.stdout.fileno(), 8192)
                if not data:
                    raise AssertionError("Release VM exited")
                log.extend(data)
        if Path("trace.bin").stat().st_size:
            raise AssertionError("Unexpected kernel diagnostics on release boot")
        if not any(f"Steam UI preflight matched {n} pinned components".encode() in log
                   for n in (3, 4, 5)):
            raise AssertionError("Missing versioned Steam UI preflight on release kernel")
        if b"Steam unprivileged dual-ABI filter active" not in log:
            raise AssertionError("Missing Steam syscall policy confirmation on release kernel")
        if desktop is not None:
            if (b"Steam production launcher: private client streams" not in log or
                    any(marker in log for marker in (b"Steam PE64 diagnostic", b"Steam Client launched with:",
                                                     b"WaitingForCredentials", b"steamwebhelper.sh["))):
                raise AssertionError("Unexpected client diagnostics with the production launcher")
            print("Steam production launcher, syscall filter and private client streams OK", flush=True)
        if os.environ.get("USHERB_WINE_TEST") == "1" and b"Steam PE64 descriptor verified" not in log:
            raise AssertionError("Compatibility tool registration missing on the release kernel")
        if not (b"Steam updated client reused from Home, SHA256 OK" in log and
                b"Starting Valve client on Usherb" in log and b"Valve package SHA256 OK" not in log and
                b"X11 anonymous setup refused" in log and
                b"X11 local peer verified" in log and b"X11 pathname peer verified" in log and
                b"X11 server and pixel readback OK" in log and presented(log) and hover):
            raise AssertionError("Production kernel did not show the installed client's sign-in form")
        hover.summary()
        close_client(vm)
        if hover.responses != 31:
            raise AssertionError("Production kernel did not show all mouse responses")
        print("Release kernel: installed Steam sign-in, pointer and close OK", flush=True)
