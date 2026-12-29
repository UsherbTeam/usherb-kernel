# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the Native BIOS CD with a disposable copy of the marked IDE target."""
import hashlib
import os
from pathlib import Path
import shutil
import tempfile

from accounts import enroll, password, send, start
from boot import ROOT, boot

BUILD = ROOT / "build"
DIRECT = BUILD / "native"
SETUP = BUILD / "native-setup"
RAW = SETUP / "Usherb-flat.vmdk"
ISO = SETUP / "install.iso"
SIZE = 160 << 20
TARGET = b"USHERB-NATIVE-TARGET-1".ljust(512, b"\0")
CANCEL = b"Cancelled. No changes made.\r\n"
REFUSE = b"Disk refused. No changes made.\r\n"
DONE = b"Installation complete.\r\n"
ERROR = b"Installation failed. Disk may be incomplete.\r\n"


def digest(path):
    if path.is_symlink() or not path.is_file():
        raise AssertionError(f"Expected a regular file: {path}")
    sha = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(1024 * 1024):
            sha.update(block)
    return sha.digest()


def config(name):
    result = {}
    for line in (SETUP / name).read_text(encoding="utf-8").splitlines():
        key, value = line.split("=", 1)
        key = key.strip()
        assert key not in result, key
        result[key] = value.strip().strip('"')
    return result


def check_bundle():
    assert digest(ISO) == digest(BUILD / "install.iso")
    assert RAW.stat().st_size == SIZE
    with RAW.open("rb") as stream:
        assert stream.read(512) == TARGET
        while block := stream.read(1024 * 1024):
            assert block.count(0) == len(block)
    for name in ("Usherb", "Packages", "Home"):
        assert not (SETUP / f"{name}-flat.vmdk").samefile(DIRECT / f"{name}-flat.vmdk")
    assert (SETUP / "Usherb.vmx").read_bytes() == (DIRECT / "Usherb.vmx").read_bytes()
    assert not (DIRECT / "install.iso").exists() and not (DIRECT / "Install.vmx").exists()
    assert (SETUP / "INSTALL.txt").is_file()
    memory = (SETUP / "RAM").read_text().strip()
    for name, disks, order in (
            ("Install.vmx", ("Usherb",), "cdrom,hdd"),
            ("Usherb.vmx", ("Usherb", "Packages", "Home", "Desktop"), "hdd")):
        settings = config(name)
        assert settings["bios.bootOrder"] == order and settings["firmware"] == "bios"
        assert settings["memsize"] == memory
        for feature in ("copy", "paste", "dnd", "hgfs"):
            assert settings["isolation.tools." + feature + ".disable"] == "TRUE"
        assert settings["sharedFolder.maxNum"] == "0"
        assert not any(key.startswith("sharedFolder") and key.endswith(".hostPath") for key in settings)
        for device in ("vmci0", "usb", "ehci", "usb_xhci", "serial0", "serial1", "parallel0"):
            assert settings[device + ".present"] == "FALSE"
        if name == "Usherb.vmx":
            assert settings["mks.enable3d"] == "TRUE"
            assert int(settings["svga.vramSize"]) >= 128 << 20
            assert settings["ethernet0.virtualDev"].lower() == "e1000"
            assert settings["ethernet0.connectionType"].lower() == "nat"
            assert settings["ethernet0.startConnected"] == "TRUE"
            assert (SETUP / "docs/proton-pe64.md").read_bytes() == (DIRECT / "docs/proton-pe64.md").read_bytes()
        # Workstation gets the absolute optical path from its own file picker.
        # Neither VMX has a stale path, a physical CD, or an extra target.
        files = {k: v for k, v in settings.items() if k.endswith(".fileName")}
        assert files == {f"ide{i//2}:{i%2}.fileName": f"{disk}.vmdk"
                         for i, disk in enumerate(disks)}
        for i, disk in enumerate(disks):
            prefix = f"ide{i//2}:{i%2}"
            assert settings[prefix + ".present"] == "TRUE"
            assert settings[prefix + ".deviceType"] == "disk"
            desc = (SETUP / (disk + ".vmdk")).read_text(encoding="ascii")
            extent = SETUP / (disk + "-flat.vmdk")
            assert not extent.is_symlink() and extent.is_file()
            assert f'RW {extent.stat().st_size // 512} FLAT "{extent.name}" 0' in desc.splitlines()
    return memory + "M"


