# SPDX-License-Identifier: GPL-2.0-only
"""Run the dynamically linked Qt graph application entirely in the VM."""
import os
from pathlib import Path
import subprocess
import tempfile

from boot import boot, ROOT


def pixel(frame, x, y):
    i = 3 * ((84 + y) * 800 + 72 + x)
    return int.from_bytes(frame[i:i + 3], "big")


deps = subprocess.check_output(["readelf", "-d", ROOT / "build/qtplot"], text=True)
for soname in ("libQt5Core.so.5", "libQt5Gui.so.5", "libwayland-client.so.0"):
    if f"[{soname}]" not in deps:
        raise AssertionError(f"Qt application missing {soname}")
with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    with boot(None) as vm:
        vm.expect(timeout=45)
        old_mode = vm.screenshot()[:2]
        vm.process.stdin.write(b"wlrun qtplot 3\n")
        vm.process.stdin.flush()
        out = vm.expect(b"Qt Plot ready. Press Enter to return.\r\n", timeout=60)
        if "Qt 5." not in out or "3 cycles" not in out:
            raise AssertionError(out)
        w, h, frame = vm.screenshot()
        if (w, h) != (800, 600):
            raise AssertionError((w, h))
        for x, y, color in [(8, 8, 0x0f182a), (52, 24, 0xffa453), (91, 24, 0x3cdec3),
                            (328, 90, 0xffa453), (328, 216, 0x3cdec3),
                            (376, 90, 0x3cdec3)]:
            if pixel(frame, x, y) != color:
                raise AssertionError(f"Qt pixel ({x},{y}) got {pixel(frame,x,y):06x}, expected {color:06x}")
        try:
            vm.qmp("screendump", filename=str(ROOT / "build/qtplot.png"), format="png")
        except RuntimeError:
            (ROOT / "build/qtplot.ppm").write_bytes(Path("screen.ppm").read_bytes())
        vm.process.stdin.write(b"\n")
        vm.process.stdin.flush()
        vm.expect()
        vm.run("echo qt-status=$?", "qt-status=0")
        if vm.screenshot()[:2] != old_mode:
            raise AssertionError("Qt did not restore the console")
        print("Qt 5 event loop, sin/cos curves, xdg-shell presentation and exit passed.")
