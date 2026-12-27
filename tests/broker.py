#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline regression tests for the QEMU package broker and disk initializer."""
import hashlib
import io
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest

BROKER = Path(__file__).resolve().parents[1] / "host" / "serve.py"
MAGIC = b"USHERB-PKG-2".ljust(16, b"\0")
SIZE = (64 << 20) + 512
GET = b"GET /v1/apt/probe HTTP/1.0\r\n"
PACMAN = b"GET /v1/pacman/probe HTTP/1.0\r\n\r\n"
# Synthetic ELF identification and binary payload. No guest program is run.
PAYLOAD = (struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\x02\x01\x01", 2, 62, 1,
                       0x400000, 64, 0, 0, 64, 56, 1, 0, 0, 0)
           + struct.pack("<IIQQQQQQ", 1, 5, 0, 0x400000, 0, 376, 376, 4096)
           + bytes(range(256)))

# The isolated PATH contains only these stand-ins. Even an unexpected command
# is logged. Stub output deliberately exercises stdout/stderr separation.
TOOL = r"""
from pathlib import Path
import sys

tool = Path(sys.argv[0])
with (tool.parent / "calls").open("a") as log:
    print(tool.name, file=log)
print("diagnostic on stderr: private-token", file=sys.stderr)
if tool.name == "apt-get":
    print("download progress on stdout")
    Path("probe.deb").write_bytes(b"opaque-archive\x00")
elif tool.name == "dpkg-deb" and sys.argv[1] == "-f":
    print({"Package": "probe", "Architecture": "amd64", "Version": "1.0"}[sys.argv[-1]])
elif tool.name == "dpkg-deb" and sys.argv[1] == "--fsys-tarfile":
    sys.stdout.buffer.write((tool.parent / "fixture.tar").read_bytes())
elif tool.name == "pacman":
    mode = (tool.parent / "mode").read_text()
    if mode == "exit":
        raise SystemExit(1)
    scheme = "http" if mode == "http" else "https"
    url = f"{scheme}://mirror.invalid/private-token/probe.pkg.tar.zst"
    print(f"probe|1.0|core|{url}|x86_64|" + "0" * 64)
elif tool.name == "curl":
    if (tool.parent / "mode").read_text() == "stale":
        raise SystemExit(22)
    Path(sys.argv[sys.argv.index("-o") + 1]).write_bytes(b"bad checksum")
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
            cwd=self.root, env={"PATH": str(self.root), "TMPDIR": str(self.root),
                                 "USHERB_PACMAN_CONFIG": str(self.root / "pacman.conf")},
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
        if body.startswith(b"ERROR "):
            self.check_error(body)
        return body

    def check_error(self, body):
        self.assertRegex(body, rb"\AERROR [ -~]+\Z")
        self.assertLess(len(body), 256)
        for private in (b"private-token", b"mirror.invalid", b"://", str(self.root).encode()):
            self.assertNotIn(private, body)

    def test_bad_requests_never_run_a_tool(self):
        for request in (
            b"POST /v1/apt/probe HTTP/1.0\r\n\r\n",
            b"GET /v1/unknown/probe HTTP/1.0\r\n\r\n",
            b"GET /v1/apt/bad/name HTTP/1.0\r\n\r\n",
            b"GET /v1/pacman/-option HTTP/1.0\r\n\r\n",
            b"GET /v1/apt/" + b"x" * 64 + b" HTTP/1.0\r\n\r\n",
            GET, GET + b"Host: unfinished\n\r\n",
            GET + b"missing-colon\r\n\r\n",
            GET + b"Bad Header: x\r\n\r\n",
            GET + b"Host: test\x00host\r\n\r\n",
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

    def test_invalid_name_and_no_zstd_binary(self):
        bad = PACMAN.replace(b"/probe ", b"/bad:name ")
        self.assertIn(b"Invalid package name", self.response(bad))
        (self.root / "zstd").unlink()
        (self.root / "mode").write_text("checksum")
        self.assertIn(b"checksum mismatch", self.response(PACMAN))

    def test_pacman_failures_are_distinct_and_private(self):
        for mode, expected in (("checksum", b"checksum mismatch"), ("http", b"HTTPS"),
                               ("stale", b"mirror"), ("exit", b"Pacman")):
            with self.subTest(mode=mode):
                (self.root / "mode").write_text(mode)
                self.calls.write_text("")
                body = self.response(PACMAN)
                self.assertTrue(body.startswith(b"ERROR "))
                self.assertIn(expected, body)
                ran = self.calls.read_text().splitlines()
                self.assertIn("pacman", ran)
                self.assertNotIn("zstd", ran)
                self.assertEqual("curl" in ran, mode in ("checksum", "stale"))

    def test_error_mapping_keeps_host_details_private(self):
        classify = runpy.run_path(str(BROKER))["download_error"]
        private = f" https://mirror.invalid/private-token {self.root}\n"
        for reason, expected in (
            ("Unsupported Arch Python layout", b"Python layout"),
            ("Missing Python standard library", b"standard library"),
            ("Python runtime too large", b"too large"),
            ("Python requires a newer glibc", b"newer glibc"),
            ("Pacman database unavailable", b"database unavailable"),
            ("Invalid package metadata", b"metadata"),
            ("Downloaded package does not match request", b"name mismatch"),
            ("Package delta exceeds 12 MiB", b"size limit"),
            ("unclassified host exception", b"import failed"),
        ):
            with self.subTest(reason=reason):
                body = classify(ValueError(reason + private))
                self.check_error(body)
                self.assertIn(expected, body)
        for exc, expected in (
            (ValueError(private + ": no supported ELF files"), b"ELF"),
            (FileNotFoundError(2, private, "private-token.db"), b"database"),
            (subprocess.CalledProcessError(100, ["apt-get", private], stderr=private), b"APT"),
            (RuntimeError(private), b"import failed"),
        ):
            with self.subTest(error=type(exc).__name__):
                body = classify(exc)
                self.check_error(body)
                self.assertIn(expected, body)

    def test_opaque_download_never_installs_or_unpacks(self):
        body = self.response(b"GET /v1/cache/apt/probe HTTP/1.0\r\n\r\n")
        with tarfile.open(fileobj=io.BytesIO(body), mode="r:") as archive:
            self.assertEqual(archive.getnames(), ["var/cache/usherb/probe.deb"])
            item = archive.getmembers()[0]
            self.assertEqual(item.mode, 0o444)
            self.assertEqual(archive.extractfile(item).read(), b"opaque-archive\x00")
        self.check_error(self.response(b"GET /v1/cache/apt/../probe HTTP/1.0\r\n\r\n"))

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

    def test_init_preserves_legacy_disk(self):
        with self.disk.open("wb") as disk:
            disk.write(b"USHERB-PKG-1".ljust(16, b"\0"))
            disk.truncate((24 << 20) + 512)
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