def install(target, memory, result, confirmation=b"INSTALL", *, credentials=None):
    # The only writable block device must be a local, single-link test file.
    assert target == Path.cwd() / "scratch.raw" and target.stat().st_nlink == 1
    before = digest(target)
    with boot(target, video="vmware", iso=ISO, memory=memory, prefer_kvm=True) as vm:
        banner = vm.expect(b"Select [1/2]: ", timeout=90)
        assert "Native setup" in banner
        send(vm, b"1")
        vm.expect(b"Type INSTALL to continue: ")
        send(vm, confirmation)
        if credentials:
            enroll(vm, credentials)
            # Even after both hidden password pairs no sector may have
            # been written until the final confirmation.
            for device in vm.qmp("query-blockstats"):
                stats = device["stats"]
                assert stats["wr_operations"] == 0 and stats["wr_bytes"] == 0, stats
            send(vm, b"INSTALL" if result == DONE else b"CANCEL")
        output = vm.expect((CANCEL, REFUSE, DONE, ERROR), timeout=300)
        assert output.endswith(result.decode("ascii").replace("\r", "")), output[-320:]
        if result != DONE:
            for device in vm.qmp("query-blockstats"):
                stats = device["stats"]
                assert stats["wr_operations"] == 0 and stats["wr_bytes"] == 0, stats
    if result != DONE:
        assert digest(target) == before


def exercise(memory):
    target = Path.cwd() / "scratch.raw"
    with target.open("xb") as scratch, RAW.open("rb") as pristine:
        shutil.copyfileobj(pristine, scratch)
    install(target, memory, CANCEL, b"install")
    # Refuse wrong marker, then one nonzero byte at the very end.
    with target.open("r+b") as scratch:
        scratch.write(bytes(512))
    install(target, memory, REFUSE)
    with target.open("r+b") as scratch:
        scratch.write(TARGET)
        scratch.seek(SIZE - 1)
        scratch.write(b"X")
    install(target, memory, REFUSE)
    with target.open("r+b") as scratch:
        scratch.seek(SIZE - 1)
        scratch.write(b"\0")
    creds = password(), password()
    install(target, memory, CANCEL, credentials=creds)
    install(target, memory, DONE, credentials=creds)
    # Only the last 4 MiB (enrolled ext2) may differ from the ready VM.
    with target.open("rb") as installed, (DIRECT / "Usherb-flat.vmdk").open("rb") as direct:
        for i in range(156):
            if installed.read(1 << 20) != direct.read(1 << 20):
                raise AssertionError(f"Boot volume mismatch at MiB {i}")
        ext = installed.read()
        assert len(ext) == 4 << 20 and b"!Usherb-Setup-v1!" not in ext
        assert ext.count(b"$2b$10$") == 2 and not any(p in ext for p in creds)
    install(target, memory, REFUSE)

    # Boot with no CD and the same three auxiliary volumes as Usherb.vmx.
    # QEMU writes only to temporary snapshots for all distributed volumes.
    args = ["-nic", "none"]
    for i, name in enumerate(("Packages", "Home", "Desktop"), 1):
        path = SETUP / (name + "-flat.vmdk")
        args += ["-drive", f"file={path},format=raw,if=ide,index={i},snapshot=on"]
    with boot(target, video="vmware", iso=None, network=args, memory=memory) as vm:
        banner = start(vm, creds, first=False, negative=True)
        assert "Home disk mounted" in banner and "Native desktop disk mounted." in banner
        vm.run("id -u", "0")
        vm.run("grep -q '^tester:x:1000:1000:' /etc/passwd && echo enrolled", "enrolled")
        send(vm, b"halt")
        vm.expect(b"Usherb halted.\r\n", timeout=40)


def main():
    memory = check_bundle()
    original = digest(RAW)
    previous = Path.cwd()
    try:
        with tempfile.TemporaryDirectory() as work:
            os.chdir(work)
            try:
                exercise(memory)
            finally:
                os.chdir(previous)
    finally:
        assert digest(RAW) == original
    (BUILD / "native-install-ok").touch()
    print("Native BIOS install, registration before writes, no-write refusals and disk login passed")


if __name__ == "__main__":
    main()
