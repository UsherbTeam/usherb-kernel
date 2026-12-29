# SPDX-License-Identifier: GPL-2.0-only
"""Inspect the real uShell 2 framebuffer and send keyboard events via QMP."""
import os
import tempfile
import time

from boot import ROOT, boot
from u2launcher import launcher_active, selected, card_center
from qt import save_frame, until
from yde import ACCENT, FOCUSED, READY, key, serial_exit, text_samples


MODE = (1280, 720)
X, Y = 395, 173
RIM, WHITE = 0x9a9a9a, 0xffffff
BAR, ACTIVE = 0, WHITE


def pixel(frame, x, y, width=1280):
    i = 3 * (y * width + x)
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


def wait_launcher(vm, w=1280, h=720, windows=False, index=0):
    tab = "Windows" if windows else "Apps"
    until(vm, f"{tab} launcher row {index}", lambda f:
          launcher_active(f, w, h, windows=windows) and selected(f, index, w, h), (w, h))


def panel_icons(frame, w):
    # A thin symbolic stroke can move a pixel between Breeze releases.
    # Require several nearly white pixels inside each 16x16 icon only.
    screen = w - (205 if w >= 1600 else 197)
    for cx in (90, screen, w-15):  # Network, display and notification bell
        bright = 0
        for y in range(3, 19):
            start = 3 * (y*w + cx-8)
            bright += sum(min(frame[i:i+3]) >= 208 for i in range(start, start+48, 3))
        if bright < 4:
            return False
    return True


def panel(w):
    # Usherb, console, selected desk and black bar.
    return [(170, 21, BAR), (12, 7, WHITE), (118, 7, 0xff6969), (146, 10, ACTIVE)]


def terminal(w, h):
    x, y = (w-490)//2, (h-386)//2+6
    return panel(w) + [(x, y+96, RIM), (x+489, y+300, RIM), (x+246, y+385, RIM)]


