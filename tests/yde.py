# SPDX-License-Identifier: GPL-2.0-only
"""Exercise Nikita's YDE with PS/2 input and inspect the actual guest display."""
from functools import lru_cache
import os
import re
import subprocess
import tempfile
import time

from boot import boot, ROOT
from qt import check_pixels, check_plot, save_frame, until


ACCENT = 0x7c9cff
FOCUSED = 0xff6b81
READY = b"yde ready. Enter in the serial console returns.\r\n"


def key(vm, code, modifier=None):
    keys = [modifier, code] if modifier else [code]
    vm.qmp("send-key", keys=[{"type": "qcode", "data": k} for k in keys],
           **{"hold-time": 30})
    time.sleep(.09)


def menu(vm, selection):
    key(vm, "f1")
    if selection <= 3:
        for _ in range(selection):
            key(vm, "down")
    else:
        for _ in range(7 - selection):
            key(vm, "up")
    # Fully opaque sample from each Nerd Font icon in the highlighted row.
    x, y = [(5, 5), (5, 4), (13, 5), (10, 3), (9, 3), (4, 5), (10, 4)][selection]
    check_pixels(vm, f"menu item {selection}", [(270+x, 138+44*selection+y, ACCENT)])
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
    check_plot(vm)
    key(vm, "ret")
    check_pixels(vm, "Qt return", moved)
    menu(vm, 6)
    output = vm.expect(timeout=30)
    if "exited unexpectedly" in output:
        raise AssertionError(output)
    vm.run("echo yde-status=$?", "yde-status=0")
    until(vm, "text console after YDE", any, old_mode)

    # The VGA console may substitute '?' for non-ASCII bytes. Compare the
    # complete UTF-8 content in Bash before it reaches the console.
    vm.run("cat /root/notes", "Hello")
    escaped = "".join(f"\\x{b:02x}" for b in "Привет".encode("utf-8"))
    vm.run(f"[[ $(cat /root/notes) == $'Hello\\n{escaped}' ]] && echo saved", "saved")
    vm.run("rm /root/notes && echo removed", "removed")
    launch(vm, "ude")
    serial_exit(vm, old_mode)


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
