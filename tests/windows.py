# SPDX-License-Identifier: GPL-2.0-only
"""Exercise two native KDE processes on the same Ushell2 desktop via PS/2."""
import os
import select
import time

from qt import save_frame
from u2launcher import launcher_active, selected
from yde import READY, key


W, H = 1280, 720
FIRST = b"Usherb QPA: first frame"
KEY = b"Usherb QPA: first key"
EXIT = b"native exit /usr/bin/"
CLOSED = EXIT + b"dolphin status=0"


def pixel(frame, x, y, stride=W):
    pos = (y * stride + x) * 3
    return int.from_bytes(frame[pos:pos + 3], "big")


def crop(frame, x, y, width, height, stride=W):
    return b"".join(frame[pos:pos + width * 3]
                    for pos in range((y * stride + x) * 3, ((y + height) * stride + x) * 3, stride * 3))


def controls(frame, origin, active, stride=W):
    # Client coordinates exclude YDE's 36px title and one-pixel border.
    x, y = origin
    return (pixel(frame, x + 779, y - 19, stride) == (0xff6b81 if active else 0x4a4d5e)
            and pixel(frame, x + 745, y - 19, stride) == (0xe8eaf2 if active else 0x8b90a5))


def title(frame, origin):
    x, y = origin
    return crop(frame, x + 43, y - 29, 130, 20)


def painted(frame, origin):
    # Never accept the desktop's startup/error text on a solid dark panel.
    x, y = origin
    strip = crop(frame, x + 8, y + 3, 380, 160)
    return (strip.count(b"\x1b\x1d\x27") < 380 * 80
            and len({strip[i:i+3] for i in range(0, len(strip), 9)}) > 8)


