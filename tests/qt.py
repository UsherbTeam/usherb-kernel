# SPDX-License-Identifier: GPL-2.0-only
"""Run the dynamically linked Qt graph application entirely in the VM."""
import os
from pathlib import Path
import subprocess
import tempfile
import time

from boot import boot, ROOT


def pixel(frame, x, y):
    i = 3 * (y * 800 + x)
    return int.from_bytes(frame[i:i + 3], "big")


def until(vm, label, check, mode=(800, 600)):
    # Serial readiness can precede both the SVGA refresh and VGA restoration.
    deadline = time.monotonic() + 10
    while True:
        w, h, frame = vm.screenshot()
        if (w, h) == mode and check(frame):
            return frame
        if time.monotonic() >= deadline:
            raise AssertionError(f"Display did not show {label} at {mode}, last size {w}x{h}")
        time.sleep(.06)


def check_pixels(vm, label, samples):
    last = ""

    def match(frame):
        nonlocal last
        for x, y, color in samples:
            actual = pixel(frame, x, y)
            if actual != color:
                last = f" ({x},{y}) got {actual:06x}, expected {color:06x}"
                return False
        return True

    try:
        until(vm, label, match)
    except AssertionError as error:
        raise AssertionError(f"{error}{last}") from error


def save_frame(vm, name):
    target = ROOT / "build" / name
    try:
        vm.qmp("screendump", filename=str(target.with_suffix(".png")), format="png")
    except RuntimeError:
        target.with_suffix(".ppm").write_bytes(Path("screen.ppm").read_bytes())


def check_plot(vm):
    out = vm.expect(b"Qt Plot ready. Press Enter to return.\r\n", timeout=60)
    if "Qt 5." not in out or "3 cycles" not in out or "exited unexpectedly" in out:
        raise AssertionError(out)
    # First toplevel starts at (72, 84). Check both keys and both curves.
    points = [(8, 8, 0x0f182a), (52, 24, 0xffa453), (91, 24, 0x3cdec3),
              (328, 90, 0xffa453), (328, 216, 0x3cdec3), (376, 90, 0x3cdec3)]
    check_pixels(vm, "Qt plot", [(72+x, 84+y, rgb) for x, y, rgb in points])


def run_qtplot(vm, capture="qtplot"):
    old_mode = vm.screenshot()[:2]
    vm.process.stdin.write(b"wlrun qtplot 3\n")
    vm.process.stdin.flush()
    check_plot(vm)
    save_frame(vm, capture)
    vm.process.stdin.write(b"\n")
    vm.process.stdin.flush()
    vm.expect()
    vm.run("echo qt-status=$?", "qt-status=0")
    until(vm, "text console after Qt", any, old_mode)
    print("Qt 5 event loop, sin/cos curves, xdg-shell presentation and exit passed.")


if __name__ == "__main__":
    deps = subprocess.check_output(["readelf", "-d", ROOT / "build/qtplot"], text=True)
    for soname in ("libQt5Core.so.5", "libQt5Gui.so.5", "libwayland-client.so.0"):
        if f"[{soname}]" not in deps:
            raise AssertionError(f"Qt application missing {soname}")
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        with boot(None) as vm:
            vm.expect(timeout=45)
            run_qtplot(vm)
