# SPDX-License-Identifier: GPL-2.0-only
"""Offline package import tests. Synthetic payloads are never executed."""
import hashlib
import io
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import dependencies
import packages
import serve


SCRIPT = b"#!/usr/bin/env bash\nprintf 'Hello from a guest script\\n'\n"
PROGRAM = "usr/bin/neofetch"
META = b"pkgname = neofetch\npkgver = 7.1.0-1\narch = any\n"


def archive(program=SCRIPT, *, metadata=META, mode=0o755, path=PROGRAM):
    body = io.BytesIO()
    with tarfile.open(fileobj=body, mode="w") as tar:
        if metadata:
            info = tarfile.TarInfo(".PKGINFO")
            info.size = len(metadata)
            tar.addfile(info, io.BytesIO(metadata))
        info = tarfile.TarInfo(path)
        info.mode = mode
        info.size = len(program)
        tar.addfile(info, io.BytesIO(program))
    return body.getvalue()


class Scripts(unittest.TestCase):
    def pacman(self, payload, *, arch="any", digest=None):
        """Use an in-memory tar in place of zstd output and a pinned mirror hash."""
        if digest is None:
            digest = hashlib.sha256(payload).hexdigest()
        record = f"neofetch|7.1.0-1|extra|https://mirror.invalid/pkg.tar.zst|{arch}|{digest}"

        def curl(args, **kwargs):
            self.assertEqual(args[0], "curl")
            Path(args[args.index("-o") + 1]).write_bytes(payload)

        with tempfile.TemporaryDirectory() as work, \
             patch.object(packages.shutil, "which", return_value="/usr/bin/test"), \
             patch.object(packages, "command", return_value=record), \
             patch.object(packages.sp, "run", side_effect=curl), \
             patch.object(packages.sp, "Popen") as popen:
            stream = popen.return_value.__enter__.return_value
            stream.stdout = io.BytesIO(payload)
            stream.wait.return_value = 0
            delta = packages.download_delta("pacman", "neofetch", Path(work))
            popen.assert_called_once()
            self.assertEqual(popen.call_args.args[0][:3], ["zstd", "-dc", "--"])
            return delta

    def test_fallback_does_not_bypass_integrity_or_explicit_config(self):
        import archmirror
        import os
        import subprocess
        cached = Path("test.pkg.tar.zst")
        with patch.dict(os.environ, {"USHERB_PACMAN_CONFIG": ""}), \
             patch.object(packages.shutil, "which", return_value="/usr/bin/test"), \
             patch.object(packages, "fetch_configured") as configured, \
             patch.object(archmirror, "fetch", return_value=(cached, "7.1", "any")) as mirror:
            configured.side_effect = ValueError("Pacman archive checksum mismatch")
            with self.assertRaisesRegex(ValueError, "checksum"):
                packages.fetch("pacman", "neofetch", Path("."))
            mirror.assert_not_called()
            configured.side_effect = subprocess.CalledProcessError(22, ["curl"])
            with patch.dict(os.environ, {"USHERB_PACMAN_CONFIG": "/pinned.conf"}):
                with self.assertRaises(subprocess.CalledProcessError):
                    packages.fetch("pacman", "neofetch", Path("."))
            mirror.assert_not_called()
            found = packages.fetch("pacman", "neofetch", Path("."))
            self.assertEqual(found, packages.PacmanArchive(cached, "neofetch", "7.1", "any"))
            mirror.assert_called_once()

    def test_pacman_any_roundtrip(self):
        delta = self.pacman(archive())
        with tarfile.open(fileobj=io.BytesIO(delta), mode="r:") as tar:
            self.assertEqual(tar.extractfile(PROGRAM).read(), SCRIPT)
            self.assertEqual(tar.getmember(PROGRAM).mode, 0o555)
            self.assertEqual(tar.extractfile(packages.MANIFEST).read(),
                             b"pacman neofetch 7.1.0-1\n")

    def test_index_must_match_archive(self):
        for old, new in ((b"any", b"x86_64"), (b"7.1.0-1", b"7.1.0-2"),
                         (b"neofetch", b"different")):
            with self.subTest(field=old), self.assertRaisesRegex(ValueError, "match index"):
                self.pacman(archive(metadata=META.replace(old, new)))
        with self.assertRaisesRegex(ValueError, "Invalid Pacman metadata"):
            self.pacman(archive(metadata=META + b"arch = any\n"))
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            self.pacman(archive(), digest="0" * 64)
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            self.pacman(archive(), digest="invalid")
        with self.assertRaisesRegex(ValueError, "architecture"):
            self.pacman(archive(), arch="aarch64")

    def test_pacman_sync_record_fallback(self):
        data = archive()
        digest = hashlib.sha256(data).hexdigest()
        with patch.object(packages, "pacman_record", return_value=("any", digest)):
            self.pacman(data, arch="%a", digest="%h")
            with self.assertRaisesRegex(ValueError, "Invalid Pacman metadata"):
                self.pacman(data, arch="x86_64", digest="%h")
            with self.assertRaisesRegex(ValueError, "Invalid Pacman metadata"):
                self.pacman(data, arch="%a", digest="0" * 64)

    def test_debian_all_and_short_scripts(self):
        for line in (b"#!/usr/bin/env bash", b"#!/usr/bin/env sh",
                     b"#!/usr/bin/bash", b"#!/bin/bash", b"#!/usr/bin/sh", b"#!/bin/sh"):
            data = line + b"\n:\n"
            with self.subTest(line=line), \
                 patch.object(packages, "command", side_effect=["neofetch", "7.1", "all"]), \
                 patch.object(packages.sp, "Popen") as popen:
                stream = popen.return_value.__enter__.return_value
                stream.stdout = io.BytesIO(archive(data, metadata=None))
                stream.wait.return_value = 0
                manager, _, _, files = packages.read_package(Path("example.deb"))
                self.assertEqual(manager, "apt")
                self.assertEqual(files, {PROGRAM: (True, data)})
                self.assertEqual(dependencies.resolve("apt", files, self.fail), [])

    def test_scripts_only_in_approved_paths(self):
        for options in ({"mode": 0o644}, {"path": "etc/example"}, {"path": "usr/bin/bash"},
                        {"path": "usr/bin/../example"}, {"path": "usr/lib/libdemo.so.1"}):
            with self.subTest(options=options), self.assertRaisesRegex(ValueError, "no supported"):
                self.pacman(archive(**options))

    def test_only_exact_shebangs_bypass_elf_parsing(self):
        for bad in (b"#!/bin/bash -x\n", b"#!/bin/sh\r\n", b"#!/bin/sh",
                    b"#!/usr/bin/env -S bash\n", b"#!/usr/bin/perl\n", SCRIPT + b"\0",
                    SCRIPT + b"x" * (1 << 20)):
            with self.subTest(prefix=bad[:20]):
                with self.assertRaisesRegex(ValueError, "no supported"):
                    self.pacman(archive(bad))
                with self.assertRaisesRegex(ValueError, "ELF dependency"):
                    dependencies.resolve("apt", {PROGRAM: (True, bad)}, self.fail)
        with self.assertRaisesRegex(ValueError, "ELF dependency"):
            dependencies.resolve("pacman", {PROGRAM: (True, SCRIPT),
                                             "bin/bad": (True, b"bad")}, self.fail)
        with self.assertRaisesRegex(ValueError, "architecture-independent"):
            self.pacman(archive(b"\x7fELF" + bytes(60)))

    def test_missing_libraries_are_sanitized(self):
        names = ["libdemo.so.1", "/home/private/libbad.so", "libx.so\nprivate",
                 "lib" + "x" * 128 + ".so", "liba.so.2", "libb.so.2", "libc.so.2"]
        with patch.object(serve.signal, "alarm"), patch.object(serve.shutil, "which", return_value=True), \
             patch.object(packages, "download_delta", side_effect=dependencies.MissingLibraries(names)):
            msg = serve.request(io.BytesIO(b"GET /v1/apt/probe HTTP/1.0\r\n\r\n"))
        self.assertIn(b"libdemo.so.1", msg)
        self.assertNotIn(b"private", msg)
        self.assertNotIn(b"libc.so.2", msg)
        self.assertRegex(msg, rb"\AERROR [ -~]+\Z")
        self.assertLess(len(msg), 256)
        self.assertNotIn(b"libprivate", serve.download_error(
            ValueError("Unresolved shared library: libprivate.so.1")))


if __name__ == "__main__":
    unittest.main()
