# SPDX-License-Identifier: GPL-2.0-only
"""Run the packaged Qt 6 counter in an actual native YDE window."""
from functools import partial
import time

from qt import save_frame, until
from ushell2 import absolute_axes, launch, open_terminal
import windows
from yde import key, serial_exit


def run_qt_windows(vm, absolute=False):
    """Start at a fresh Native Bash prompt with the offline package disk."""
    old_mode = vm.screenshot()[:2]
    vm.run("pacman -S qt6pad", "Installed: qt6pad", timeout=60)
    w, h = mode = (2560, 1440) if absolute else (1280, 720)
    launch(vm, f"ushell2 {w}x{h}")
    if absolute:
        mice = vm.qmp("query-mice")
        assert any(m["current"] and m["absolute"] for m in mice), mice
    open_terminal(vm, w, h)
    crop = partial(windows.crop, stride=w)
    pixel = partial(windows.pixel, stride=w)
    controls = partial(windows.controls, stride=w)

    def panel(frame):
        return pixel(frame, 146, 10) == 0xffffff and pixel(frame, 155, 10) == 0

    def terminal(frame):
        return panel(frame) and pixel(frame, w//2 - 245, h//2 - 104) == 0x9a9a9a

    desktop = until(vm, "uShell 2 terminal", terminal, mode)
    for code in ("q", "t", "spc", *"qt6pad", "ret"):
        key(vm, code)
    output = vm.expect(b"Qt 6 Counter ready.\r\n", timeout=90)
    if "Usherb Qt Widgets 6." not in output or "QPA minimal" not in output:
        raise AssertionError("The Qt 6 Widgets client did not start")

    # The first YDE client is 800x600. Its 656x432 xdg_toplevel is centered.
    origin = (w//2 - 400, h//2 - 264)
    x, y = origin[0] + 72, origin[1] + 84

    def counter(frame, selected, classic=False):
        if not controls(frame, origin, True):
            return False
        if classic:
            if pixel(frame, 23, 17) != 0x7c9cff:
                return False
        elif not panel(frame) or crop(frame, 8, 80, 120, 400) != crop(desktop, 8, 80, 120, 400):
            return False
        return all(pixel(frame, x + 80 + 198*i, y + 297) ==
                   (0x55e6bd if selected == i else 0x314263) for i in range(3))

    def lcd(frame):
        return crop(frame, x + 42, y + 42, 572, 192)

    zero = lcd(until(vm, "Qt 6 plus button", lambda f: counter(f, 2), mode))
    key(vm, "ret")  # actually click + through wl_keyboard
    key(vm, "left")
    one = lcd(until(vm, "Qt 6 changed LCD", lambda f: counter(f, 1) and lcd(f) != zero, mode))
    save_frame(vm, "native-qt-window-qhd" if absolute else "native-qt-window")

    # Switch themes without losing the client, then click minus with the mouse.
    key(vm, "f8")
    until(vm, "same counter in YDE", lambda f: counter(f, 1, True) and lcd(f) == one, mode)
    key(vm, "f8")
    until(vm, "counter in uShell 2", lambda f: counter(f, 1) and lcd(f) == one, mode)
    mx, my = w - 80, h - 60
    # In QHD the tip targets the final pixel column inside the real
    # QPushButton geometry [40,220). Its centre is 89 pixels to the left.
    tx, ty = x + (219 if absolute else 130), y + 333
    axes = absolute_axes(tx, ty, w, h) if absolute else []
    if absolute:
        vm.qmp("input-send-event", events=axes)
        mx, my = tx, ty
    while (mx, my) != (tx, ty):
        dx, dy = max(-90, min(90, tx-mx)), max(-90, min(90, ty-my))
        vm.qmp("input-send-event", events=[
            {"type": "rel", "data": {"axis": "x", "value": dx}},
            {"type": "rel", "data": {"axis": "y", "value": dy}}])
        mx += dx
        my += dy
        time.sleep(.14)
    until(vm, "cursor on minus", lambda f: pixel(f, tx+1, ty+2) == 0xffffff
          and pixel(f, tx, ty) == 0x0b0c12, mode)
    for pressed in (True, False):
        vm.qmp("input-send-event", events=axes + [
            {"type": "btn", "data": {"button": "left", "down": pressed}}])
        time.sleep(.15)
    until(vm, "pointer click restored zero", lambda f: counter(f, 0) and lcd(f) == zero, mode)

    if absolute:
        save_frame(vm, "native-qt-window-qhd-hit")
        print("VMMouse clicked right edge of Qt minus button at", tx, ty, flush=True)

    # Alt+F4 is a YDE request routed to xdg_toplevel.close, not a client key.
    key(vm, "f4", "alt")
    vm.expect(b"native exit /usr/bin/qt6pad status=0\r\n", timeout=45)
    until(vm, "desktop after counter exit", lambda f: terminal(f) and
          crop(f, x, y-116, 240, 32) == crop(desktop, x, y-116, 240, 32), mode)
    serial_exit(vm, old_mode)
    print("Native Qt 6 desktop window, keyboard, mouse and close OK", flush=True)
