# SPDX-License-Identifier: GPL-2.0-only
"""Build a relocatable VMware Workstation BIOS template. Make supplies install.iso."""
from pathlib import Path


OUTPUT = Path(__file__).resolve().parents[1] / "build" / "vmware"
SECTORS = 327680
SIZE = SECTORS * 512
LABEL = b"USHERB-VM-TARGET-1"

# Limit the display to the guest's fixed mode. The driver checks the PCI
# ID (15ad:0405) and sets 32 bpp on the adapter. Leave USB controllers
# off so input uses the BIOS keyboard and relative PS/2 mouse.
VMX = b'''.encoding = "UTF-8"
config.version = "8"
virtualHW.version = "17"
displayName = "Usherb"
guestOS = "other-64"
firmware = "bios"
numvcpus = "1"
memsize = "2048"
ethernet0.present = "FALSE"
svga.present = "TRUE"
svga.autodetect = "FALSE"
svga.maxWidth = "800"
svga.maxHeight = "600"
svga.vramSize = "16777216"
mks.enable3d = "FALSE"
usb.present = "FALSE"
ehci.present = "FALSE"
usb_xhci.present = "FALSE"
floppy0.present = "FALSE"
ide0:0.present = "TRUE"
ide0:0.fileName = "Usherb.vmdk"
ide0:0.deviceType = "disk"
ide1:0.present = "TRUE"
ide1:0.fileName = "install.iso"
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


def matches(path, prefix, size):
    if path.is_symlink() or not path.is_file() or path.stat().st_size != size:
        return False
    with path.open("rb") as stream:
        if stream.read(len(prefix)) != prefix:
            return False
        while block := stream.read(1024 * 1024):
            if block.count(0) != len(block):
                return False
        return stream.tell() == size


def main():
    if OUTPUT.is_symlink():
        raise SystemExit(f"Refusing a symlinked VM directory: {OUTPUT}")
    OUTPUT.mkdir(parents=True, exist_ok=True)
    # Check every existing file before creating any. A second make may
    # reuse a pristine template, but never reset a used virtual disk.
    missing = []
    for name, prefix, size in (("Usherb-flat.vmdk", LABEL, SIZE),
                               ("Usherb.vmdk", DESCRIPTOR, len(DESCRIPTOR)),
                               ("Usherb.vmx", VMX, len(VMX))):
        path = OUTPUT / name
        if not path.exists() and not path.is_symlink():
            missing.append((path, prefix, size))
        elif not matches(path, prefix, size):
            raise SystemExit(f"Refusing to overwrite {path}. Keep your VM in a separate directory.")

    for path, prefix, size in missing:
        with path.open("xb") as stream:
            stream.write(prefix)
            stream.truncate(size)


if __name__ == "__main__":
    main()