def run_windows(vm):
    vm.process.stdin.write(b"USHERB_QPA_TRACE=1 ushell2 1280x720\n")
    vm.process.stdin.flush()
    vm.expect(READY, timeout=60)
    log = bytearray()
    closing = False

    def drain():
        stream = vm.process.stdout
        while select.select([stream], [], [], 0)[0]:
            data = os.read(stream.fileno(), 8192)
            if not data:
                raise RuntimeError("VM stopped during native window test")
            log.extend(data)
            if len(log) > 1024 * 1024:
                raise AssertionError("Excessive guest diagnostics")
        if (any(m in log for m in (b"User fault", b"CPU fault", b"Halted.", EXIT + b"konsole"))
                or (not closing and EXIT in log) or log.count(FIRST) > 2):
            raise AssertionError(f"Unexpected client failure or restart: {log[-1500:]!r}")

    def wait(label, check, timeout=25):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            drain()
            w, h, frame = vm.screenshot()
            if (w, h) == (W, H) and check(frame):
                return frame
            time.sleep(.2 if timeout < 60 else .5)
        save_frame(vm, "native-windows-failed")
        raise AssertionError(f"Waiting for {label}, last mode {w}x{h}, serial {log[-1800:]!r}")

    def cursor(frame, x, y):
        return (pixel(frame, x, y) == 0x0b0c12 and pixel(frame, x + 1, y + 2) == 0xffffff
                and pixel(frame, x + 2, y + 2) == 0x0b0c12)

    mx, my = W - 80, H - 60

    def move(x, y):
        nonlocal mx, my
        while (mx, my) != (x, y):
            dx = max(-94, min(94, x - mx))
            dy = max(-94, min(94, y - my))
            vm.qmp("input-send-event", events=[
                {"type": "rel", "data": {"axis": "x", "value": dx}},
                {"type": "rel", "data": {"axis": "y", "value": dy}}])
            mx += dx
            my += dy
            time.sleep(.14)
            drain()
        wait(f"cursor at {x},{y}", lambda f: cursor(f, x, y))

    def click(x, y, drag=None):
        move(x, y)
        for down in (True, False):
            vm.qmp("input-send-event", events=[
                {"type": "btn", "data": {"button": "left", "down": down}}])
            time.sleep(.15)
            if down and drag:
                move(*drag)

    def choose(row):
        key(vm, "f3")
        wait("F3 menu", lambda f: selected(f, 0))
        for i in range(row):
            key(vm, "down")
            wait("next F3 item", lambda f: selected(f, i+1))
        key(vm, "ret")

    desktop = wait("Ushell2 desktop", lambda f: cursor(f, mx, my)
                   and pixel(f, 146, 10) == 0xffffff and launcher_active(f))

    def uncovered(frame):
        # The panel and wallpaper stay visible outside both client rectangles.
        return (pixel(frame, 146, 10) == 0xffffff and pixel(frame, 155, 10) == 0
                and crop(frame, 4, 80, 16, 512) == crop(desktop, 4, 80, 16, 512))

    def desktop_right(frame):
        return crop(frame, 1000, 90, 160, 400) == crop(desktop, 1000, 90, 160, 400)

    k0, k = (240, 96), (30, 78)
    d0, d = (312, 112), (450, 112)
    choose(2)
    first = wait("Konsole", lambda f: log.count(FIRST) == 1 and controls(f, k0, True)
                 and painted(f, k0) and uncovered(f), 175)
    konsole = title(first, k0)
    click(580, 76, drag=(370, 58))
    wait("Konsole drag", lambda f: controls(f, k, True) and title(f, k) == konsole
         and painted(f, k) and desktop_right(f))

    choose(0)
    second = wait("Dolphin in front of Konsole",
                  lambda f: log.count(FIRST) == 2 and controls(f, d0, True)
                  and controls(f, k, False) and painted(f, d0) and painted(f, k), 175)
    dolphin = title(second, d0)
    if konsole == dolphin:
        raise AssertionError("The two clients have identical window titles")
    click(760, 93, drag=(898, 93))
    move(1260, 48)

    def both(frame, dolphin_front):
        return (uncovered(frame) and controls(frame, d, dolphin_front)
                and controls(frame, k, not dolphin_front)
                and (title(frame, d) == dolphin if dolphin_front else title(frame, k) == konsole))

    wait("both native windows", lambda f: both(f, True) and painted(f, k) and painted(f, d))
    save_frame(vm, "native-windows")
    key(vm, "home")
    wait("Dolphin input", lambda f: log.count(KEY) == 1 and both(f, True))

    click(280, 59)
    wait("Konsole raised", lambda f: both(f, False))
    click(981, 93)
    wait("Dolphin raised", lambda f: both(f, True))
    click(1195, 93)
    wait("Dolphin minimized", lambda f: controls(f, k, True) and desktop_right(f))
    # The pointer covers the exact minimize-button pixel checked by both().
    move(1260, 48)
    key(vm, "f1")
    wait("Apps tab over Konsole", launcher_active)
    key(vm, "tab")
    wait("Windows lists minimized Dolphin", lambda f: launcher_active(f, windows=True)
         and selected(f, 0))
    key(vm, "down")
    wait("second window", lambda f: selected(f, 1))
    save_frame(vm, "native-ushell2-windows")
    # Filter by the executable, independently of z-order. Returning to
    # Dolphin must reuse the same client, not launch another process.
    for ch in "dol":
        key(vm, ch)
    wait("Dolphin search", lambda f: selected(f, 0))
    key(vm, "ret")
    wait("same Dolphin restored", lambda f: both(f, True) and painted(f, d)
         and log.count(FIRST) == 2 and EXIT not in log)

    closing = True
    click(1229, 93)
    withdrawn = b"native window withdrawn /usr/bin/dolphin"
    before = wait("Dolphin closed and Konsole refocused",
                  lambda f: (CLOSED in log or withdrawn in log) and controls(f, k, True)
                  and title(f, k) == konsole and desktop_right(f) and uncovered(f), 60)
    # The PID may survive a withdrawn surface. Only Konsole is selectable.
    key(vm, "f1")
    wait("Apps after close", launcher_active)
    key(vm, "tab")
    wait("Windows after close", lambda f: launcher_active(f, windows=True))
    key(vm, "end")
    key(vm, "ret")
    before = wait("only Konsole remains", lambda f: controls(f, k, True)
                  and title(f, k) == konsole and desktop_right(f) and uncovered(f))
    # The surviving process must still receive keystrokes and publish pixels.
    # A cached image, a focus decoration or a blinking caret cannot pass.
    for code in ("e", "c", "h", "o", "spc", "w", "i", "n", "d", "o", "w", "s", "ret"):
        key(vm, code)
    old = crop(before, *k, 800, 600)[::6]

    def response(frame):
        if log.count(KEY) != 2 or not controls(frame, k, True) or not uncovered(frame):
            return False
        new = crop(frame, *k, 800, 600)[::6]
        return sum(a != b for a, b in zip(old, new)) > 250

    wait("Konsole input after closing Dolphin's window", response, 45)
    print("Dolphin window closed, Konsole still accepts input", flush=True)
    # Returning focus and actually reaping the child are separate requirements.
    wait("normal Dolphin process exit", lambda f: CLOSED in log and response(f), 60)
    print("Native window management OK", flush=True)
