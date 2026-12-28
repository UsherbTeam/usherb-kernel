# SPDX-License-Identifier: GPL-2.0-only
"""Exercise Nikita's YDE with PS/2 input and inspect the actual guest display."""
from functools import lru_cache
import os
import re
import subprocess
import tempfile
import time

from boot import boot, ROOT
from qt import check_pixels, check_plot, pixel, save_frame, until


ACCENT = 0x7c9cff
FOCUSED = 0xff6b81
READY = b"yde ready. Enter in the serial console returns.\r\n"


def key(vm, code, modifier=None):
    keys = [modifier, code] if modifier else [code]
    vm.qmp("send-key", keys=[{"type": "qcode", "data": k} for k in keys],
           **{"hold-time": 30})
    time.sleep(.09)


MENU_ICONS = [(5, 5), (5, 4), (13, 5), (10, 3), (9, 3), (4, 5), (9, 5), (10, 4), (9, 3)]


def menu_icon(row):
    x, y = MENU_ICONS[row]
    return 270 + x, 138 + 44*row + y


def select_menu(vm, selection):
    """Leave the requested main-menu row highlighted, without activating it."""
    # The emulated PS/2 keyboard only queues 16 bytes. F1 and four extended
    # arrow taps take 18. Wait for the guest to process every navigation step.
    if not 0 <= selection < len(MENU_ICONS):
        raise ValueError("Invalid YDE menu selection")
    direction = 1 if selection <= len(MENU_ICONS) // 2 else -1
    row = 0
    key(vm, "f1")
    while True:
        check_pixels(vm, f"menu item {row}", [(*menu_icon(row), ACCENT)])
        if row == selection:
            return
        key(vm, "down" if direction == 1 else "up")
        row = (row + direction) % len(MENU_ICONS)


def menu(vm, selection):
    select_menu(vm, selection)
    key(vm, "ret")


@lru_cache(maxsize=1)
def font():
    source = (ROOT / "examples/yde_font.h").read_text(encoding="utf-8")
    values = re.search(r"regular_bits\[\] = \{([^}]*)\}", source)[1]
    table = re.search(r"regular_glyphs\[\] = (.*);", source)[1]
    glyphs = {int(cp): (int(width), int(offset))
              for cp, width, offset in re.findall(r"\{(\d+),(\d+),(\d+)\}", table)}
    return bytes(map(int, values.rstrip(",").split(","))), glyphs


