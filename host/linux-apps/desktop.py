# SPDX-License-Identifier: GPL-2.0-only
"""Unprivileged guest of the optional Docker service. No host files or display."""
import os
from pathlib import Path
import struct
import subprocess as sp
import sys
import time
import zlib

W, H = 704, 456


def widgets():
    from PyQt6.QtCore import QT_VERSION_STR
    from PyQt6.QtWidgets import QApplication, QVBoxLayout, QWidget, QPushButton, QLineEdit, QLabel
    qt = QApplication([])
    window = QWidget()
    window.setWindowTitle("Usherb | Qt Widgets")
    column = QVBoxLayout(window)
    column.setContentsMargins(44, 44, 44, 44)
    column.setSpacing(18)
    column.addWidget(QLabel("Qt Widgets  " + QT_VERSION_STR))
    entry = QLineEdit("Usherb")
    column.addWidget(entry)
    result = QLabel("0")
    count = 0

    def add():
        nonlocal count
        count += 1
        result.setText(f"{entry.text()}  /  {count}")
        window.setStyleSheet("background: #174636; color: white; font-size: 24px")

    button = QPushButton("Click  +1")
    button.setMinimumHeight(100)
    button.clicked.connect(add)
    column.addWidget(button)
    column.addWidget(result)
    window.setStyleSheet("background: #183259; color: white; font-size: 24px")
    window.resize(W, H)
    window.show()
    sys.exit(qt.exec())


def event(dpy, data):
    from Xlib import X
    from Xlib.ext import xtest
    for pos in range(0, len(data), 6):
        cmd, x, y = struct.unpack_from(">HHH", data, pos)
        action, code = cmd >> 12, cmd & 4095
        if action >= 3:
            xtest.fake_input(dpy, X.MotionNotify, x=min(x, W-1), y=min(y, H-1))
        if action in (1, 2) and 0 < code <= 247:
            xtest.fake_input(dpy, X.KeyPress if action == 1 else X.KeyRelease, code + 8)
        elif action in (4, 5) and 1 <= code <= 3:
            xtest.fake_input(dpy, X.ButtonPress if action == 4 else X.ButtonRelease, code)
        elif action == 6 and code in (4, 5):
            xtest.fake_input(dpy, X.ButtonPress, code)
            xtest.fake_input(dpy, X.ButtonRelease, code)
    dpy.sync()


def send(msg):
    sys.stdout.buffer.write(struct.pack(">I", len(msg)) + msg)
    sys.stdout.buffer.flush()


def desktop(name):
    from Xlib import X, display, error
    os.makedirs(os.environ["XDG_RUNTIME_DIR"], mode=0o700, exist_ok=True)
    os.makedirs("/tmp/.X11-unix", exist_ok=True)
    os.chmod("/tmp/.X11-unix", 0o1777)
    apps = {
        "dolphin": ["dolphin", "/home/desktop"],
        "kate": ["kate", "--new"], "konsole": ["konsole", "--separate"],
        "firefox": ["firefox", "--no-remote", "--new-instance", "about:blank"],
        "qt6widgets": [sys.executable, __file__, "--widgets"],
        "mousepad": ["mousepad"], "galculator": ["galculator"],
        "xterm": ["xterm", "-fa", "DejaVu Sans Mono"], "geany": ["geany", "-i"],
    }
    if name == "firefox":
        # A fresh profile per launch. Do not copy host cookies or passwords.
        profile = Path("/tmp/usherb-firefox")
        profile.mkdir(mode=0o700, exist_ok=True)
        (profile / "user.js").write_text(
            'user_pref("browser.aboutwelcome.enabled", false);\n'
            'user_pref("browser.shell.checkDefaultBrowser", false);\n'
            'user_pref("browser.startup.homepage_override.mstone", "ignore");\n')
        apps[name][1:1] = ["-profile", str(profile)]
    if name != "firefox" and not os.access("/home/desktop/Documents", os.W_OK):
        print("Cannot write the documents volume", file=sys.stderr)
        raise SystemExit(1)
    if name not in apps:
        apps[name] = ["/usr/bin/" + sys.argv[2]]
    # The server only speaks a Unix socket in this one container.
    xvfb = sp.Popen(["Xvfb", ":47", "-screen", "0", "704x456x24", "-noreset",
                     "-nolisten", "tcp"], stdin=sp.DEVNULL, stdout=sys.stderr)
    for _ in range(100):
        if xvfb.poll() is not None:
            raise RuntimeError("X server stopped")
        if Path("/tmp/.X11-unix/X47").is_socket():
            try:
                dpy = display.Display()
                break
            except error.DisplayConnectionError:
                pass
        time.sleep(.04)
    else:
        raise RuntimeError("X server did not start")
    root = dpy.screen().root
    proc = sp.Popen(["dbus-run-session", "--", *apps[name]], stdin=sp.DEVNULL, stdout=sys.stderr)
    last = None
    placed = set()
    active = None
    # A single main window fills its YDE surface. Keep dialogs, popups and
    # the menu stack in the same private display; no second desktop shell.
    for line in sys.stdin.buffer:
        if len(line) > 61:
            break
        if proc.poll() is not None:
            send(b"E")
            break
        payload = bytes.fromhex(line.decode("ascii"))
        if payload:
            event(dpy, payload)
        clients = []
        for win in root.query_tree().children:
            try:
                attr = win.get_attributes()
                if attr.map_state != X.IsViewable or attr.override_redirect:
                    continue
                geo = win.get_geometry()
                if geo.width < 80 or geo.height < 50:
                    continue
                if win.id not in placed:
                    if not win.get_wm_transient_for() and not clients:
                        win.configure(x=0, y=0, width=W, height=H, border_width=0)
                    elif geo.x < 0 or geo.y < 0 or geo.x >= W or geo.y >= H:
                        win.configure(x=0, y=0)
                    placed.add(win.id)
                clients.append(win)
            except (error.BadWindow, error.BadDrawable):
                continue
        if not clients:
            send(b"P")
            continue
        if active != clients[-1].id:
            clients[-1].set_input_focus(X.RevertToParent, X.CurrentTime)
            active = clients[-1].id
            dpy.sync()
        data = root.get_image(0, 0, W, H, X.ZPixmap, 0xffffffff).data
        if len(data) != W * H * 4:
            raise ValueError("Unexpected X server depth")
        if data == last:
            send(b"=")
        else:
            send(b"F" + zlib.compress(data, 1))
            last = data


if __name__ == "__main__":
    if sys.argv[1] == "--widgets":
        widgets()
    else:
        desktop(sys.argv[1])
