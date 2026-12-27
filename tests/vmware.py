# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the VMware installer in QEMU using only a disposable IDE disk."""
import hashlib
from contextlib import nullcontext
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from boot import BANNER, ROOT, boot
from qt import check_pixels, run_qtplot, until
from yde import key, run_yde, run_qt_packages
from vmnet import network_args, check_network, pair_disk, check_qt_download


BUILD = ROOT / "build"
BUNDLE = BUILD / "vmware"
INSTALLER = BUNDLE / "install.iso"
SIZE = 160 * 1024 * 1024
MARKER = 319487 * 512
DATA = MARKER + 512
LABEL = b"USHERB-VM-TARGET-1"
CANCELLED = b"Cancelled. No changes made.\r\n"
REFUSED = b"Disk refused. No changes made.\r\n"
COMPLETE = b"Installation complete.\r\n"


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(1024 * 1024):
            h.update(block)
    return h.digest()


def check_bundle():
    if digest(INSTALLER) != digest(BUILD / "install.iso"):
        raise AssertionError("Installer CD differs from the build")
    if (BUNDLE / "Usherb.vmx").exists() or (BUNDLE / "Usherb.iso-path").exists():
        raise AssertionError("Release bundle must contain only an unprepared VMX template")
    for script in ("prepare-vmware.sh", "prepare-vmware.cmd"):
        if (BUNDLE / script).read_bytes() != (ROOT / script).read_bytes():
            raise AssertionError(f"Missing or outdated {script}")
    vmx = {}
    for line in (BUNDLE / "Usherb.vmx.in").read_text(encoding="ascii").splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            vmx[key.strip()] = value.strip().strip('"')
    settings = {
        "firmware": "bios", "bios.bootOrder": "cdrom,hdd",
        "guestOS": "other-64", "numvcpus": "1", "memsize": "2048",
        "ethernet0.present": "TRUE", "ethernet0.connectionType": "nat",
        "ethernet0.virtualDev": "e1000", "ethernet0.startConnected": "TRUE",
        "ide0:1.present": "TRUE", "ide0:1.fileName": "Packages.vmdk",
        "svga.present": "TRUE", "mks.enable3d": "FALSE",
        "svga.autodetect": "FALSE", "svga.maxWidth": "2560", "svga.maxHeight": "1440",
        "svga.vramSize": "33554432", "usb.present": "FALSE",
        "ehci.present": "FALSE", "usb_xhci.present": "FALSE",
        "ide0:0.present": "TRUE", "ide0:0.fileName": "Usherb.vmdk",
        "ide1:0.present": "TRUE", "ide1:0.fileName": "@INSTALL_ISO@",
        "ide1:0.deviceType": "cdrom-image", "ide1:0.startConnected": "TRUE",
    }
    for key, value in settings.items():
        if vmx.get(key) != value:
            raise AssertionError(f"Bad VMX property {key}")
    lines = (BUNDLE / "Usherb.vmdk").read_text(encoding="ascii").splitlines()
    if ('RW 327680 FLAT "Usherb-flat.vmdk" 0' not in lines or
            'createType="monolithicFlat"' not in lines or 'ddb.adapterType = "ide"' not in lines):
        raise AssertionError("Expected one flat 160 MiB IDE disk")
    raw = BUNDLE / "Usherb-flat.vmdk"
    if raw.stat().st_size != SIZE:
        raise AssertionError("Unexpected flat extent size")
    with raw.open("rb") as stream:
        if stream.read(len(LABEL)) != LABEL:
            raise AssertionError("Missing VM target label")
        while block := stream.read(1024 * 1024):
            if block.count(0) != len(block):
                raise AssertionError("Nonzero data in the template")


