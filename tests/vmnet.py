# SPDX-License-Identifier: GPL-2.0-only
"""Test a VMnet8-like subnet, the actual paired package service and guest UI."""
import hashlib
import hmac
import ipaddress
import socket
import socketserver
import threading
import tarfile
import importlib.util
import io
import os
from pathlib import Path
import re
import shutil
import subprocess
from contextlib import contextmanager
import tempfile

from boot import boot, ROOT, RELEASE
from qt import check_pixels, save_frame
from yde import launch, menu, key, qt_window, exit_yde

BUNDLE = ROOT / "build/vmware"
SPEC = importlib.util.spec_from_file_location("bridge", BUNDLE / "vmware-packages.py")
bridge = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(bridge)


def pair_disk(template):
    # Work on disposable copies only. Never put a CI key in a release.
    disk = template / "Packages-flat.vmdk"
    if disk.read_bytes()[bridge.PAIR_OFFSET+16:bridge.PAIR_OFFSET+48] != bytes(32):
        raise AssertionError("VM template already paired")
    lock = template / "Usherb.vmx.lck"
    lock.mkdir()
    try:
        try:
            bridge.pair(template)
        except SystemExit:
            pass
        else:
            raise AssertionError("Pairing did not respect a VM lock")
    finally:
        lock.rmdir()
    key_bytes = bridge.pair(template)
    if not any(key_bytes) or bridge.pair(template) != key_bytes:
        raise AssertionError("Pairing not stable")
    Path("test.key").write_bytes(key_bytes)


def check_listener():
    """Check the packaged TCP handler independently of the guest."""
    with socketserver.TCPServer(("127.0.0.1", 0), bridge.Handler) as server:
        server.network = ipaddress.ip_network("127.0.0.0/8")
        server.key = Path("test.key").read_bytes()
        req = os.urandom(16).hex().encode() + b"/v1/pacman/qtpaint"
        tag = hmac.new(server.key, b"request:" + req, "sha256").hexdigest().encode()

        def request(mac):
            with socket.create_connection(server.server_address, timeout=15) as client:
                worker = threading.Thread(target=server.handle_request, daemon=True)
                worker.start()
                client.sendall(b"GET /v2/" + mac + b"/" + req + b" HTTP/1.0\r\n\r\n")
                with client.makefile("rb") as stream:
                    response = stream.read()
                worker.join(10)
                if worker.is_alive():
                    raise AssertionError("Package listener did not finish")
                return response

        if request(b"0" * 64):
            raise AssertionError("Unauthenticated client received a response")
        response = request(tag)
        header, payload = response.split(b"\r\n\r\n", 1)
        if b"Content-Length: " + str(len(payload)).encode() not in header:
            raise AssertionError("Incorrect package length")
        delta, auth = payload[:-32], payload[-32:]
        if not hmac.compare_digest(auth, hmac.digest(server.key, b"response:" + req + delta, "sha256")):
            raise AssertionError("Incorrect response authentication")
        with tarfile.open(fileobj=io.BytesIO(delta), mode="r:") as package:
            if "usr/bin/qtpaint.qtapp" not in package.getnames():
                raise AssertionError("Package has no Qt launcher")
        print("VMnet8 TCP handler, local repository and authenticated response passed.")


class TamperHandler(bridge.Handler):
    def handle(self):
        if not Path("tamper").exists():
            return super().handle()
        data = io.BytesIO()
        bridge.respond(self.rfile, data, self.server.key)
        raw = data.getvalue()
        if not raw:
            raise AssertionError("Package service refused the request")
        self.wfile.write(raw[:-1] + bytes([raw[-1] ^ 1]))


class LoopbackServer(socketserver.TCPServer):
    allow_reuse_address = True


