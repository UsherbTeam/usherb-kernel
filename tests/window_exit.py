# SPDX-License-Identifier: GPL-2.0-only
"""Run with python3 tests/window_exit.py after building the Native VM."""
import os
import tempfile

from native import session
from qt import check_pixels
from yde import ACCENT, FOCUSED, exit_yde, key, launch, menu, serial_exit, text_samples


def run_window_exit(vm):
    old_mode = vm.screenshot()[:2]
    launch(vm, "yde")
    menu(vm, 1)
    key(vm, "n", "ctrl")
    check_pixels(vm, "create a document", [(266, 484, ACCENT)])
    for ch in "draft":
        key(vm, ch)
    key(vm, "ret")
    check_pixels(vm, "new document", [(738, 148, FOCUSED), (238, 178, ACCENT)])
    key(vm, "x")
    draft = [(738, 148, FOCUSED)] + text_samples("x", 238, 176)
    check_pixels(vm, "unsaved text", draft)

    # A single Ctrl+D is a transient EOF on the guest tty. The following
    # CRLF must request one confirmation, never authorize discarding text.
    vm.process.stdin.write(b"\x04\r\n")
    vm.process.stdin.flush()
    warning = text_samples("Не сохранено", 480, 484, ink=ACCENT)
    check_pixels(vm, "serial exit warning", draft + warning)
    menu(vm, 1)
    check_pixels(vm, "returned to files", [(614, 108, FOCUSED)])
    menu(vm, 7)
    check_pixels(vm, "fresh warning after working in another window", draft + warning)
    key(vm, "s", "ctrl")
    check_pixels(vm, "saved document", draft + text_samples("Сохранено", 480, 484, ink=ACCENT))

    # Queue Enter, then Alt+F4 in one PS/2 burst, before Qt has mapped its
    # first toplevel. Normal waitpid status and a responsive editor are both
    # required. A hidden or abandoned process cannot satisfy this check.
    key(vm, "f1")
    for _ in range(4):
        key(vm, "up")
    check_pixels(vm, "Qt plot selected", [(274, 363, ACCENT)])
    keys = [("ret", True), ("ret", False), ("alt", True), ("f4", True),
            ("f4", False), ("alt", False)]
    vm.qmp("input-send-event", events=[
        {"type": "key", "data": {"key": {"type": "qcode", "data": code}, "down": down}}
        for code, down in keys])
    vm.expect(b"native exit /usr/bin/qtplot status=0\r\n", timeout=90)
    check_pixels(vm, "editor refocused", draft)
    key(vm, "y")
    check_pixels(vm, "editor still receives input", text_samples("xy", 238, 176))
    key(vm, "s", "ctrl")
    check_pixels(vm, "saved after client exit", text_samples("Сохранено", 480, 484, ink=ACCENT))
    serial_exit(vm, old_mode)
    vm.run("[[ $(cat /root/draft) == xy ]] && echo retained", "retained")

    # A permanent EOF must neither log out the GUI nor cause an input loop.
    launch(vm, "yde < /dev/null")
    exit_yde(vm, old_mode)
    print("Window startup close, serial exit and editor confirmation OK", flush=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        with session() as vm:
            run_window_exit(vm)