def installer(disk, expected, choice=b"1", confirmation=b"INSTALL"):
    before = digest(disk)
    with boot(disk, video="vmware", iso=INSTALLER, memory="2048M") as vm:
        vm.expect(b"Select [1/2]: ", timeout=60)
        def type_line(line):
            # Real Workstation users have the virtual PS/2 keyboard, not
            # the CI serial port. Exercise Shift on the confirmation word.
            if expected == COMPLETE:
                for ch in line.decode("ascii") + "\n":
                    keys = (["shift"] if ch.isupper() else []) + [
                        "ret" if ch == "\n" else ch.lower()]
                    vm.qmp("send-key", keys=[{"type": "qcode", "data": k} for k in keys],
                           **{"hold-time": 30})
                    time.sleep(0.1)
            else:
                vm.process.stdin.write(line + b"\n")
                vm.process.stdin.flush()

        type_line(choice)
        if choice == b"1":
            vm.expect(b"Type INSTALL to continue: ", timeout=15)
            type_line(confirmation)
        # A refusal and a failed write are terminal results too. Report them
        # immediately rather than waiting for the success timeout.
        output = vm.expect((CANCELLED, REFUSED, COMPLETE,
                            b"Installation failed. Disk may be incomplete.\r\n"), timeout=300)
        if not output.endswith(expected.decode("ascii").replace("\r", "")):
            for dev in vm.qmp("query-blockstats"):
                stats = dev.get("stats", {})
                print(dev.get("device"), {k: stats.get(k) for k in (
                    "rd_bytes", "wr_bytes", "flush_operations", "failed_wr_operations")})
            raise AssertionError(f"Expected {expected!r}, got {output[-400:]!r}")
    if expected != COMPLETE and digest(disk) != before:
        raise AssertionError("A cancelled or refused installation changed the disk")


def compare(stream, image):
    with image.open("rb") as source:
        while block := source.read(1024 * 1024):
            if stream.read(len(block)) != block:
                raise AssertionError(f"Installed bytes differ from {image.name}")


def check_installed(disk, pristine):
    if disk.stat().st_size != SIZE:
        raise AssertionError("Installer resized the extent")
    with disk.open("rb") as stream:
        compare(stream, BUILD / "usherb.iso")
        if stream.tell() > MARKER:
            raise AssertionError("ISO overlaps metadata")
        stream.seek(MARKER)
        if stream.read(512) != b"USHERB-VM-INSTALLED-1".ljust(512, b"\0"):
            raise AssertionError("Invalid installation marker")
        if pristine:
            compare(stream, BUILD / "empty.img")
            if stream.tell() != SIZE:
                raise AssertionError("Expected the last 4 MiB to hold ext2")
        else:
            stream.seek(DATA)
            with open("ext2.img", "wb") as target:
                shutil.copyfileobj(stream, target)
            subprocess.run(["e2fsck", "-fn", "ext2.img"], check=True)


