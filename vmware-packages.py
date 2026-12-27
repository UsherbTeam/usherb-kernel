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

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "host"))
from vmware import PAIR_OFFSET, PAIR_LABEL, PKG_LABEL, PKG_SECTORS
from serve import REQUEST, FALLBACK, TIMEOUT, download_error

HEADER = re.compile(rb"GET /v2/([0-9a-f]{64})/([0-9a-f]{32})(/v1/[^ ]+) HTTP/1\.0\r\n")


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


def respond(src, dst, key, connection=None):
    line = src.readline(256)
    m = HEADER.fullmatch(line)
    if not m:
        return
    mac, nonce, path = m.groups()
    req = nonce + path
    if not hmac.compare_digest(mac.decode(), hmac.new(key, b"request:" + req, "sha256").hexdigest()):
        return
    if not REQUEST.fullmatch(b"GET " + path + b" HTTP/1.0\r\n"):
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
            respond(self.rfile, self.wfile, self.server.key, self.connection)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--worker":
        worker(sys.argv[2].encode("ascii"))
        return
    if len(sys.argv) != 1:
        raise SystemExit("Usage: python3 vmware-packages.py")
    addr = vmnet()
    with socketserver.TCPServer((str(addr.ip), 18080), Handler) as server:
        server.network = addr.network
        server.key = pair(HERE)
        print(f"Usherb VMnet8 package bridge on {addr.ip}:18080. Start the VM now. Ctrl+C to stop.",
              flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
