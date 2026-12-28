# SPDX-License-Identifier: GPL-2.0-only
"""Launch Ubuntu xclock through the YDE menu and observe the actual X surface."""
import os
import select
import time
from qt import save_frame
from windows import pixel, controls, crop
from yde import READY, key


def launch(vm, slot):
    vm.process.stdin.write(b"ushell2 1280x720\n")
    vm.process.stdin.flush()
    vm.expect(READY, timeout=60)
    data = bytearray()

    def wait(label, condition, seconds=25):
        limit = time.monotonic() + seconds
        while time.monotonic() < limit:
            while select.select([vm.process.stdout], [], [], 0)[0]:
                part = os.read(vm.process.stdout.fileno(), 8192)
                if not part:
                    raise RuntimeError("VM stopped in X11")
                data.extend(part)
                if len(data) > 1024 * 1024:
                    raise AssertionError("Excessive X11 diagnostics")
            if b"CPU fault" in data or b"User fault" in data or (
                    b"native exit /usr/bin/xclock" in data and label != "normal close"):
                break
            w, h, frame = vm.screenshot()
            if (w, h) == (1280, 720) and condition(frame):
                return frame
            time.sleep(.25)
        save_frame(vm, "native-xclock-failed")
        raise AssertionError(f"X11 {label}: {data[-2000:]!r}")

    base = wait("desktop", lambda f: pixel(f, 395, 180) == 0x66e4d4)
    key(vm, "f3")
    for row in range(slot + 1):
        if row:
            key(vm, "down")
        wait("F3 selection", lambda f: pixel(f, 519, 245 + row*44) == 0x7c9cff)
    key(vm, "ret")
    return data, base, wait


def run_xclock(vm):
    data, base, wait = launch(vm, 5)
    wall = crop(base, 4, 80, 16, 512)

    def shown(f):
        if b"X11 mapped window" not in data or not controls(f, (240, 96), True):
            return False
        client = crop(f, 240, 96, 800, 600)
        return (client.count(b"\x10\x22\x35") > 160000 and
                480000 - client.count(b"\x10\x22\x35") > 500 and
                crop(f, 4, 80, 16, 512) == wall)

    wait("Ubuntu clock pixels", shown, 130)
    save_frame(vm, "native-xclock")
    key(vm, "f4", "alt")
    wait("normal close", lambda f: b"native exit /usr/bin/xclock status=0" in data
         and not controls(f, (240, 96), True), 40)
    print("X11 application window and close OK", flush=True)
