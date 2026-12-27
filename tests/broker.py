#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline regression tests for the QEMU package broker and disk initializer."""
import hashlib
import io
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest

BROKER = Path(__file__).resolve().parents[1] / "host" / "serve.py"
MAGIC = b"USHERB-PKG-1".ljust(16, b"\0")
SIZE = (24 << 20) + 512
GET = b"GET /v1/apt/probe HTTP/1.0\r\n"
# Synthetic ELF identification and binary payload. No guest program is run.
PAYLOAD = (b"\x7fELF\x02\x01\x01".ljust(16, b"\0") + b"\x02\x00\x3e\x00"
           + bytes(range(256)))

# The isolated PATH contains only these stand-ins. Even an unexpected command
# is logged. Stub output deliberately exercises stdout/stderr separation.
TOOL = r"""
from pathlib import Path
import sys

tool = Path(sys.argv[0])
with (tool.parent / "calls").open("a") as log:
    print(tool.name, file=log)
print("diagnostic on stderr", file=sys.stderr)
if tool.name == "apt-get":
    print("download progress on stdout")
    Path("probe.deb").touch()
elif tool.name == "dpkg-deb" and sys.argv[1] == "-f":
    print({"Package": "probe", "Architecture": "amd64", "Version": "1.0"}[sys.argv[-1]])
elif tool.name == "dpkg-deb" and sys.argv[1] == "--fsys-tarfile":
    sys.stdout.buffer.write((tool.parent / "fixture.tar").read_bytes())
else:
    raise SystemExit(1)
"""


class BrokerTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.disk = self.root / "packages.img"
        self.calls = self.root / "calls"
        for name in ("apt-get", "dpkg-deb", "pacman", "curl", "zstd"):
            tool = self.root / name
            tool.write_text(f"#!{sys.executable}\n" + TOOL)
            tool.chmod(0o700)

    def invoke(self, *args, data=b""):
        return subprocess.run(
            [sys.executable, "-B", str(BROKER), *args], input=data, capture_output=True,
            cwd=self.root, env={"PATH": str(self.root), "TMPDIR": str(self.root)},
            timeout=10,
        )

    def response(self, request):
        result = self.invoke(data=request)
        self.assertEqual(result.returncode, 0, result.stderr)
        head, sep, body = result.stdout.partition(b"\r\n\r\n")
        self.assertEqual(sep, b"\r\n\r\n")
        lines = head.split(b"\r\n")
        self.assertEqual(lines[0], b"HTTP/1.0 200 OK")
        self.assertIn(b"Content-Type: application/octet-stream", lines)
        lengths = [x for x in lines if x.lower().startswith(b"content-length:")]
        self.assertEqual(lengths, [b"Content-Length: %d" % len(body)])
        return body

    def test_bad_requests_never_run_a_tool(self):
        for request in (
            b"POST /v1/apt/probe HTTP/1.0\r\n\r\n",
            b"GET /v1/unknown/probe HTTP/1.0\r\n\r\n",
            b"GET /v1/apt/bad/name HTTP/1.0\r\n\r\n",
            b"GET /v1/pacman/-option HTTP/1.0\r\n\r\n",
            b"GET /v1/apt/" + b"x" * 64 + b" HTTP/1.0\r\n\r\n",
            GET, GET + b"Host: unfinished\n\r\n",
            GET + b"Host: " + b"x" * 512 + b"\r\n\r\n",
            GET + b"X: value\r\n" * 25 + b"\r\n",
        ):
            with self.subTest(request=request[:70]):
                self.assertTrue(self.response(request).startswith(b"ERROR "))
                self.assertFalse(self.calls.exists())

    def test_missing_tool(self):
        (self.root / "dpkg-deb").unlink()
        body = self.response(GET + b"\r\n")
        self.assertIn(b"ERROR Missing dpkg-deb", body)
        self.assertFalse(self.calls.exists())

    def test_only_the_framed_archive_reaches_stdout(self):
        with tarfile.open(self.root / "fixture.tar", "w") as archive:
            entry = tarfile.TarInfo("./usr/bin/probe")
            entry.mode = 0o755
            entry.size = len(PAYLOAD)
            archive.addfile(entry, io.BytesIO(PAYLOAD))
        body = self.response(GET + b"Host: guest\r\n\r\n")
        self.assertEqual(self.calls.read_text().splitlines().count("apt-get"), 1)
        self.assertNotIn(b"download progress", body)
        self.assertNotIn(b"diagnostic on stderr", body)
        with tarfile.open(fileobj=io.BytesIO(body), mode="r:") as archive:
            self.assertEqual(archive.extractfile("usr/bin/probe").read(), PAYLOAD)
            self.assertEqual(archive.extractfile("etc/usherb.packages").read(),
                             b"apt probe 1.0\n")

    @staticmethod
    def snapshot(path):
        stat = path.stat()
        return stat.st_ino, stat.st_mtime_ns, hashlib.sha256(path.read_bytes()).digest()

    def test_init_preserves_existing_payload(self):
        result = self.invoke("--init")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.disk.stat().st_size, SIZE)
        with self.disk.open("r+b") as disk:
            self.assertEqual(disk.read(len(MAGIC)), MAGIC)
            disk.seek(512)
            disk.write(b"installed packages")
        before = self.snapshot(self.disk)
        self.assertEqual(self.invoke("--init").returncode, 0)
        self.assertEqual(self.snapshot(self.disk), before)

    def test_init_refuses_foreign_disks(self):
        for prefix, size in ((MAGIC, 512), (b"foreign disk", SIZE)):
            with self.subTest(size=size):
                with self.disk.open("wb") as disk:
                    disk.write(prefix)
                    disk.truncate(size)
                before = self.snapshot(self.disk)
                self.assertNotEqual(self.invoke("--init").returncode, 0)
                self.assertEqual(self.snapshot(self.disk), before)

    def test_init_refuses_valid_and_dangling_symlinks(self):
        target = self.root / "original.img"
        with target.open("wb") as disk:
            disk.write(MAGIC)
            disk.truncate(SIZE)
        self.disk.symlink_to(target)
        before = self.snapshot(target)
        self.assertNotEqual(self.invoke("--init").returncode, 0)
        self.assertEqual(self.disk.readlink(), target)
        self.assertEqual(self.snapshot(target), before)
        target.unlink()
        self.assertNotEqual(self.invoke("--init").returncode, 0)
        self.assertEqual(self.disk.readlink(), target)
        self.assertFalse(target.exists())


if __name__ == "__main__":
    unittest.main()
