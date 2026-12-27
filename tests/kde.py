# SPDX-License-Identifier: GPL-2.0-only
"""PS/2 tests of the real KDE programs launched from YDE on a disposable disk."""
import time

from boot import BANNER, ROOT
from qt import save_frame
from yde import key


HOME = "/home/desktop"
FILES = {"kate": HOME + "/note.txt", "dolphin": HOME + "/visit",
         "konsole": HOME + "/result.txt"}


def prepare(vm, name):
    """Use a fresh QEMU snapshot for each program. Seed only its inputs."""
    path = FILES[name]
    (ROOT / "build" / (name + ".input-ok")).unlink(missing_ok=True)
    vm.run(f"[[ -d {HOME} && ! -e {path} ]] && echo ready", "ready")
    if name == "kate":
        vm.run(f"echo paper > {path} && cat {path}", "paper")
    if name == "dolphin":
        vm.run(f"mkdir {path} && echo created", "created")


def type_text(vm, text):
    # The guest receives US PC scan codes, including the shifted '>' for Bash.
    for ch in text:
        if ch == ">":
            key(vm, "dot", "shift")
        else:
            key(vm, {" ": "spc", "/": "slash", ".": "dot"}.get(ch, ch))


def changed(vm, before, stage):
    """Wait for the guest compositor and SVGA, ignoring a blinking caret."""
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        w, h, frame = vm.screenshot()
        if (w, h) == (800, 600):
            # One red channel sample per four pixels. A cursor alone is tiny.
            delta = sum(a != b for a, b in zip(before[::12], frame[::12]))
            if delta > 80:
                print(stage, "changed samples", delta, flush=True)
                return frame
        time.sleep(.2)
    raise AssertionError("No visible response to " + stage)


def exercise(vm, name, frame):
    """Confirm real file operations by reading the same snapshot after reset."""
    path = FILES[name]
    try:
        # Keep serial input idle for the full lifetime of the GUI. Only the
        # emulated keyboard can change the document, directory or terminal.
        if name == "kate":
            key(vm, "o", "ctrl")
            dialog = changed(vm, frame, "Kate Ctrl+O")
            time.sleep(1)
            type_text(vm, path)
            key(vm, "ret")
            changed(vm, dialog, "Kate open")
            time.sleep(3)
            key(vm, "home", "ctrl")
            type_text(vm, "blue")
            key(vm, "s", "ctrl")
        elif name == "dolphin":
            key(vm, "l", "ctrl")
            key(vm, "a", "ctrl")
            type_text(vm, path)
            changed(vm, frame, "Dolphin Ctrl+L")
            key(vm, "ret")
            time.sleep(4)
            before = vm.screenshot()[2]
            key(vm, "f10")  # KDE Create Folder
            changed(vm, before, "Dolphin F10")
            time.sleep(.6)
            key(vm, "a", "ctrl")
            type_text(vm, "blue")
            key(vm, "ret")
        else:
            type_text(vm, "echo cobalt42 > " + path)
            key(vm, "ret")
        time.sleep(4)
        changed(vm, frame, name + " input")
    finally:
        save_frame(vm, "native-" + name + "-input")

    # A reset keeps QEMU's private overlay, discards RAM and does not depend
    # on the window manager accepting a close request or a save prompt.
    vm.qmp("system_reset")
    banner = vm.expect(timeout=85)
    if BANNER not in banner or "Home disk mounted" not in banner:
        raise AssertionError("Could not remount the disposable home disk")
    vm.run("ls /home/desktop")
    if name == "dolphin":
        vm.run(f"[[ -d {path}/blue ]] && echo folder-found", "folder-found")
        result = "Ctrl+L navigation and F10 created " + path + "/blue"
    else:
        expected = "bluepaper" if name == "kate" else "cobalt42"
        vm.run(f'printf "%s\\n" "$(<{path})"', expected)
        result = ("opened, edited and saved " if name == "kate" else
                  "ran echo with redirection into ") + path
    print(name, "PS/2 input verified after reboot:", result, flush=True)
    (ROOT / "build" / (name + ".input-ok")).touch()