@contextmanager
def network_args(model="e1000"):
    # Give the slirp host the same .1 address that VMnet8 uses. The guest
    # connects to a real, loopback-only TCP server. No stdio guestfwd here.
    with LoopbackServer(("127.0.0.1", 18080), TamperHandler) as server:
        server.network = ipaddress.ip_network("127.0.0.0/8")
        server.key = Path("test.key").read_bytes()
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield ["-netdev", "user,id=nat,net=192.168.76.0/24,host=192.168.76.1,"
                   "dns=192.168.76.3,dhcpstart=192.168.76.128",
                   "-device", model + ",netdev=nat,id=intel"]
        finally:
            server.shutdown()
            thread.join(10)


def check_network(vm):
    vm.run("net status", "e1000 192.168.76.128/24 gateway 192.168.76.1 dns 192.168.76.3 DHCP",
           timeout=30)
    answer = vm.run("net dns example.com", timeout=35)
    if not re.search(r"\n(?:\d{1,3}\.){3}\d{1,3}\n", answer):
        raise AssertionError("No external DNS answer on E1000")
    output = vm.run("net get example.com /", timeout=150)
    print("E1000 received external Example Domain:", "Example Domain" in output)
    vm.run("pacman -Sl", f"usherb-qt qtclock {RELEASE}-1 offline")


def check_qt_download(vm):
    vm.run("type -P qtpaint || echo absent", "absent")
    vm.run("pacman -S qtpaint", "Installed: qtpaint", timeout=150)
    old = vm.screenshot()[:2]
    launch(vm, "yde")
    menu(vm, 6)
    key(vm, "up")
    check_pixels(vm, "Qt Paint selected", [(279, 280, 0x7c9cff)])
    key(vm, "ret")
    vm.expect(b"Qt Paint ready.\r\n", timeout=60)
    qt_window(vm, "empty canvas", [(8, 8, 0x101b2c), (34, 30, 0xf6f7f2)])
    key(vm, "spc")
    qt_window(vm, "painted cell", [(34, 30, 0x14b89c), (62, 30, 0xf6f7f2)])
    save_frame(vm, "vmware-qtpaint")
    key(vm, "esc")
    check_pixels(vm, "YDE restored", [(23, 17, 0x7c9cff), (401, 302, 0xffffff)])
    exit_yde(vm, old)


def test():
    # Earlier and independent of the full BIOS installer test. Use the same
    # emulated 82545EM device ID used by VMware when available in QEMU.
    devices = subprocess.check_output(["qemu-system-x86_64", "-device", "help"], text=True)
    model = "e1000-82545em" if "e1000-82545em" in devices else "e1000"
    disk = Path("Packages-flat.vmdk")
    shutil.copyfile(BUNDLE / disk, disk)
    pair_disk(Path("."))
    check_listener()
    subprocess.run(["sh", ROOT / "mkfs.sh", "data.img"], check=True)
    with network_args(model) as args, boot("data.img", disk, video="vmware", network=args) as vm:
        vm.expect(timeout=60)
        check_network(vm)
        vm.qmp("set_link", name="intel", up=False)
        vm.run("net status", "Network offline", timeout=15)
        vm.qmp("set_link", name="intel", up=True)
        vm.run("net status", "e1000 192.168.76.128/24 gateway 192.168.76.1 dns 192.168.76.3 DHCP",
               timeout=30)
        before = hashlib.sha256(disk.read_bytes()).digest()
        Path("tamper").touch()
        vm.run("pacman -S qtpaint", "Package bridge authentication failed. Disk unchanged", timeout=150)
        if before != hashlib.sha256(disk.read_bytes()).digest():
            raise AssertionError("Bad authentication changed the disk")
        Path("tamper").unlink()
        vm.run("pacman -S which", "Installed: which", timeout=150)
        vm.run("which hello", "/usr/bin/hello")
        vm.run("pacman -S qtpaint", "Installed: qtpaint", timeout=150)
        vm.run("type -P qtpaint", "/usr/bin/qtpaint")
    print(f"E1000 {model} DHCP/DNS, authenticated package import and tamper rejection passed.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        test()
