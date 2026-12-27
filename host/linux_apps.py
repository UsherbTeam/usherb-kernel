# SPDX-License-Identifier: GPL-2.0-only
"""Opt-in desktop service. Only trusted, fixed Arch package names reach Docker."""
import io
import queue
import re
import struct
import subprocess as sp
import tarfile
import threading
import time
from pathlib import Path

NAMES = ("dolphin", "kate", "konsole", "firefox", "qt6widgets",
         "mousepad", "galculator", "xterm", "geany")
BASE = "usherb-arch:0.6.8"
HERE = Path(__file__).resolve().parent
LIMIT = 704 * 456 * 4 + 4096
MAX_WINDOWS = 5
ROUTE = re.compile(rb"/gui/([a-z0-9]{1,20})/(open|close|frame)/((?:[0-9a-f]{12}){0,5})")


def prepare():
    subprocess = ["docker", "build", "--pull", "--no-cache", "-t", BASE, str(HERE / "linux-apps")]
    sp.run(subprocess, check=True)


def image(name):
    if name not in NAMES:
        raise ValueError("Unknown desktop application")
    return "usherb-app-" + name + ":0.6.8"


def package(name):
    return "python-pyqt6" if name == "qt6widgets" else name


def install(name):
    tag = image(name)
    pkg = package(name)
    # No guest-supplied command, file or environment variable. Package
    # scripts execute during this isolated build with networking disabled.
    dockerfile = f"""FROM {BASE}
RUN pacman -S --needed --noconfirm {pkg} && pacman -Q {pkg}
USER 1000:1000
WORKDIR /home/desktop
"""
    sp.run(["docker", "build", "--network=none", "-t", tag, "-"],
           input=dockerfile.encode("ascii"), check=True, timeout=85)
    version = sp.check_output(["docker", "run", "--rm", "--network=none",
                               "--cap-drop=ALL", "--security-opt=no-new-privileges",
                               tag, "pacman", "-Q", pkg], timeout=10).decode("ascii").strip()
    if not re.fullmatch(re.escape(pkg) + r" [!-~]{1,120}", version):
        raise ValueError("Unexpected package version")
    print("Arch installed", version, flush=True)
    # The guest stores a launch registration. The program and its libraries
    # stay inside the Docker image, never on the 64 MiB package disk.
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        manifest = f"linux {name} {version.split()[1]}\n".encode("ascii")
        for path, body in (("etc/usherb.packages", manifest),
                           (f"usr/bin/{name}.lxapp", b"linux-1\n")):
            item = tarfile.TarInfo(path)
            item.size, item.mode = len(body), 0o444
            tar.addfile(item, io.BytesIO(body))
    return data.getvalue()


class App:
    def __init__(self, name):
        self.last = time.monotonic()
        self.process = sp.Popen([
            "docker", "run", "--pull=never", "--rm", "-i", "--init",
            "--user=1000:1000", "--cap-drop=ALL", "--security-opt=no-new-privileges",
            "--network=bridge" if name == "firefox" else "--network=none",
            "--memory=1536m", "--pids-limit=384", "--shm-size=256m",
            "--tmpfs=/tmp:rw,nosuid,nodev,size=256m,mode=1777",
            image(name), "python", "-B", "/opt/usherb/desktop.py", name],
            stdin=sp.PIPE, stdout=sp.PIPE)
        self.replies = queue.Queue(maxsize=1)
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        try:
            stream = self.process.stdout
            while True:
                header = stream.read(4)
                if len(header) != 4:
                    break
                size, = struct.unpack(">I", header)
                if size < 1 or size > LIMIT:
                    break
                data = stream.read(size)
                if len(data) != size:
                    break
                self.replies.put_nowait(data)
        except (OSError, queue.Full):
            pass
        try:
            self.replies.put_nowait(b"E")
        except queue.Full:
            pass

    def frame(self, events):
        self.last = time.monotonic()
        self.process.stdin.write(events + b"\n")
        self.process.stdin.flush()
        return self.replies.get(timeout=12)

    def close(self):
        try:
            self.process.stdin.close()
        except OSError:
            pass
        try:
            self.process.wait(timeout=4)
        except sp.TimeoutExpired:
            self.process.terminate()
            self.process.wait(timeout=5)
        self.process.stdout.close()


class Desktop:
    def __init__(self):
        self.windows = {}

    def close(self, name):
        client = self.windows.pop(name, None)
        if client:
            client.close()

    def stop(self):
        for name in list(self.windows):
            self.close(name)

    def dispatch(self, path):
        match = ROUTE.fullmatch(path)
        if not match:
            return b"E"
        raw, command, events = match.groups()
        name = raw.decode("ascii")
        if name not in NAMES or (command != b"frame" and events):
            return b"E"
        try:
            if command == b"close":
                self.close(name)
                return b"C"
            if command == b"open":
                self.close(name)
                if len(self.windows) >= MAX_WINDOWS:
                    return b"L"
                self.windows[name] = App(name)
                return b"P"
            if name in self.windows:
                data = self.windows[name].frame(events)
                if data == b"E":
                    self.close(name)
                return data
        except (sp.SubprocessError, OSError, queue.Empty):
            self.close(name)
        return b"E"


if __name__ == "__main__":
    prepare()
