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


def absolute_axes(px, py, w, h):
    # QMP uses [0,32767], VMMouse [0,65535]. Target framebuffer pixels.
    return [{"type": "abs", "data": {"axis": name, "value": round(pos*32767/(size-1))}}
            for name, pos, size in (("x", px, w), ("y", py, h))]


def run_absolute(vm, modes):
    """Use QEMU's real VMware backdoor interface and PS/2 notification path."""
    old_mode = vm.screenshot()[:2]
    for w, h in modes:
        launch(vm, f"ushell2 {w}x{h}")
        mice = vm.qmp("query-mice")
        assert any(m["current"] and m["absolute"] for m in mice), mice
        check_large_pointer(vm, w, h, absolute=True)
        serial_exit(vm, old_mode)
        mice = vm.qmp("query-mice")
        assert not any(m["current"] and m["absolute"] for m in mice), mice


def check_large_pointer(vm, w, h, absolute=False):
    """Match the visible tip to real hit targets and catch stale cursor pixels."""
    x, y = w - 80, h - 60

    def rgb(frame, px, py):
        offset = 3 * (py * w + px)
        return int.from_bytes(frame[offset:offset+3], "big")

    def tip(frame, px, py):
        return (rgb(frame, px, py) == 0x0b0c12 and
                rgb(frame, px+1, py+2) == 0xffffff and
                rgb(frame, px+2, py+2) == 0x0b0c12)

    def verify(label, predicate):
        try:
            return until(vm, label, predicate, (w, h))
        except AssertionError:
            save_frame(vm, f"ushell2-pointer-failure-{h}p")
            raise

    def move(tx, ty):
        nonlocal x, y
        if absolute:
            vm.qmp("input-send-event", events=absolute_axes(tx, ty, w, h))
            x, y = tx, ty
            if (tx, ty) == (w-1, h-1):
                return verify("clipped last pixel", lambda f: rgb(f, tx, ty) == 0x0b0c12)
        while (x, y) != (tx, ty):
            dx = max(-94, min(94, tx-x))
            dy = max(-94, min(94, ty-y))
            vm.qmp("input-send-event", events=[
                {"type": "rel", "data": {"axis": "x", "value": dx}},
                {"type": "rel", "data": {"axis": "y", "value": dy}}])
            x, y = x+dx, y+dy
            time.sleep(.095)
        return verify(f"visible pointer at {x},{y}", lambda frame: tip(frame, x, y))

    def button(down):
        vm.qmp("input-send-event", events=(absolute_axes(x, y, w, h) if absolute else []) + [
            {"type": "btn", "data": {"button": "left", "down": down}}])
        time.sleep(.18)

    # The lower right wallpaper should be restored exactly, not painted
    # with a guessed background colour or the backing-store cursor.
    move(x, y)
    original = move(x-21, y)
    region = [(w-80+i, h-60+j) for i in range(10) for j in range(14)]
    verify("initial pointer erased", lambda f: not tip(f, w-80, h-60))
    move(w-80, h-60)
    move(w-80, h-82)
    verify("desktop restored after cursor", lambda frame:
           all(rgb(frame, a, b) == rgb(original, a, b) for a, b in region))

    if absolute:
        move(0, 0)
        move(w-1, h-1)

    # Adjacent pixels belong to different workspaces. A stale hit position
    # or a hotspot at the centre of the sprite will select the wrong one.
    for target, active in ((48, 58), (47, 38)):
        move(target, 10)
        button(True)
        button(False)
        verify(f"workspace hit at x={target}", lambda frame: rgb(frame, active, 10) == ACTIVE)

    # Drag across the central terminal by a non-square vector. Verify its
    # border both while held and after moving the released cursor away.
    left, top = (w-490)//2, (h-386)//2+6
    move(w//2, h//2)
    button(True)
    move(w//2+69, h//2-43)
    button(False)
    move(w//2+106, h//2+8)
    verify("terminal moved by pointer delta", lambda f:
           rgb(f, left+69, top-43+96) == RIM and rgb(f, left, top+96) != RIM)
    device = "vmmouse" if absolute else "ps2"
    save_frame(vm, f"ushell2-pointer-{device}-{h}p")
    # Far right panel slot switches themes. Wait for the pointer itself
    # before clicking, independent of the number of input or video frames.
    move(w-11, 10)
    button(True)
    button(False)
    verify("far right theme control", lambda f: rgb(f, 23, 17) == ACCENT)
    print(f"{device} pointer pixels, restoration, one-pixel hit boundary, drag and theme OK at {w}x{h}",
          flush=True)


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
    if svga:
        # Native, QEMU -vga vmware. F3 starts at index zero. Wrap to the
        # final entry. Exit 77 means no 3D, never a successful GPU frame.
        key(vm, "up")
        key(vm, "ret")
        output = vm.expect(b"native exit /usr/bin/svga-game status=19712\r\n", timeout=40)
        assert "SVGA3D texture readback OK" not in output
        key(vm, "f4", "alt")
        samples(vm, "terminal after unsupported SVGA3D game", shell + result)
    else:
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
    check_large_pointer(vm, w, h)
    serial_exit(vm, old_mode)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        with boot(None) as guest:
            guest.expect(timeout=60)
            run_ushell2(guest)
        print("uShell 2 passed with workspace switching, Bash, F8 and VGA restoration.")
