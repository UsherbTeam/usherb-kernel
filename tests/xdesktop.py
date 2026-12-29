# SPDX-License-Identifier: GPL-2.0-only
"""Launch X11 programs through the YDE menu and verify their visible pixels."""
import os
import select
import time
from qt import save_frame
from u2launcher import launcher_active, selected
from windows import controls, crop, pixel
from yde import READY, key


def launch(vm, slot, width=1280, height=720, input_test=False):
    if input_test and slot != 5:
        raise ValueError("The X11 input test may only run on the isolated X test target")
    transport = "wire" if width == 800 else "shared"
    options = f"USHERB_X11_INPUT_TEST={transport} " if input_test else ""
    vm.process.stdin.write(f"{options}ushell2 {width}x{height}\n".encode())
    vm.process.stdin.flush()
    vm.expect(READY, timeout=60)
    data = bytearray()
    client = {4: b"steam", 5: b"xclock", 6: b"shift-lane", 7: b"shift-lane-rt"}[slot]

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
                    b"native exit /usr/bin/" + client + b" " in data and label != "normal close"):
                break
            w, h, frame = vm.screenshot()
            if (w, h) == (width, height) and condition(frame):
                return frame
            time.sleep(.25)
        if slot != 4:
            save_frame(vm, "native-" + client.decode() + "-failed")
        raise AssertionError(f"X11 {client.decode()} {label} failed, {len(data)} console bytes")

    base = wait("desktop", lambda frame: launcher_active(frame, width, height))
    key(vm, "f3")
    for row in range(slot + 1):
        if row:
            key(vm, "down")
        wait("F3 selection", lambda f: selected(f, row, width, height))
    key(vm, "ret")
    # Steam checks consume only filtered diagnostic markers after launch.
    # Do not expose a screenshot or input loop for the real account form.
    if slot == 4:
        return data, None, None
    return data, base, wait


def run_input(vm, width, height, *, absolute=False):
    """Drive the isolated X11 target through PS/2 or VMMouse, never Steam."""
    from ushell2 import absolute_axes
    data, _, wait = launch(vm, 5, width, height, input_test=True)
    cw, ch = (640, 480) if width == 800 else (800, 600)
    left, top = (width - cw) // 2, (height - ch) // 2 + 36
    x, y = left + 440 * cw // 800, top + 320 * ch // 600
    wait("input target", lambda f: b"X11 input target ready" in data and
         pixel(f, x - 10, y, width) == 0x22688f, 90)
    for marker in (b"X11 anonymous setup refused", b"X11 pathname peer verified",
                   b"X11 local peer verified", b"X11 stale pipe generations discarded",
                   b"X11 private descriptors closed and authority path validated"):
        if marker not in data:
            raise AssertionError(f"Missing X11 startup check {marker.decode()}")
    print(f"X11 {width}x{height} private display, descriptors and stale input OK", flush=True)
    if b"X11 stale geometry recovery OK" not in data:
        raise AssertionError("Desktop did not recover from a vanished X11 window")
    print(f"X11 {width}x{height} stale geometry recovery OK", flush=True)
    if b"X11 WM_STATE, activation request and focus tracking OK" not in data:
        raise AssertionError("X11 activation was not acknowledged")
    print(f"X11 {width}x{height} root-directed activation and focus OK", flush=True)
    shared = b"X11 shared frame ready" in data
    wire = b"X11 wire frame ready" in data
    if (shared, wire) != (width != 800, width == 800):
        raise AssertionError(f"Unexpected X11 transport flags {shared}/{wire}")
    print("X11 framebuffer transfer", "MIT-SHM" if shared else "GetImage", flush=True)
    mx, my = width - 80, height - 60
    axes = []
    if absolute:
        if not any(m["current"] and m["absolute"] for m in vm.qmp("query-mice")):
            raise AssertionError("VMMouse is not active in the X11 desktop")
        axes = absolute_axes(x, y, width, height)
        vm.qmp("input-send-event", events=axes)
        mx, my = x, y
    while (mx, my) != (x, y):
        dx = max(-94, min(94, x - mx))
        dy = max(-94, min(94, y - my))
        vm.qmp("input-send-event", events=[
            {"type": "rel", "data": {"axis": "x", "value": dx}},
            {"type": "rel", "data": {"axis": "y", "value": dy}}])
        mx += dx
        my += dy
        time.sleep(.14)
    wait("cursor", lambda f: pixel(f, x, y, width) == 0x0b0c12 and
         pixel(f, x + 1, y + 2, width) == 0xffffff)
    def click():
        for down in (True, False):
            vm.qmp("input-send-event", events=axes + [
                {"type": "btn", "data": {"button": "left", "down": down}}])
            time.sleep(.15)
    click()
    wait("XFixes cursor change without movement", lambda f:
         b"X11 click and focus OK" in data and
         all(pixel(f, x + a, y + b, width) == 0x37e1a3 for a, b in
             ((0, 0), (-3, 0), (3, 0), (0, -3), (0, 3))) and
         pixel(f, x + 1, y + 2, width) == 0x22688f and
         pixel(f, x - 3, y - 3, width) == 0x22688f)

    # Keep a physical modifier down until the isolated test client has
    # already observed its release. The intervening menu key belongs to YDE.
    def shift(down):
        vm.qmp("input-send-event", events=[{"type": "key", "data": {
            "down": down, "key": {"type": "qcode", "data": "shift"}}}])

    shift(True)
    try:
        wait("held modifier", lambda f: b"X11 isolated modifier held" in data)
        key(vm, "f3")
        wait("release on focus loss", lambda f:
             b"X11 isolated modifier released on focus loss" in data and
             selected(f, 0, width, height))
        key(vm, "down")
        wait("menu owns keyboard", lambda f: selected(f, 1, width, height))
    finally:
        shift(False)
    key(vm, "f3")
    wait("focus restored", lambda f: pixel(f, x, y, width) == 0x37e1a3)
    key(vm, "q")
    wait("key release and repaint", lambda f: b"X11 key press and release OK" in data and
         pixel(f, x - 10, y, width) == 0x269151 and
         pixel(f, x - 3, y, width) == 0x269151 and
         pixel(f, x, y, width) == 0x0b0c12 and
         pixel(f, x + 1, y + 2, width) == 0xffffff)
    print(f"X11 {width}x{height} XFixes sprite, hotspot and restoration OK", flush=True)
    # The dialog with a 2px border must move inside 800x600, overlap
    # its parent, then remain above it after a click on the parent.
    dx, dy = left + 588 * cw // 800, top + 462 * ch // 600
    wait("dialog placement", lambda f: pixel(f, dx, dy, width) == 0x7351b8)
    click()
    wait("WM_TAKE_FOCUS", lambda f: b"X11 WM_TAKE_FOCUS timestamp and child focus OK" in data)
    key(vm, "q")
    wait("modal child key and stacking", lambda f:
         b"X11 modal keyboard and click suppression OK" in data and
         pixel(f, dx, dy, width) == 0xe9a040)
    if b"X11 UTF-8 input context and child text OK" not in data:
        raise AssertionError("Missing UTF-8 input context after modal focus")
    print(f"X11 {width}x{height} XOpenIM and UTF-8 lookup OK", flush=True)
    print(f"X11 {width}x{height} modal placement, stacking and WM_TAKE_FOCUS OK", flush=True)
    key(vm, "f4", "alt")
    wait("normal close", lambda f: b"native exit /usr/bin/xclock status=0" in data and
         pixel(f, x - 10, y, width) != 0x269151, 40)
    if b"X11 private authority removed" not in data:
        raise AssertionError("Private Xauthority survived normal close")
    if b"X11 close delivered to focused modal only" not in data:
        raise AssertionError("Missing or misdirected WM_DELETE_WINDOW")
    if shared and b"X11 wire frame ready" in data:
        raise AssertionError("MIT-SHM stopped working during the redraw")
    device = "VMMouse" if absolute else "PS/2"
    print(f"X11 {width}x{height} {device} input, focus, recovery and desktop redraw OK", flush=True)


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


