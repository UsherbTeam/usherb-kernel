# SPDX-License-Identifier: GPL-2.0-only
"""Build a relocatable VMware Workstation BIOS template. Make supplies install.iso."""
from pathlib import Path


OUTPUT = Path(__file__).resolve().parents[1] / "build" / "vmware"
SECTORS = 327680
SIZE = SECTORS * 512
LABEL = b"USHERB-VM-TARGET-1"
PKG_SECTORS = 65 * 2048
PKG_LABEL = b"USHERB-PKG-2".ljust(16, b"\0")
# A sector outside the 64 MiB package store holds the optional bridge key.
PAIR_OFFSET = (1 + 64 * 2048) * 512
PAIR_LABEL = b"USHERB-PAIR-1".ljust(16, b"\0")

# Ship an input template, never a VMX with a relative CD-ROM image.
# The host scripts resolve the ISO after extraction. The guest still
# starts the SVGA II at 800x600, within the larger display limits.
VMX = b'''.encoding = "UTF-8"
config.version = "8"
virtualHW.version = "17"
displayName = "Usherb"
guestOS = "other-64"
firmware = "bios"
numvcpus = "1"
memsize = "2048"
ethernet0.present = "TRUE"
ethernet0.startConnected = "TRUE"
ethernet0.connectionType = "nat"
ethernet0.virtualDev = "e1000"
ethernet0.addressType = "generated"
svga.present = "TRUE"
svga.autodetect = "FALSE"
svga.maxWidth = "2560"
svga.maxHeight = "1440"
svga.vramSize = "33554432"
mks.enable3d = "FALSE"
usb.present = "FALSE"
ehci.present = "FALSE"
usb_xhci.present = "FALSE"
floppy0.present = "FALSE"
ide0:0.present = "TRUE"
ide0:0.fileName = "Usherb.vmdk"
ide0:0.deviceType = "disk"
ide0:1.present = "TRUE"
ide0:1.fileName = "Packages.vmdk"
ide0:1.deviceType = "disk"
ide1:0.present = "TRUE"
ide1:0.fileName = "@INSTALL_ISO@"
ide1:0.deviceType = "cdrom-image"
ide1:0.startConnected = "TRUE"
bios.bootOrder = "cdrom,hdd"
'''

DESCRIPTOR = f'''# Disk DescriptorFile
version=1
encoding="UTF-8"
CID=55534842
parentCID=ffffffff
createType="monolithicFlat"

# Extent description
RW {SECTORS} FLAT "Usherb-flat.vmdk" 0

# The Disk Data Base
#DDB
ddb.adapterType = "ide"
ddb.geometry.cylinders = "640"
ddb.geometry.heads = "16"
ddb.geometry.sectors = "32"
ddb.virtualHWVersion = "17"
'''.encode("ascii")


PKG_DESCRIPTOR = (DESCRIPTOR.replace(b"Usherb-flat", b"Packages-flat")
                  .replace(b"CID=55534842", b"CID=55504b47")
                  .replace(b"RW 327680 ", b"RW 133120 ")
                  .replace(b'cylinders = "640"', b'cylinders = "260"'))


def matches(path, prefix, size):
    if path.is_symlink() or not path.is_file() or path.stat().st_size != size:
        return False
    with path.open("rb") as stream:
        if stream.read(len(prefix)) != prefix:
            return False
        while True:
            start = stream.tell()
            block = stream.read(1024 * 1024)
            if not block:
                break
            if prefix == PKG_LABEL and start <= PAIR_OFFSET < start + len(block):
                pos = PAIR_OFFSET - start
                if block[pos:pos + len(PAIR_LABEL)] != PAIR_LABEL:
                    return False
                block = block[:pos] + block[pos + len(PAIR_LABEL):]
            if block.count(0) != len(block):
                return False
        return stream.tell() == size


def main():
    if OUTPUT.is_symlink():
        raise SystemExit(f"Refusing a symlinked VM directory: {OUTPUT}")
    OUTPUT.mkdir(parents=True, exist_ok=True)
    if any(p.name.lower().endswith((".vmx", ".lck", ".vmss")) or
           p.name == "Usherb.iso-path" for p in OUTPUT.iterdir()):
        raise SystemExit("Refusing to overwrite a prepared VM. Move it out of build/vmware first.")
    # Check every existing file before creating any. A second make may
    # reuse a pristine template, but never reset a used virtual disk.
    missing = []
    for name, prefix, size in (("Usherb-flat.vmdk", LABEL, SIZE),
                               ("Usherb.vmdk", DESCRIPTOR, len(DESCRIPTOR)),
                               ("Packages-flat.vmdk", PKG_LABEL, PKG_SECTORS * 512),
                               ("Packages.vmdk", PKG_DESCRIPTOR, len(PKG_DESCRIPTOR)),
                               ("Usherb.vmx.in", VMX, len(VMX))):
        path = OUTPUT / name
        if not path.exists() and not path.is_symlink():
            missing.append((path, prefix, size))
        elif not matches(path, prefix, size):
            raise SystemExit(f"Refusing to overwrite {path}. Keep your VM in a separate directory.")

    for path, prefix, size in missing:
        with path.open("xb") as stream:
            stream.write(prefix)
            if prefix == PKG_LABEL:
                stream.seek(PAIR_OFFSET)
                stream.write(PAIR_LABEL)
            stream.truncate(size)


if __name__ == "__main__":
    main()
