#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Optional per-VM package bridge, bound only to the VMnet8 NAT adapter."""
import hashlib
import hmac
import ipaddress
import json
import os
from pathlib import Path
import re
import secrets
import socketserver
import subprocess
import sys
import threading
import socket
from contextlib import contextmanager

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "host"))
from vmware import PAIR_OFFSET, PAIR_LABEL, PKG_LABEL, PKG_SECTORS
from serve import REQUEST, FALLBACK, TIMEOUT, download_error
import linux_apps

HEADER = re.compile(rb"GET /v2/([0-9a-f]{64})/([0-9a-f]{32})(/(?:v1|gui)/[^ ]+) HTTP/1\.0\r\n")


def pair(folder):
    disk = folder / "Packages-flat.vmdk"
    if (disk.is_symlink() or not disk.is_file() or disk.stat().st_nlink != 1
            or disk.stat().st_size != PKG_SECTORS * 512):
        raise SystemExit("Expected the Usherb Packages-flat.vmdk supplied with this VM.")
    if any(folder.glob("*.lck")) or any(folder.glob("Packages-0*.vmdk")):
        raise SystemExit("Power off the VM first. Pairing is unavailable with locks or snapshots.")
    with disk.open("r+b") as f:
        if f.read(16) != PKG_LABEL:
            raise SystemExit("Foreign package disk. Left unchanged.")
        f.seek(PAIR_OFFSET)
        header = f.read(512)
        if len(header) != 512 or header[:16] != PAIR_LABEL or any(header[48:]):
            raise SystemExit("Invalid pairing sector. Left unchanged.")
        key = header[16:48]
        if not any(key):
            key = secrets.token_bytes(32)
            f.seek(PAIR_OFFSET + 16)
            f.write(key)
            f.flush()
            os.fsync(f.fileno())
            f.seek(PAIR_OFFSET + 16)
            if f.read(32) != key:
                raise SystemExit("Could not save pairing key")
    return key


def vmnet():
    if os.name == "nt":
        command = ("Get-NetIPAddress -AddressFamily IPv4 | "
                   "Where-Object { $_.InterfaceAlias -match '(^| )VMnet8$' } | "
                   "ForEach-Object { $_.IPAddress + '/' + $_.PrefixLength }")
        rows = subprocess.check_output(["powershell.exe", "-NoProfile", "-NonInteractive",
                                        "-Command", command], text=True).splitlines()
    else:
        raw = subprocess.check_output(["ip", "-j", "-4", "addr", "show", "dev", "vmnet8"])
        rows = [f"{item['local']}/{item['prefixlen']}" for dev in json.loads(raw)
                for item in dev["addr_info"] if item.get("family") == "inet"]
    for row in rows:
        addr = ipaddress.IPv4Interface(row.strip())
        if (addr.ip.is_private and not addr.ip.is_loopback and not addr.ip.is_link_local
                and addr.ip == addr.network.network_address + 1):
            return addr
    raise SystemExit("Expected the VMnet8 host adapter at the first IPv4 address of the NAT subnet.")


def fetch(path):
    # Isolate parsing, archive processing and network timeouts in a child.
    try:
        proc = subprocess.run([sys.executable, "-B", str(Path(__file__).resolve()), "--worker",
                               path.decode("ascii")], stdout=subprocess.PIPE, timeout=105)
        if proc.returncode == 0 and 0 < len(proc.stdout) <= 32 << 20:
            return proc.stdout
    except subprocess.TimeoutExpired:
        return TIMEOUT
    return FALLBACK


def worker(path):
    from packages import download_archive, download_delta
    import tempfile
    match = REQUEST.fullmatch(b"GET " + path + b" HTTP/1.0\r\n")
    if not match:
        raise SystemExit(2)
    cache, manager, name = match.groups()
    try:
        with tempfile.TemporaryDirectory() as work:
            fn = download_archive if cache else download_delta
            data = fn(manager.decode(), name.decode(), Path(work))
    except Exception as exc:
        data = download_error(exc)
    sys.stdout.buffer.write(data)