def text_samples(text, x, y, bg=0x1b1d27, ink=0xe8eaf2):
    # Reconstruct the expected antialiasing of the supplied 20px font.
    bits, glyphs = font()
    samples = []
    for ch in text:
        width, offset = glyphs[ord(ch)]
        for row in range(20):
            for col in range(width):
                a = bits[offset + row * width + col]
                color = sum((((ink >> shift & 255) * a + (bg >> shift & 255) * (255-a))
                             // 255) << shift for shift in (0, 8, 16))
                samples.append((x + col, y + row, color))
        x += width
    return samples


def terminal(vm):
    menu(vm, 0)
    # The prompt cursor returns to the end of "/root$ " only after Bash's
    # completion marker. Test the output row, independently of command echo.
    prompt = (114, 466, ACCENT)
    check_pixels(vm, "terminal", [(722, 78, FOCUSED), prompt])
    for code in ("e", "c", "h", "o", "spc", "4", "2", "ret"):
        key(vm, code)
    check_pixels(vm, "Bash output", [prompt] + text_samples("42", 50, 124, 0x10111a))
    for code in ("u", "n", "a", "m", "e", "spc", "minus", "s", "r", "m", "ret"):
        key(vm, code)
    check_pixels(vm, "kernel name", [prompt] + text_samples("Usherb", 50, 164, 0x10111a))


def editor(vm):
    menu(vm, 1)
    check_pixels(vm, "file manager", [(614, 108, FOCUSED)])
    key(vm, "n", "ctrl")
    check_pixels(vm, "new file name", [(266, 484, ACCENT)])
    for ch in "notes":
        key(vm, ch)
    key(vm, "ret")
    check_pixels(vm, "new document", [(738, 148, FOCUSED), (238, 178, ACCENT)])
    key(vm, "h", "shift")
    for ch in "ello":
        key(vm, ch)
    key(vm, "ret")
    key(vm, "f2")
    key(vm, "g", "shift")
    for ch in "hbdtn":
        key(vm, ch)
    key(vm, "ret")
    key(vm, "f2")
    check_pixels(vm, "English and Russian text", text_samples("Hello", 238, 176)
                 + text_samples("Привет", 238, 196))
    key(vm, "s", "ctrl")
    check_pixels(vm, "saved document", text_samples("Сохранено", 480, 484, ink=ACCENT))

    # Cycle the three windows. Hide Files and focus the editor over Bash.
    key(vm, "tab")
    check_pixels(vm, "terminal focus", [(722, 78, FOCUSED)])
    key(vm, "tab")
    check_pixels(vm, "file manager focus", [(614, 108, FOCUSED)])
    key(vm, "esc")
    check_pixels(vm, "file manager closed", [(722, 78, FOCUSED)])
    key(vm, "tab")
    check_pixels(vm, "editor focus", [(738, 148, FOCUSED), (722, 78, 0x4a4d5e)])


def drag_editor(vm):
    def motion(dx, dy):
        vm.qmp("input-send-event", events=[
            {"type": "rel", "data": {"axis": "x", "value": dx}},
            {"type": "rel", "data": {"axis": "y", "value": dy}}])
        time.sleep(.12)

    def mouse(down):
        vm.qmp("input-send-event", events=[
            {"type": "btn", "data": {"button": "left", "down": down}}])
        time.sleep(.12)

    motion(0, -76)
    motion(0, -76)
    check_pixels(vm, "cursor on editor title", [(401, 150, 0xffffff)])
    mouse(True)
    motion(24, 48)
    moved = [(762, 196, FOCUSED)] + text_samples("Привет", 262, 244)
    check_pixels(vm, "drag", moved)
    mouse(False)
    motion(86, 80)
    check_pixels(vm, "release", moved + [(511, 278, 0xffffff)])
    return moved


def launch(vm, command):
    vm.process.stdin.write(command.encode("ascii") + b"\n")
    vm.process.stdin.flush()
    vm.expect(READY, timeout=30)
    check_pixels(vm, command, [(23, 17, ACCENT), (401, 302, 0xffffff)])


def serial_exit(vm, old_mode):
    vm.process.stdin.write(b"\n")
    vm.process.stdin.flush()
    vm.expect()
    vm.run("echo serial-status=$?", "serial-status=0")
    until(vm, "text console after serial exit", any, old_mode)


def exit_yde(vm, old_mode):
    menu(vm, 7)
    output = vm.expect(timeout=30)
    if "exited unexpectedly" in output:
        raise AssertionError(output)
    vm.run("echo yde-status=$?", "yde-status=0")
    until(vm, "text console after YDE", any, old_mode)


def run_yde(vm, capture="yde"):
    for command in ("yde", "ude", "ushell", "ushow"):
        vm.run(f"type -P {command}", f"/usr/bin/{command}")
    old_mode = vm.screenshot()[:2]
    launch(vm, "yde")
    terminal(vm)
    editor(vm)
    moved = drag_editor(vm)
    save_frame(vm, capture)

    menu(vm, 4)
    vm.expect(b"xdgtest: two windows. Press Enter to close Day.\r\n", timeout=40)
    check_pixels(vm, "Night and Day", [(100, 164, 0x254583), (380, 296, 0xfa7953),
                                       (600, 338, 0xffeb99)])
    key(vm, "ret")
    vm.expect(b"xdgtest: one window. Press Enter to close Night.\r\n", timeout=30)
    check_pixels(vm, "uncovered Night", [(100, 164, 0x254583), (380, 296, 0x107b90),
                                         (600, 338, 0)])
    key(vm, "ret")
    check_pixels(vm, "Wayland return", moved)
    menu(vm, 5)
    try:
        check_plot(vm)
    except TimeoutError:
        # Distinguish an unconsumed Enter from a blocked child without
        # replaying input that could dismiss a slow-starting application.
        w, h, frame = vm.screenshot()
        print(f"Qt Plot timeout: mode {w}x{h}")
        if (w, h) == (800, 600):
            rows = [i for i in range(len(MENU_ICONS)) if pixel(frame, *menu_icon(i)) == ACCENT]
            print("YDE panel visible", pixel(frame, 23, 17) == ACCENT,
                  "accented menu icons", rows, "Qt plot drawn", pixel(frame, 80, 92) == 0x0f182a)
        raise
    key(vm, "ret")
    check_pixels(vm, "Qt return", moved)
    exit_yde(vm, old_mode)

    # The VGA console may substitute '?' for non-ASCII bytes. Compare the
    # complete UTF-8 content in Bash before it reaches the console.
    vm.run("cat /root/notes", "Hello")
    escaped = "".join(f"\\x{b:02x}" for b in "Привет".encode("utf-8"))
    vm.run(f"[[ $(cat /root/notes) == $'Hello\\n{escaped}' ]] && echo saved", "saved")
    vm.run("rm /root/notes && echo removed", "removed")
    launch(vm, "ude")
    serial_exit(vm, old_mode)


def install_qt_apps(vm):
    command = "pacman -S qtclock qtcalc"
    check_pixels(vm, "empty Qt menu", text_samples(command, 270, 274, ink=ACCENT))
    key(vm, "ret")  # The empty list offers to open YDE's terminal.
    prompt = (114, 466, ACCENT)
    check_pixels(vm, "package terminal", [(722, 78, FOCUSED), prompt])
    for c in command:
        code = {" ": "spc", "-": "minus"}.get(c, c.lower())
        key(vm, code, "shift" if c.isupper() else None)
    check_pixels(vm, "pacman command", text_samples(command, 113, 464, 0x10111a))
    key(vm, "ret")

    # The prompt disappears while the command is in flight. Its return
    # depends on network and disk I/O, independently of the SVGA refresh.
    deadline = time.monotonic() + 180
    while True:
        w, h, frame = vm.screenshot()
        if (w, h) == (800, 600) and pixel(frame, 114, 466) == ACCENT:
            break
        if time.monotonic() >= deadline:
            raise TimeoutError("pacman did not return to the YDE terminal")
        time.sleep(.5)

    progress = "Installing from Usherb Qt repository..."
    samples = [prompt]
    for row, line in enumerate((progress, "Installed: qtclock", progress, "Installed: qtcalc")):
        samples.extend(text_samples(line, 50, 124 + 20*row, 0x10111a))
    check_pixels(vm, "both Qt packages installed", samples)


def qt_window(vm, label, points):
    # Both clients are 656x432 toplevels at the compositor's first origin.
    check_pixels(vm, label, [(72+x, 84+y, rgb) for x, y, rgb in points])


def run_qt_packages(vm, install):
    """Run after booting the installed system, then again from its cold disk."""
    old_mode = vm.screenshot()[:2]
    launch(vm, "yde")
    menu(vm, 6)
    if install:
        install_qt_apps(vm)
        menu(vm, 6)

    # Verify both package names in a freshly scanned, sorted list.
    check_pixels(vm, "Qt applications", [(279, 192, ACCENT), (279, 236, 0x8b90a5)]
                 + text_samples("qtcalc", 300, 182, bg=0x303856)
                 + text_samples("qtclock", 300, 226))
    if install:
        save_frame(vm, "vmware-apps")
        key(vm, "ret")
        vm.expect(b"Qt Calc ready.\r\n", timeout=60)
        bg, ink = 0x11141f, 0xe8eaf2
        qt_window(vm, "calculator at zero", [(8, 8, 0x1b1d27), (544, 82, bg),
                                             (544, 50, bg), (592, 82, bg), (608, 98, ink)])
        for code in ("6", "x", "7", "ret"):
            key(vm, code)
        qt_window(vm, "calculator result 42", [(8, 8, 0x1b1d27), (544, 82, ink),
                                               (544, 50, bg), (592, 82, ink), (608, 98, bg),
                                               (528, 66, ink), (560, 98, ink), (576, 98, ink)])
        key(vm, "esc")
    else:
        key(vm, "down")
        check_pixels(vm, "Qt Clock selected", [(279, 192, 0x8b90a5), (279, 236, ACCENT)])
        key(vm, "ret")
        vm.expect(b"Qt Clock ready.\r\n", timeout=60)
        qt_window(vm, "analog clock", [(8, 8, 0x0c1625), (184, 68, 0x142437),
                                       (184, 82, 0x64e7cb), (184, 216, 0xff9668),
                                       (450, 202, 0xedf5f5)])
        key(vm, "spc")
        qt_window(vm, "digital clock", [(184, 82, 0x0c1625), (232, 188, 0xedf5f5),
                                        (424, 188, 0xff9668)])
        key(vm, "ret")
    check_pixels(vm, "YDE after Qt", [(23, 17, ACCENT), (401, 302, 0xffffff)])
    exit_yde(vm, old_mode)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        subprocess.run(["sh", str(ROOT / "mkfs.sh"), "data.img"], check=True)
        with boot("data.img") as vm:
            vm.expect(timeout=45)
            run_yde(vm)
        with boot(None) as vm:
            vm.expect(timeout=45)
            mode = vm.screenshot()[:2]
            launch(vm, "yde")
            serial_exit(vm, mode)
        with boot(None, video="none") as vm:
            vm.expect(timeout=45)
            vm.run("yde", "yde: Framebuffer or input unavailable")
            vm.run("echo status=$?", "status=1")
        print("YDE: Bash, files, EN/RU editor, drag, xdg-shell, Qt and VGA fallback passed.")
