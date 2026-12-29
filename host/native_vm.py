# SPDX-License-Identifier: GPL-2.0-only
"""Create only new VMware disks. All runtime components live inside the VM."""
from pathlib import Path
import shutil
import sys
import vmware as vm

BUILD = Path(__file__).resolve().parents[1] / "build"
DEST = BUILD / "native"
SETUP = BUILD / "native-setup"
TARGET = b"USHERB-NATIVE-TARGET-1"
MIB = 1024 * 1024
DEFAULT_RAM = 8192


def descriptor(name, cid):
    path = DEST / (name + "-flat.vmdk")
    size = path.stat().st_size
    if not size or size % (512 * 16 * 32):
        raise ValueError(f"{path}: invalid IDE geometry")
    desc = (vm.DESCRIPTOR.decode().replace("55534842", cid)
            .replace("RW 327680 ", f"RW {size // 512} ")
            .replace('cylinders = "640"', f'cylinders = "{size // 262144}"')
            .replace("Usherb-flat", name + "-flat"))
    # Legacy IDE geometry is only a BIOS hint. The flat extent and LBA
    # capacity above still describe every sector of a larger data disk.
    if size // 262144 > 16383:
        desc = (desc.replace(f'cylinders = "{size // 262144}"', 'cylinders = "16383"')
                .replace('sectors = "32"', 'sectors = "63"'))
    (DEST / (name + ".vmdk")).write_text(desc, encoding="ascii")


def build_setup():
    """Package a second, independent download. Never reset an existing VM."""
    from home_disk import write_image

    iso = BUILD / "install.iso"
    system = BUILD / "usherb.iso"
    # boot.S relocates the second GRUB module into a 128 MiB window.
    # An oversized boot ISO can fit on the raw disk yet fail in the installer.
    size = system.stat().st_size
    if not 17 * 2048 <= size <= 128 * MIB or size % 2048:
        raise ValueError("Native BIOS system image exceeds the GRUB module limits")
    if not iso.is_file() or iso.is_symlink() or iso.stat().st_size <= size:
        raise ValueError("Missing or incomplete native installation CD")
    if b"!Usherb-Setup-v1!\n" not in (BUILD / "empty.img").read_bytes():
        raise ValueError("Missing first-start account marker in Native ext2 source")

    SETUP.mkdir()
    with (SETUP / "Usherb-flat.vmdk").open("xb") as disk:
        disk.write(TARGET)
        disk.truncate(vm.SIZE)
    shutil.copyfile(iso, SETUP / "install.iso")

    # Workstation may reject a relative CD image path. Attach no optical
    # device until the user selects this archive's install.iso in Settings.
    # With just the unbootable target present, no other HDD or PXE fallback
    # can be selected by the firmware. The installed VM has no optical drive.
    config = (DEST / "Usherb.vmx").read_text(encoding="utf-8")
    setup = config.split('ethernet0.present =', 1)[0].replace(
        'displayName = "Usherb Native"', 'displayName = "Usherb Native BIOS Setup"')
    setup += '''annotation = "Before powering on, add CD/DVD in Settings and browse to install.iso. See INSTALL.txt."
ethernet0.present = "FALSE"
usb.present = "FALSE"
ehci.present = "FALSE"
usb_xhci.present = "FALSE"
floppy0.present = "FALSE"
ide0:0.present = "TRUE"
ide0:0.fileName = "Usherb.vmdk"
ide0:0.deviceType = "disk"
bios.bootOrder = "cdrom,hdd"
'''
    (SETUP / "Install.vmx").write_text(setup, encoding="utf-8")
    (SETUP / "INSTALL.txt").write_text(
        "Установка Usherb Native в VMware Workstation\n\n"
        "1. Распакуйте этот архив в новую папку. Сохраните все файлы вместе.\n"
        "2. Откройте Install.vmx. До включения выберите VM > Settings > Add > CD/DVD.\n"
        "   Выберите Use ISO image file > Browse и укажите install.iso из этой папки.\n"
        "   Включите Connect at power on. Не добавляйте другие диски.\n"
        "3. Запустите Install.vmx, введите 1, затем INSTALL. Укажите имя пользователя,\n"
        "   его пароль и отдельный пароль root. Ввод паролей скрыт. Для записи введите\n"
        "   INSTALL второй раз. Дождитесь Installation complete.\n"
        "4. Полностью выключите виртуальную машину через Power Off.\n"
        "5. Откройте Usherb.vmx в этой же папке. Этот вариант загружается с диска.\n"
        "   Войдите под созданным именем или как root. Запустите рабочий стол командой ushell2.\n"
        "В дальнейшем запускайте только Usherb.vmx. Не открывайте обе машины одновременно.\n"
        "Если установка прервалась, распакуйте архив заново в другую пустую папку.\n",
        encoding="utf-8-sig")

    # Make independent writable volumes. Only the guest read-only Desktop
    # extent shares storage on the CI runner. Each ZIP contains its own bytes.
    write_image(SETUP / "Home-flat.vmdk")
    with (SETUP / "Packages-flat.vmdk").open("xb") as disk:
        disk.write(vm.PKG_LABEL)
        disk.truncate(vm.PKG_SECTORS * 512)
    (SETUP / "Desktop-flat.vmdk").hardlink_to(DEST / "Desktop-flat.vmdk")
    for path in DEST.iterdir():
        if path.is_file() and not path.name.endswith("-flat.vmdk"):
            shutil.copyfile(path, SETUP / path.name)