def check_framebuffer(vm):
    mode = vm.screenshot()[:2]
    if mode == (800, 600):
        raise AssertionError("Expected the VGA text console before fbtest")
    vm.run("fbtest info", "800x600 32bpp BGRX stride=3200")
    # Compare rendered text before and after the switch, not just its size.
    # The cursor blinks on row three, outside the two rows we compare.
    row = mode[0] * (mode[1] // 25) * 3
    vm.run("clear")
    until(vm, "clear VGA console", lambda f: not any(f[row:2*row]), mode)
    vm.run("echo Text-mode", "Text-mode")
    text = until(vm, "initial VGA glyphs", lambda f: any(f[row:2*row]), mode)[:2*row]

    vm.process.stdin.write(b"fbtest\n")
    vm.process.stdin.flush()
    vm.expect(b"Framebuffer ready. Press Enter to return.\r\n", timeout=30)
    check_pixels(vm, "SVGA edges, bars and ramps", [
        (0, 0, 0xa8b2c2), (799, 599, 0xa8b2c2), (5, 5, 0x101824),
        (64, 96, 0xffffff), (160, 96, 0xffff00), (256, 96, 0x00ffff),
        (352, 96, 0x00ff00), (448, 96, 0xff00ff), (544, 96, 0xff0000),
        (640, 96, 0x0000ff), (736, 96, 0x000000), (400, 350, 0x808080),
        (400, 390, 0x800000), (400, 410, 0x008000), (400, 435, 0x000080),
        (368, 520, 0x101010), (432, 520, 0xebebeb),
    ])
    key(vm, "ret")
    vm.expect()
    vm.run("echo fb-status=$?", "fb-status=0")
    vm.run("clear")
    vm.run("echo Text-mode", "Text-mode")
    until(vm, "restored VGA glyphs", lambda f: f[:2*row] == text, mode)


def test():
    check_bundle()
    # Exercise regeneration on a private copy of the builder and bundle.
    template = Path("build/vmware")
    template.mkdir(parents=True)
    for name in ("Usherb.vmx.in", "Usherb.vmdk", "Usherb-flat.vmdk",
                 "Packages.vmdk", "Packages-flat.vmdk"):
        shutil.copyfile(BUNDLE / name, template / name)
    disk = template / "Usherb-flat.vmdk"
    Path("host").mkdir()
    shutil.copyfile(ROOT / "host/vmware.py", "host/vmware.py")
    generate = [sys.executable, "host/vmware.py"]
    subprocess.run(generate, check=True)
    if shutil.which("qemu-img"):
        info = subprocess.check_output(["qemu-img", "info", "--output=json", "-f", "vmdk",
                                        template / "Usherb.vmdk"])
        if json.loads(info)["virtual-size"] != SIZE:
            raise AssertionError("Invalid VMDK capacity")

    packages = template / "Packages-flat.vmdk"
    if shutil.which("qemu-img"):
        info = subprocess.check_output(["qemu-img", "info", "--output=json", "-f", "vmdk",
                                        template / "Packages.vmdk"])
        if json.loads(info)["virtual-size"] != 65 << 20:
            raise AssertionError("Invalid package VMDK")
    pair_disk(template)

    installer(disk, CANCELLED, choice=b"2")
    installer(disk, CANCELLED, confirmation=b"ABORT")

    # A correct label alone must never authorize destroying existing data.
    with disk.open("r+b") as stream:
        stream.seek(SIZE // 2)
        stream.write(b"\x7f")
    modified = digest(disk)
    result = subprocess.run(generate, capture_output=True)
    if not result.returncode or b"Refusing to overwrite" not in result.stderr or digest(disk) != modified:
        raise AssertionError("Template generator failed to protect an existing disk")
    installer(disk, REFUSED)

    with disk.open("r+b") as stream:
        stream.write(b"FOREIGN".ljust(len(LABEL), b"\0"))
        stream.seek(SIZE // 2)
        stream.write(b"\0")
    installer(disk, REFUSED)

    shutil.copyfile(BUNDLE / disk.name, disk)
    installer(disk, COMPLETE)
    check_installed(disk, pristine=True)
    installer(disk, REFUSED)

    for first in (True, False):
        # No CD-ROM attached. Force two separate cold starts from IDE.
        listener = network_args() if first else nullcontext()
        with listener as args, boot(disk, packages, video="vmware", iso=None,
                                    memory="2048M", network=args) as vm:
            banner = vm.expect(timeout=60)
            if BANNER not in banner or "Filesystem unavailable" in banner:
                raise AssertionError("HDD boot or ext2 mount failed")
            if "Graphics: VMware SVGA II" not in banner:
                raise AssertionError("Installed guest did not detect VMware SVGA II")
            if first:
                vm.check_keyboard_and_vga()
            vm.run("readlink /proc/1/exe", "/sbin/runit")
            if first:
                vm.run("echo cold-boot-ok > /tmp/installed")
                check_framebuffer(vm)
                check_network(vm)
                run_yde(vm, capture="vmware-yde")
                vm.run("type -P qtcalc || echo absent", "absent")
                run_qt_packages(vm, install=True)
                check_qt_download(vm)
            else:
                vm.run("net status", "Network offline")
                vm.run("pacman -S qtpaint", "Already installed: qtpaint")
                run_qtplot(vm, capture="vmware-qtplot")
                run_qt_packages(vm, install=False)
            vm.run("cat /tmp/installed", "cold-boot-ok")
    check_installed(disk, pristine=False)
    print("VMware SVGA II, E1000 DHCP, YDE pacman, Qt Calc/Clock/Paint and offline restart passed.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        test()
