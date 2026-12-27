# SPDX-License-Identifier: GPL-2.0-only
"""Launch real Arch binaries in isolated X servers; check a Qt Widgets click."""
from pathlib import Path
import struct
import tempfile
import sys
import time
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import linux_apps as apps


def frame(desktop, name, events=b"", color=None):
    until = time.monotonic() + 50
    while time.monotonic() < until:
        result = desktop.dispatch(b"/gui/" + name + b"/frame/" + events.hex().encode())
        events = b""
        if result == b"F" or result[:1] not in (b"P", b"=", b"F"):
            raise AssertionError((name, result[:1]))
        if result[:1] == b"F":
            raw = zlib.decompress(result[1:])
            if len(raw) != 704 * 456 * 4:
                raise AssertionError("Invalid frame")
            if color is not None:
                if raw[:3] == color:
                    return
            elif len(set(raw)) > 12 and len(result) > 1600:
                return
        time.sleep(.15)
    raise AssertionError("No visible content from " + name.decode())


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        file = Path(work) / "catalog.txt"
        file.write_text("xorg-xclock xclock\n")
        assert apps.load_catalog(file) == {"xorg-xclock": "xclock"}
        for row in ("kate kate", "x tool --flag", "name ../app", "a;cmd kitty", "-a foo"):
            file.write_text(row)
            try:
                apps.load_catalog(file)
            except ValueError:
                continue
            raise AssertionError("Invalid catalog row accepted")
    desk = apps.Desktop()
    try:
        assert desk.dispatch(b"/gui/invalid/open/") == b"E"
        for app in ("qt6widgets", "kate", "dolphin", "konsole", "firefox"):
            data = apps.install(app)
            assert (app + ".lxapp").encode() in data
            name = app.encode()
            assert desk.dispatch(b"/gui/" + name + b"/open/") == b"P"
            if app == "qt6widgets":
                frame(desk, name, color=bytes.fromhex("593218"))
                click = b"".join(struct.pack(">HHH", op, 352, 255) for op in (0x4001, 0x5001))
                frame(desk, name, click, color=bytes.fromhex("364617"))
                print("Qt 6 Widgets button changed the background.", flush=True)
            else:
                frame(desk, name)
            print("Real Arch window:", app, flush=True)
            if app != "qt6widgets":
                desk.close(app)
    finally:
        desk.stop()