def run_shift_lane(vm, *, runtime=False):
    data, base, wait = launch(vm, 7 if runtime else 6)
    client = b"shift-lane-rt" if runtime else b"shift-lane"
    wall = crop(base, 4, 80, 16, 512)

    def shown(f, *, overlay, lamp):
        # HUD texture bands, overlay border and the moving car's left tail light.
        return (b"X11 mapped window" in data and controls(f, (240, 96), True)
                and crop(f, 4, 80, 16, 512) == wall
                and pixel(f, 240 + 27, 96 + 22) == 0x2d2d2d
                and pixel(f, 240 + 35, 96 + 22) == 0xffffff
                and (pixel(f, 240 + 150, 96 + 146) == 0x49ffda) == overlay
                and pixel(f, 240 + lamp, 96 + 450) == 0xff4c83)

    wait("Shift Lane title", lambda f: shown(f, overlay=True, lamp=363), 210 if runtime else 115)
    if runtime:
        assert b"Shift Lane inside pressure-vessel as UID 1000" in data
        assert b"D-Bus session OK" in data
    save_frame(vm, "native-" + client.decode())
    key(vm, "spc")
    key(vm, "left")
    wait("Shift Lane steering", lambda f: shown(f, overlay=False, lamp=146), 55)
    key(vm, "spc")
    paused = wait("Shift Lane pause", lambda f: shown(f, overlay=True, lamp=146), 40)
    # A crash also brings up a panel, but its text is red.
    title = crop(paused, 240 + 175, 96 + 168, 450, 30)
    assert title.count(b"\xf3\xee\xff") > 100 and not title.count(b"\xff\x75\x75")
    key(vm, "esc")
    wait("normal close", lambda f: b"native exit /usr/bin/" + client + b" status=0" in data
         and not controls(f, (240, 96), True), 65)
    if runtime:
        assert b"X11 application tree stopped" in data and b"D-Bus session stopped" in data
    print("Shift Lane", "SteamRT" if runtime else "Mesa",
          "X11 window, live steering, pause and exit OK", flush=True)