def write_system(target, image, data_image):
    """Assemble a new installed disk from a boot ISO and its ext2 image."""
    with target.open("xb") as disk:
        with image.open("rb") as boot:
            shutil.copyfileobj(boot, disk)
        marker = vm.SIZE - 4 * MIB - 512
        if disk.tell() > marker:
            raise ValueError("Boot image too large")
        disk.seek(marker)
        disk.write(b"USHERB-VM-INSTALLED-1".ljust(512, b"\0"))
        with data_image.open("rb") as data:
            shutil.copyfileobj(data, disk)
        if disk.tell() != vm.SIZE:
            raise ValueError("Invalid system disk length")


def build(memory=DEFAULT_RAM):
    # All presets fit the kernel's physical limit, including the PCI hole.
    if memory not in (3072, 4096, 6144, DEFAULT_RAM, 12288, 16384):
        raise ValueError(memory)
    installer = BUILD / "install.iso"
    if installer.exists() and (SETUP.exists() or SETUP.is_symlink()):
        raise FileExistsError(f"Refusing to overwrite {SETUP}")
    DEST.mkdir()
    write_system(DEST / "Usherb-flat.vmdk", BUILD / "usherb.iso", BUILD / "empty.img")
    descriptor("Usherb", "55534842")
    with (DEST / "Packages-flat.vmdk").open("xb") as disk:
        disk.write(vm.PKG_LABEL)
        disk.truncate(vm.PKG_SECTORS * 512)
    descriptor("Packages", "55504b47")
    settings = vm.VMX.decode().split("ide1:0.present")[0]
    settings = (settings.replace('memsize = "2048"', f'memsize = "{memory}"')
                .replace('mks.enable3d = "FALSE"', 'mks.enable3d = "TRUE"')
                .replace('svga.vramSize = "33554432"', 'svga.vramSize = "134217728"')
                .replace('displayName = "Usherb"', 'displayName = "Usherb Native"'))
    # Keep these before ethernet0 so Install.vmx inherits them too. Neither
    # guest needs a host clipboard, HGFS, VMCI or a serial log of the seat.
    settings = settings.replace('ethernet0.present =', '''isolation.tools.copy.disable = "TRUE"
isolation.tools.paste.disable = "TRUE"
isolation.tools.dnd.disable = "TRUE"
isolation.tools.hgfs.disable = "TRUE"
sharedFolder.maxNum = "0"
vmci0.present = "FALSE"
serial0.present = "FALSE"
serial1.present = "FALSE"
parallel0.present = "FALSE"
ethernet0.present =''', 1)
    settings += 'bios.bootOrder = "hdd"\n'
    for port, name, cid in [(0, "Home", "5553484d"), (1, "Desktop", "55534454")]:
        image = BUILD / (name.lower() + ".img")
        image.rename(DEST / (name + "-flat.vmdk"))
        descriptor(name, cid)
        settings += (f'ide1:{port}.present = "TRUE"\n'
                     f'ide1:{port}.fileName = "{name}.vmdk"\n'
                     f'ide1:{port}.deviceType = "disk"\n')
    (DEST / "Usherb.vmx").write_text(settings, encoding="utf-8")
    (DEST / "RAM").write_text(str(memory))
    for file in ("LICENSE", "VERSION", "NATIVE.md", "SVGA3D.md", "fb3d.h", "examples/YDE-FONTS.txt", "SHA256-LICENSE.txt"):
        if Path(file).is_file():
            shutil.copyfile(file, DEST / Path(file).name)
    (DEST / "docs").mkdir(exist_ok=True)
    for guide in ("proton-pe64.md", "steam-linux-runtime4.md"):
        shutil.copyfile("docs/" + guide, DEST / "docs" / guide)
    shutil.copyfile("mesa/README.md", DEST / "docs/mesa-svga.md")
    shutil.copyfile(BUILD / "native-versions", DEST / "native-versions.txt")
    if installer.exists():
        build_setup()
        shutil.copytree(DEST / "docs", SETUP / "docs")


if __name__ == "__main__":
    build(int(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_RAM)