def open_terminal(vm, w, h, capture=None):
    wait_launcher(vm, w, h)
    if capture:
        if capture == "ushell2":
            capture_launcher(vm, capture)
        else:
            save_frame(vm, capture)
    key(vm, "ret")
    # Opaque diagonal of the native 9x20 terminal glyph, above the prompt.
    expected = terminal(w, h) + [((w-490)//2+22, (h-386)//2+6+57, WHITE)]
    until(vm, "terminal from launcher", lambda f:
          all(pixel(f, x, y, w) == color for x, y, color in expected) and
          panel_icons(f, w), (w, h))


def workspace(vm, number):
    vm.qmp("send-key", keys=[{"type": "qcode", "data": k}
                             for k in ("ctrl", "alt", str(number))],
           **{"hold-time": 30})
    time.sleep(.10)


def glass(rgb):
    return sum((((0x111111 >> n & 255)*206 + (rgb >> n & 255)*49) // 255) << n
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
    open_terminal(vm, w, h, None if absolute else f"ushell2-{h}p")
    x, y = w - 80, h - 60

    def rgb(frame, px, py):
        return pixel(frame, px, py, w)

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
    for target, active in ((156, 166), (155, 146)):
        move(target, 10)
        button(True)
        button(False)
        verify(f"workspace hit at x={target}", lambda frame: rgb(frame, active, 10) == ACTIVE)

    # The card on the Windows tab must focus the actual terminal on desk
    # one, even when clicked from the otherwise empty second desk.
    left, top = (w-490)//2, (h-386)//2+6
    workspace(vm, 2)
    verify("second desk", lambda f: rgb(f, 166, 10) == ACTIVE)
    key(vm, "f1")
    wait_launcher(vm, w, h)
    key(vm, "tab")
    wait_launcher(vm, w, h, windows=True)
    move(*card_center(0, w, h))
    button(True)
    button(False)
    verify("window card restores desk and focus", lambda f:
           rgb(f, 146, 10) == ACTIVE and rgb(f, left, top+96) == RIM)

    # Drag across the central terminal by a non-square vector.
    move(w//2, h//2)
    button(True)
    move(w//2+69, h//2-43)
    verify("terminal follows drag", lambda f: rgb(f, left+69, top-43+96) == RIM)
    button(False)
    move(w//2+106, h//2+8)
    verify("terminal moved by pointer delta", lambda f:
           rgb(f, left+69, top-43+96) == RIM and
           any(rgb(f, left, top+j) != RIM for j in range(90, 102)))
    device = "vmmouse" if absolute else "ps2"
    save_frame(vm, f"ushell2-pointer-{device}-{h}p")
    # The leaf next to the bell switches themes. Wait for the pointer itself
    # before clicking, independent of the number of input or video frames.
    move(w-45, 10)
    button(True)
    button(False)
    verify("theme control", lambda f: rgb(f, 23, 17) == ACCENT)
    print(f"{device} pointer pixels, restoration, one-pixel hit boundary, card, drag and theme OK at {w}x{h}",
          flush=True)


def capture_launcher(vm, name):
    """Only capture the test VM's clean launchers, never a user's session."""
    save_frame(vm, name)
    path = ROOT / "build" / (name + ".png")
    if os.getenv("GITHUB_ACTIONS") and path.is_file():
        from base64 import b64encode
        encoded = b64encode(path.read_bytes()).decode("ascii")
        print(f"::group::{name} framebuffer")
        for i in range(0, len(encoded), 2048):
            print(f"QMP-{name}", encoded[i:i+2048])
        print("::endgroup::", flush=True)


def run_ushell2(vm, svga=False):
    vm.run("type -P ushell2", "/usr/bin/ushell2")
    old_mode = vm.screenshot()[:2]
    launch(vm, "ushell2")
    shell = terminal(*MODE)
    open_terminal(vm, *MODE, capture="ushell2")

    # The diskless system starts at / instead of /root. The block cursor is
    # after the actual working directory followed by a space, dollar and space.
    def cursor(frame):
        return any(all(pixel(frame, X+x+i, Y+195+j) == WHITE
                       for j in range(12) for i in range(6)) for x in (41, 65, 113))

    until(vm, "cursor off", lambda f: not cursor(f), MODE)
    initial = until(vm, "cursor on", cursor, MODE)
    save_frame(vm, "ushell2-terminal")

    workspace(vm, 2)
    # The wallpaper is mostly black. Check both the black background and
    # fine white lines in the clear interior, excluding text, cursor and rim.
    points = [(X+dx, Y+dy) for dx in range(16, 475, 6)
              for dy in (*range(16, 48, 5), *range(216, 370, 5))]
    plain = until(vm, "workspace 2 and translucent terminal", lambda f:
                  pixel(f, 166, 10) == ACTIVE and
                  all(pixel(initial, x, y) == glass(pixel(f, x, y)) for x, y in points),
                  MODE)
    tones = {pixel(plain, x, y) for x in range(8, 1270, 7) for y in range(36, 720, 7)}
    assert 0 in tones and max(tones) >= 0x808080 and len(tones) > 8, "Missing wave detail"
    assert len({pixel(initial, x, y) for x, y in points}) > 1, "Opaque terminal"
    workspace(vm, 1)
    samples(vm, "terminal restored", shell)

    key(vm, "f1")
    wait_launcher(vm)
    key(vm, "down")
    wait_launcher(vm, index=1)
    key(vm, "up")
    wait_launcher(vm)
    key(vm, "tab")
    wait_launcher(vm, windows=True)
    capture_launcher(vm, "ushell2-windows")
    key(vm, "ret")
    samples(vm, "Windows tab focused Bash", shell)

    for code in ("e", "c", "h", "o", "spc", "4", "2", "ret"):
        key(vm, code)
    # Opaque strokes of 42 in the result row, distinct from the echoed command.
    result = [(X+17+dx, Y+31+dy, WHITE) for dx, dy in ((3, 8), (4, 8), (10, 5), (8, 9))]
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
    catalog = until(vm, "Linux applications menu", lambda f: selected(f, 0), MODE)
    # Inspect the actual package pixels in F3. A monochrome fallback glyph
    # cannot satisfy the Firefox brand's warm and violet regions.
    from u2launcher import card
    left, top, _, height = card(3, *MODE)
    x = left + height//3
    y = top + height//2 - height//4
    icon = [pixel(catalog, x+i, y+j)
            for i in range(height//2) for j in range(height//2)]
    assert any((c >> 16) > 180 and (c & 255) < 110 for c in icon), "Missing Firefox artwork"
    assert any((c & 255) > 150 and (c >> 8 & 255) < 120 for c in icon), "Missing Firefox artwork"
    capture_launcher(vm, "ushell2-linux")
    if svga:
        # Optional Wine packages can append other games. Check for the
        # sole matching card before activating the fixed SVGA application.
        for code in (*"svga", "minus", *"game"):
            key(vm, code)
        left, top, _, h = card(1, *MODE)
        until(vm, "single svga-game match", lambda f: selected(f, 0) and
              pixel(f, left+h+h//4, top+h//2) != 0xb5bdd6, MODE)
        key(vm, "ret")
        output = vm.expect(b"native exit /usr/bin/svga-game status=19712\r\n", timeout=40)
        assert "SVGA3D texture readback OK" not in output
        key(vm, "f4", "alt")
        samples(vm, "terminal after unsupported SVGA3D game", shell + result)
    else:
        key(vm, "f3")
        samples(vm, "terminal after Linux menu", shell + result)
    key(vm, "f1")
    wait_launcher(vm)
    key(vm, "f2")
    samples(vm, "Russian layout", text_samples("RU", 1280-84, 1, BAR, WHITE))
    # US physical keys n-t-h-v give "терм" on the Russian layout.
    # An empty result or more than one entry must not pass this probe.
    for ch in "nthv":
        key(vm, ch)
    key(vm, "end")
    wait_launcher(vm)
    key(vm, "u", "ctrl")
    key(vm, "f2")
    samples(vm, "English layout", text_samples("EN", 1280-84, 1, BAR, WHITE))

    def no_matches(frame):
        return launcher_active(frame) and not selected(frame, 0)

    for code in "exitz":
        key(vm, code)
    until(vm, "empty search", no_matches, MODE)
    key(vm, "ret")
    until(vm, "empty search ignored Enter", no_matches, MODE)
    key(vm, "backspace")
    wait_launcher(vm)
    key(vm, "z")
    until(vm, "empty search before Ctrl+U", no_matches, MODE)
    key(vm, "u", "ctrl")
    wait_launcher(vm)
    for code in "exit":
        key(vm, code)
    wait_launcher(vm)
    key(vm, "ret")
    vm.expect(timeout=30)
    vm.run("echo ushell2-status=$?", "ushell2-status=0")
    until(vm, "VGA console restored", any, old_mode)

    launch(vm, "yde --ushell2 800x600")
    open_terminal(vm, 800, 600)
    serial_exit(vm, old_mode)

    output = launch(vm, "ushell2 2560x1440")
    reduced = "2560x1440 unavailable, using 1920x1080" in output
    assert not reduced or svga, "Standard VGA must support the requested QHD mode"
    w, h = (1920, 1080) if reduced else (2560, 1440)
    check_large_pointer(vm, w, h)
    serial_exit(vm, old_mode)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        with boot(None) as guest:
            guest.expect(timeout=60)
            run_ushell2(guest)
        print("uShell 2 launcher, search, Windows, workspaces, Bash, F8 and VGA restoration passed.")