def respond(src, dst, key, connection=None, desktop=None):
    line = src.readline(256)
    m = HEADER.fullmatch(line)
    if not m:
        return
    mac, nonce, path = m.groups()
    req = nonce + path
    if not hmac.compare_digest(mac.decode(), hmac.new(key, b"request:" + req, "sha256").hexdigest()):
        return
    package = REQUEST.fullmatch(b"GET " + path + b" HTTP/1.0\r\n")
    gui = linux_apps.ROUTE.fullmatch(path)
    if not package and not gui:
        return
    for _ in range(24):
        header = src.readline(512)
        if header == b"\r\n":
            break
        if not re.fullmatch(rb"[A-Za-z0-9-]+:[\t\x20-\x7e]*\r\n", header):
            return
    else:
        return
    if connection is not None:
        # Keep the short read deadline for request headers, but allow a
        # large authenticated reply to drain through the guest's TCP window.
        connection.settimeout(120)
    if gui:
        body = desktop.dispatch(path) if desktop is not None else b"E"
    elif package[1] is None and package[2] == b"pacman" and package[3].decode() in linux_apps.NAMES:
        if desktop is None:
            body = b"ERROR Start vmware-packages.py --linux-apps on the host for this application."
        else:
            try:
                body = linux_apps.install(package[3].decode())
            except (OSError, ValueError, subprocess.SubprocessError) as exc:
                print("Linux package build failed:", exc, file=sys.stderr)
                body = b"ERROR Check Docker and refresh the Arch cache with --prepare-linux-apps."
    else:
        body = fetch(path)
    auth = hmac.new(key, b"response:" + req, hashlib.sha256)
    auth.update(body)
    dst.write(b"HTTP/1.0 200 OK\r\nConnection: close\r\nContent-Length: "
              + str(len(body) + 32).encode("ascii") + b"\r\n\r\n")
    dst.write(body)
    dst.write(auth.digest())
    dst.flush()


class Handler(socketserver.StreamRequestHandler):
    timeout = 5

    def handle(self):
        if ipaddress.IPv4Address(self.client_address[0]) in self.server.network:
            self.request.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            respond(self.rfile, self.wfile, self.server.key, self.connection,
                    getattr(self.server, "desktop", None))



class Listener(socketserver.TCPServer):
    allow_reuse_address = os.name != "nt"


def prepare_if_needed():
    try:
        subprocess.run(["docker", "info"], check=True, stdout=subprocess.DEVNULL)
        if subprocess.run(["docker", "image", "inspect", linux_apps.BASE],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
            linux_apps.prepare()
    except (OSError, subprocess.SubprocessError) as exc:
        raise SystemExit("Install and start Docker with Linux containers first.") from exc


@contextmanager
def local_service(folder):
    """Use a separate per-machine package disk with a dedicated QEMU pairing."""
    folder.mkdir(mode=0o700, exist_ok=True)
    if folder.is_symlink() or not folder.is_dir():
        raise SystemExit("Unexpected QEMU application directory")
    disk = folder / "Packages-flat.vmdk"
    if not disk.exists():
        with disk.open("xb") as f:
            f.write(PKG_LABEL)
            f.seek(PAIR_OFFSET)
            f.write(PAIR_LABEL)
            f.truncate(PKG_SECTORS * 512)
    with Listener(("127.0.0.1", 18080), Handler) as server:
        server.network = ipaddress.ip_network("127.0.0.0/8")
        server.key = pair(folder)
        server.desktop = linux_apps.Desktop(server.key)
        loop = threading.Thread(target=server.serve_forever, daemon=True)
        loop.start()
        try:
            yield disk
        finally:
            server.shutdown()
            loop.join()
            server.desktop.stop()


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--worker":
        worker(sys.argv[2].encode("ascii"))
        return
    if len(sys.argv) == 3 and sys.argv[1] == "--update-app":
        name = sys.argv[2]
        if name not in linux_apps.NAMES:
            raise SystemExit("Expected an application in the local catalog")
        linux_apps.prepare()
        linux_apps.install(name)
        return
    if sys.argv[1:] == ["--prepare-linux-apps"]:
        linux_apps.prepare()
        return
    if len(sys.argv) > 2 and sys.argv[1] == "--qemu-linux-apps":
        prepare_if_needed()
        with local_service(HERE / "linux-apps-data") as disk:
            raise SystemExit(subprocess.call([*sys.argv[2:], "-drive",
                             f"file={disk},format=raw,if=ide,index=1"]))
    if sys.argv[1:] not in ([], ["--linux-apps"]):
        raise SystemExit("Usage: python3 vmware-packages.py [--linux-apps | --prepare-linux-apps | --update-app NAME]")
    addr = vmnet()
    enabled = len(sys.argv) == 2
    if enabled:
        prepare_if_needed()
    with Listener((str(addr.ip), 18080), Handler) as server:
        server.network = addr.network
        server.key = pair(HERE)
        server.desktop = linux_apps.Desktop(server.key) if enabled else None
        print(f"Usherb VMnet8 package bridge on {addr.ip}:18080. Start the VM now. Ctrl+C to stop.",
              flush=True)
        if enabled:
            print("Linux apps enabled. Use a private VMnet8 only. Display and input are not encrypted.",
                  flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            if enabled:
                server.desktop.stop()


if __name__ == "__main__":
    main()
