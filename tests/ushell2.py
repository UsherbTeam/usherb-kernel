# SPDX-License-Identifier: GPL-2.0-only
"""Inspect the real uShell 2 framebuffer and send keyboard events via QMP."""
import os
import tempfile
import time

from boot import boot
from qt import check_pixels, save_frame, until
from yde import ACCENT, FOCUSED, READY, exit_yde, key, serial_exit, text_samples


MODE = (1280, 720)
X, Y = 395, 173
RIM, PINK, SAND = 0x66e4d4, 0xffc1cd, 0xffd497
BAR, ACTIVE = 0x17161b, 0x68676e


def pixel(frame, x, y):
    i = 3 * (y * MODE[0] + x)
    return int.from_bytes(frame[i:i+3], "big")


def samples(vm, label, expected):
    def matches(frame):
        return all(pixel(frame, x, y) == color for x, y, color in expected)
    try:
        return until(vm, label, matches, MODE)
    except AssertionError:
        w, h, frame = vm.screenshot()
        save_frame(vm, "ushell2-error")
        if (w, h) == MODE:
            print(label, [(x, y, hex(pixel(frame, x, y)), hex(c))
                          for x, y, c in expected if pixel(frame, x, y) != c][:20])
        raise


def launch(vm, command):
    vm.process.stdin.write(command.encode("ascii") + b"\n")
    vm.process.stdin.flush()
    output = vm.expect(READY, timeout=60)
    assert "wallpaper unavailable" not in output
    return output


def workspace(vm, number):
    vm.qmp("send-key", keys=[{"type": "qcode", "data": k}
                             for k in ("ctrl", "alt", str(number))],
           **{"hold-time": 30})
    time.sleep(.10)


def glass(rgb):
    return sum((((0x100b1e >> n & 255)*157 + (rgb >> n & 255)*98) // 255) << n
               for n in (16, 8, 0))


def run_ushell2(vm, svga=False):
    vm.run("type -P ushell2", "/usr/bin/ushell2")
    old_mode = vm.screenshot()[:2]
    launch(vm, "ushell2")
    shell = [(170, 21, BAR), (13, 5, 0xf3eeeb), (38, 10, ACTIVE),
             (X, Y+96, RIM), (X+489, Y+300, RIM), (X+246, Y+385, RIM)]
    logo = [(X+x, Y+y, SAND) for x, y in ((20, 24), (133, 27), (205, 67),
                                           (296, 25), (337, 40), (467, 46))]
    samples(vm, "panel, window and USHERB wordmark", shell + logo)

    # The diskless system starts at / instead of /root. The block cursor is
    # after the actual working directory followed by a space, dollar and space.
    def cursor(frame):
        return any(all(pixel(frame, X+x+i, Y+195+j) == PINK
                       for j in range(12) for i in range(6)) for x in (41, 65, 113))

    until(vm, "cursor off", lambda f: not cursor(f), MODE)
    initial = until(vm, "cursor on", cursor, MODE)
    save_frame(vm, "ushell2")

    workspace(vm, 2)
    # Check translucency against the unobscured pixels on an empty workspace.
    points = [(X+dx, Y+dy) for dx in (35, 198, 445) for dy in (256, 330)]
    plain = until(vm, "workspace 2", lambda f:
                  pixel(f, 58, 10) == ACTIVE and pixel(f, X, Y+96) != RIM and
                  all(pixel(initial, x, y) == glass(pixel(f, x, y)) for x, y in points),
                  MODE)
    assert len({pixel(plain, x, y) for x in range(10, 1280, 40) for y in range(36, 720, 24)}) > 64
    assert any(pixel(plain, x, y) != pixel(initial, x, y) for x, y in points)
    workspace(vm, 1)
    samples(vm, "terminal restored", shell + logo)

    for code in ("e", "c", "h", "o", "spc", "4", "2", "ret"):
        key(vm, code)
    # Opaque strokes of 42 in the result row, distinct from the echoed command.
    result = [(X+17+dx, Y+31+dy, PINK) for dx, dy in ((3, 8), (4, 8), (10, 5), (8, 9))]
    samples(vm, "Bash result", shell + result)
    key(vm, "f8")
    samples(vm, "same terminal in classic YDE",
            [(23, 17, ACCENT), (722, 78, FOCUSED)] + text_samples("42", 50, 124, 0x10111a))
    key(vm, "f8")
    samples(vm, "uShell 2 restored", shell + result)
    for code in (*"ushell", "ret"):
        key(vm, code)
    samples(vm, "ushell command", [(23, 17, ACCENT), (722, 78, FOCUSED)])
    for code in (*"ushell2", "ret"):
        key(vm, code)
    samples(vm, "ushell2 command in the same session", shell + result)
    key(vm, "f3")
    samples(vm, "Linux applications menu", [(519, 201, ACCENT)])
    key(vm, "f3")
    key(vm, "f1")
    samples(vm, "main menu", [(515, 203, ACCENT)])
    key(vm, "up")
    key(vm, "up")
    key(vm, "ret")
    vm.expect(timeout=30)
    vm.run("echo ushell2-status=$?", "ushell2-status=0")
    until(vm, "VGA console restored", any, old_mode)

    launch(vm, "yde --ushell2 800x600")
    check_pixels(vm, "uShell 2 option", [(155, 113, RIM), (175, 137, SAND)])
    exit_yde(vm, old_mode)

    output = launch(vm, "ushell2 2560x1440")
    reduced = "2560x1440 unavailable, using 1920x1080" in output
    assert not reduced or svga, "Standard VGA must support the requested QHD mode"
    w, h = (1920, 1080) if reduced else (2560, 1440)
    def large(frame):
        def at(x, y):
            i = 3 * (y*w + x)
            return int.from_bytes(frame[i:i+3], "big")
        return at(38, 10) == ACTIVE and all(
            at(x+(w-1280)//2, y+(h-720)//2) == ink for x, y, ink in shell[3:] + logo)
    until(vm, "large uShell 2", large, (w, h))
    save_frame(vm, f"ushell2-{h}p")
    serial_exit(vm, old_mode)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        with boot(None) as guest:
            guest.expect(timeout=60)
            run_ushell2(guest)
        print("uShell 2 passed with workspace switching, Bash, F8 and VGA restoration.")
