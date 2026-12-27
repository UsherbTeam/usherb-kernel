# SPDX-License-Identifier: GPL-2.0-only
"""Drive Nikita's ushell with PS/2, inspect guest pixels and launch two children."""
import os
from pathlib import Path
import re
import tempfile
import time

from boot import boot, ROOT


def pixel(frame, x, y):
    pos = 3 * (800 * y + x)
    return int.from_bytes(frame[pos:pos+3], "big")


def key(vm, code):
    vm.qmp("send-key", keys=[{"type": "qcode", "data": code}], **{"hold-time": 30})
    time.sleep(.09)


def until(vm, label, check):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        w, h, frame = vm.screenshot()
        if (w, h) == (800, 600) and check(frame):
            return
        time.sleep(.06)
    raise AssertionError(f"ushell did not show {label}")


def menu(vm, selection):
    key(vm, "f1")
    for _ in range(selection):
        key(vm, "down")
    until(vm, f"menu item {selection}", lambda f: pixel(f, 276, 188+44*selection) == 0x7c9cff)
    key(vm, "ret")


def glyph(text):
    # Compare every pixel of the actual regular Inter glyphs in the archive.
    font = (ROOT / "examples/ushell_font.h").read_text()
    bits = bytes(map(int, re.search(r"regular_bits\[\] = \{([^}]*)\}", font)[1].rstrip(",").split(",")))
    table = re.search(r"regular_glyphs\[\] = (.*);", font)[1]
    expected = []
    x = 108
    for ch in text:
        entry = re.search(r"\{%d,(\d+),(\d+),(\d+)\}" % ord(ch), table)
        adv, width, offset = map(int, entry.groups())
        for y in range(20):
            for col in range(width):
                a = bits[offset + y*width + col]
                color = sum((((0xe8eaf2 >> shift & 255) * a +
                              (0x1b1d27 >> shift & 255) * (255-a)) // 255) << shift
                            for shift in (0, 8, 16))
                expected.append((x + col, y + 148, color))
        x += adv
    return lambda f: all(pixel(f, i, j) == c for i, j, c in expected)


def test(vm):
    vm.expect(timeout=45)
    vm.run("type -P ushell", "/usr/bin/ushell")
    vm.run("type -P ushow", "/usr/bin/ushow")
    old_mode = vm.screenshot()[:2]
    ready = b"ushell ready. Enter in the serial console returns.\r\n"
    vm.process.stdin.write(b"ushell\n")
    vm.process.stdin.flush()
    vm.expect(ready, timeout=30)
    until(vm, "desktop", lambda f: pixel(f, 23, 17) == 0x7c9cff and pixel(f, 401, 302) == 0xffffff)
    menu(vm, 0)
    until(vm, "Notes", lambda f: pixel(f, 109, 150) == 0x7c9cff)
    key(vm, "a")
    key(vm, "f2")
    key(vm, "a")
    until(vm, "Latin and Cyrillic notes", glyph("aф"))
    menu(vm, 1)
    until(vm, "About", lambda f: pixel(f, 688, 228) == 0xff6b81)
    key(vm, "tab")
    until(vm, "focus", lambda f: pixel(f, 488, 118) == 0xff6b81 and pixel(f, 688, 228) == 0x4a4d5e)

    def motion(dx, dy):
        vm.qmp("input-send-event", events=[
            {"type": "rel", "data": {"axis": "x", "value": dx}},
            {"type": "rel", "data": {"axis": "y", "value": dy}}])
        time.sleep(.12)

    def mouse(down):
        vm.qmp("input-send-event", events=[
            {"type": "btn", "data": {"button": "left", "down": down}}])
        time.sleep(.12)

    motion(0, -91)
    motion(0, -91)
    until(vm, "cursor on title", lambda f: pixel(f, 401, 120) == 0xffffff)
    mouse(True)
    motion(50, 30)
    moved = lambda f: pixel(f, 538, 148) == 0xff6b81
    until(vm, "drag", moved)
    mouse(False)
    motion(-50, 30)
    until(vm, "release", lambda f: moved(f) and pixel(f, 401, 180) == 0xffffff)
    try:
        vm.qmp("screendump", filename=str(ROOT / "build/ushell.png"), format="png")
    except RuntimeError:
        (ROOT / "build/ushell.ppm").write_bytes(Path("screen.ppm").read_bytes())

    menu(vm, 2)
    vm.expect(b"xdgtest: two windows. Press Enter to close Day.\r\n", timeout=40)
    key(vm, "ret")
    vm.expect(b"xdgtest: one window. Press Enter to close Night.\r\n", timeout=30)
    key(vm, "ret")
    until(vm, "Wayland return", moved)
    menu(vm, 3)
    vm.expect(b"Qt Plot ready. Press Enter to return.\r\n", timeout=60)
    key(vm, "ret")
    until(vm, "Qt return", moved)
    menu(vm, 4)
    output = vm.expect(timeout=30)
    if "exited unexpectedly" in output or vm.screenshot()[:2] != old_mode:
        raise AssertionError(output)
    vm.run("echo ushell-status=$?", "ushell-status=0")
    vm.process.stdin.write(b"ushow\n")
    vm.process.stdin.flush()
    vm.expect(ready, timeout=30)
    vm.process.stdin.write(b"\n")
    vm.process.stdin.flush()
    vm.expect()
    vm.run("echo serial-status=$?", "serial-status=0")


with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    with boot(None) as vm:
        test(vm)
    with boot(None, video="none") as vm:
        vm.expect(timeout=45)
        vm.run("ushell", "ushell: Framebuffer or input unavailable")
        vm.run("echo status=$?", "status=1")
    print("ushell: PS/2, Inter RU/EN, drag, xdg-shell, Qt, VGA restore and fallback passed.")
