# SPDX-License-Identifier: GPL-2.0-only
"""An actual QApplication and QPushButton in the kernel, with no network or helper."""
import os
from pathlib import Path
import tempfile
import shutil
from boot import boot, ROOT
from qt import check_pixels, save_frame, until
from yde import key, READY


def run_counter(vm):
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


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        disk = Path("test.img")
        shutil.copyfile(ROOT / "build/vmware/Packages-flat.vmdk", disk)
        with boot(None, disk) as vm:
            vm.expect(timeout=60)
            run_counter(vm)

            def qhd(vm, label, points):
                def ok(frame):
                    for x,y,color in points:
                        pos = 3*(2560*y + x)
                        if int.from_bytes(frame[pos:pos+3], "big") != color:
                            return False
                    return True
                until(vm, label, ok, (2560,1440))

            vm.process.stdin.write(b"yde 2560x1440\n")
            vm.process.stdin.flush()
            vm.expect(READY, timeout=60)
            qhd(vm, "QHD cursor", [(1281,722,0xffffff)])
            key(vm,"f1")
            for _ in range(3):
                key(vm,"up")
            key(vm,"ret")
            qhd(vm, "QHD Qt menu", [(1159,612,0x7c9cff)])
            save_frame(vm, "yde-1440p")
            key(vm,"ret")
            vm.expect(b"Qt 6 Counter ready.\r\n", timeout=50)
            key(vm,"esc")
            qhd(vm, "QHD restored", [(1281,722,0xffffff)])
            vm.process.stdin.write(b"\n")
            vm.process.stdin.flush()
            vm.expect(timeout=45)
            vm.run("echo qhd=$?", "qhd=0")
            print("2560x1440 YDE cursor, Qt 6 menu, mode switch and return passed.")
