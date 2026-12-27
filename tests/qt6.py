# SPDX-License-Identifier: GPL-2.0-only
"""An actual QApplication and QPushButton in the kernel, with no network or helper."""
import os
from pathlib import Path
import tempfile
import shutil
from boot import boot, ROOT
from qt import check_pixels, save_frame
from yde import key

with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    disk = Path("test.img")
    shutil.copyfile(ROOT / "build/vmware/Packages-flat.vmdk", disk)
    with boot(None, disk) as vm:
        vm.expect(timeout=60)
        vm.run("pacman -S qt6pad", "Installed: qt6pad")
        vm.process.stdin.write(b"wlrun qt6pad\n")
        vm.process.stdin.flush()
        out = vm.expect(b"Qt 6 Counter ready.\r\n", timeout=35)
        assert "Usherb Qt Widgets 6." in out and "QPA minimal" in out
        check_pixels(vm, "plus", [(72+470, 84+297, 0x55e6bd), (72+280, 84+297, 0x314263)])
        before = vm.screenshot()[2]
        key(vm, "ret")
        key(vm, "left")
        check_pixels(vm, "zero", [(72+470, 84+297, 0x314263), (72+280, 84+297, 0x55e6bd)])
        after = vm.screenshot()[2]
        assert before[140*2400:300*2400] != after[140*2400:300*2400], "LCD unchanged"
        save_frame(vm, "qt6pad")
        key(vm, "esc")
        vm.expect(timeout=30)
        vm.run("echo qt6=$?", "qt6=0")
        print("Native Qt 6 Widgets counter and input passed.")
