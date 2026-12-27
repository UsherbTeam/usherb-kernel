# SPDX-License-Identifier: GPL-2.0-only
"""Check Arch package install and interactive Linux application surfaces in YDE."""
import os
from pathlib import Path
import tempfile
import time
import zlib

from boot import boot, ROOT
from qt import save_frame
from yde import key, READY
from vmnet import bridge

APPS = bridge.linux_apps.NAMES
NAT = ["-netdev", "user,id=nat,net=192.168.76.0/24,host=192.168.76.1,"
       "dns=192.168.76.3,dhcpstart=192.168.76.128", "-device", "e1000-82545em,netdev=nat"]
FRAMES = {}


class Capture(bridge.linux_apps.Desktop):
    def dispatch(self, path):
        msg = super().dispatch(path)
        if msg[:1] == b"F":
            raw = zlib.decompress(msg[1:])
            if len(raw) != 704 * 456 * 4:
                raise AssertionError("Unexpected frame length")
            FRAMES[path.split(b"/")[2].decode()] = raw
        return msg


def rgb(data, w, x, y):
    i = (w*y+x)*3
    return int.from_bytes(data[i:i+3], "big")


def wait(vm, label, check, resolution=(1280,720), timeout=42):
    deadline = time.monotonic() + timeout
    while True:
        w, h, frame = vm.screenshot()
        if (w, h) == resolution and check(frame):
            print("YDE verified", label, flush=True)
            return
        if time.monotonic() >= deadline:
            save_frame(vm, "desktop-failure")
            raise AssertionError((label, w, h, list(FRAMES)))
        time.sleep(.15)


def open_app(vm, name):
    key(vm, "f3")
    wait(vm, "F3 menu", lambda f: rgb(f,1280,519,201) == 0x7c9cff)
    ix = APPS.index(name)
    for _ in range(ix):
        key(vm, "down")
    wait(vm, "selected " + name, lambda f: rgb(f,1280,519,245+44*ix) == 0x7c9cff)
    key(vm, "ret")
    wx, wy = [(18,48),(556,210),(287,129),(556,48),(18,210)][ix]

    def matching(frame):
        if name not in FRAMES or rgb(frame,1280,wx+684,wy+18) != 0xff6b81:
            return False
        raw = FRAMES[name]
        # Check the on-screen pixels against the corresponding X server.
        # Avoid a blank startup frame and tolerate small clock/caret changes.
        if len(set(raw)) < 13:
            return False
        matched = total = 0
        colors = set()
        for y in range(10,456,13):
            for x in range(7,704,11):
                base = 4*(y*704+x)
                color = int.from_bytes(raw[base:base+3],"little")
                if color == rgb(frame, 1280, wx+1+x, wy+37+y):
                    matched += 1
                    colors.add(color)
                total += 1
        return matched * 10 > total * 9 and len(colors) >= 4
    wait(vm, name + " content", matching, timeout=65)


def browser_page(vm):
    # The page must be painted by Firefox after keyboard input through YDE.
    time.sleep(3)
    key(vm, "esc")
    key(vm, "l", "ctrl")
    time.sleep(.5)
    symbols = {":": ("semicolon", "shift"), "/": ("slash",), ",": ("comma",),
               "<": ("comma", "shift"), ">": ("dot", "shift"),
               "%": ("5", "shift"), "=": ("equal",)}
    for char in "data:text/html,<body%20bgcolor=teal>":
        key(vm, *symbols.get(char, (char,)))
        time.sleep(.07)
    key(vm, "ret")
    wait(vm, "Firefox HTML page via keyboard",
         lambda f: all(rgb(f,1280,x,y)==0x008080 for x,y in ((620,308),(900,367),(1100,450))))
    save_frame(vm, "linux-page")


def move(vm,dx,dy):
    vm.qmp("input-send-event", events=[
        {"type":"rel","data":{"axis":"x","value":dx}},
        {"type":"rel","data":{"axis":"y","value":dy}}])
    time.sleep(.15)


def launch(vm, mode):
    vm.process.stdin.write(("yde " + mode + "\n").encode())
    vm.process.stdin.flush()
    vm.expect(READY, timeout=45)


def leave(vm):
    vm.process.stdin.write(b"\n")
    vm.process.stdin.flush()
    vm.expect(timeout=45)
    vm.run("echo desktop=$?", "desktop=0")


def test():
    bridge.linux_apps.Desktop = Capture
    with bridge.local_service(Path("apps")) as disk, boot(None, disk, video="vmware", network=NAT) as vm:
        vm.expect(timeout=60)
        launch(vm, "1024x768")
        wait(vm, "1024x768 cursor", lambda f: rgb(f,1024,513,386) == 0xffffff, (1024,768))
        leave(vm)
        for name in APPS[:5]:
            vm.run("pacman -S " + name, "Installed: " + name, timeout=140)
        vm.run("pacman -Q")
        launch(vm, "1280x720")
        wait(vm, "1280x720 cursor", lambda f: rgb(f,1280,641,362) == 0xffffff)
        open_app(vm, "qt6widgets")
        for _ in range(3):
            move(vm, -90, 47)
        wait(vm, "pointer on button", lambda f: rgb(f,1280,371,503) == 0xffffff)
        for down in (True,False):
            vm.qmp("input-send-event", events=[{"type":"btn","data":{"button":"left","down":down}}])
            time.sleep(.18)
        wait(vm, "Qt Widgets mouse click", lambda f: rgb(f,1280,24,252) == 0x174636)
        open_app(vm,"kate")
        wait(vm, "overlap", lambda f: rgb(f,1280,24,252) == 0x174636)
        save_frame(vm, "linux-windows")
        key(vm, "tab", "alt")
        wait(vm, "Alt Tab", lambda f: rgb(f,1280,702,228) == 0xff6b81)
        for app in ("dolphin", "konsole", "firefox"):
            open_app(vm, app)
            save_frame(vm, "linux-" + app)
        browser_page(vm)
        leave(vm)
        print("Five Arch applications launched from YDE with mouse and keyboard focus.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        os.chdir(tmp)
        test()
