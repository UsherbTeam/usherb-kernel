# SPDX-License-Identifier: GPL-2.0-only
"""Test Steam update policy offline with an Ubuntu executable and a local ZIP."""
import hashlib
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import steam_client as client


class SteamPins(unittest.TestCase):
    @patch("builtins.print")
    def test_digest_and_size(self, _log):
        data = b"archive"
        digest = hashlib.sha256(data).hexdigest()
        with tempfile.TemporaryDirectory() as work, patch.object(client.sp, "run") as curl:
            path = Path(work) / "download"
            path.write_bytes(data)
            curl.return_value.returncode = 0
            self.assertTrue(client.acquire(path, "test.zip", len(data), digest))
            with self.assertRaises(ValueError):
                client.acquire(path, "test.zip", len(data) + 1, digest)
            path.write_bytes(b"changed")
            with self.assertRaises(ValueError):
                client.acquire(path, "test.zip", len(data), digest)
            # Even a previous download with the right hash cannot be reused
            # after an unsuccessful transfer.
            path.write_bytes(data)
            curl.return_value.returncode = 22
            self.assertFalse(client.acquire(path, "test.zip", len(data), digest))

    def collect(self, entries):
        def generate(path, *_):
            with zipfile.ZipFile(path, "w") as archive:
                for name, data in entries:
                    archive.writestr(name, data)
            return True

        with patch.object(client, "ARCHIVES", [("test.zip", 0, "")]), \
             patch.object(client, "acquire", generate), patch("builtins.print"):
            return client.collect()

    def test_exact_member_only(self):
        image = Path("/usr/bin/true").read_bytes()
        digest = hashlib.sha256(image).hexdigest()
        records = self.collect([
            ("../steamrt64/steam", image), ("/steamrt64/steam", image),
            ("unrelated/steam", image), ("steamrt64/steam.sh", image),
            (r"steamrt64\steam", image),
        ])
        self.assertEqual(records, [("amd64", "steamrt64/steam", len(image), digest)])

    def test_ambiguous_or_invalid(self):
        image = Path("/usr/bin/true").read_bytes()
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            self.collect([("steamrt64/steam", image), (r"steamrt64\steam", image)])
        with self.assertRaisesRegex(ValueError, "ELF"):
            self.collect([("steamrt64/steam", bytes(64))])

    def test_runtime_logger(self):
        image = Path("/usr/bin/true").read_bytes()
        name = "steamrt64/pv-runtime/steam-runtime-steamrt/pressure-vessel/"
        target = name + "libexec/steam-runtime-tools-0/srt-logger"
        records = self.collect([
            (name + "bin/srt-logger", b"../libexec/steam-runtime-tools-0/srt-logger"),
            (name + "libexec/srt-logger", image),
            (target, image),
        ])
        self.assertEqual(records, [("amd64", target, len(image), hashlib.sha256(image).hexdigest())])
        self.assertEqual(self.collect([(name + "bin/srt-logger", image)]), [])
        self.assertEqual(self.collect([(target, b"#!/bin/bash\n" + bytes(64))]), [])

    def test_container_service_helpers(self):
        image = Path("/usr/bin/true").read_bytes()
        digest = hashlib.sha256(image).hexdigest()
        pv = "steamrt64/pv-runtime/steam-runtime-steamrt/pressure-vessel/"
        libexec = pv + "libexec/steam-runtime-tools-0/"
        for program in ("srt-client-container", "x86_64-linux-gnu-srt-launcher-service",
                        "x86_64-linux-gnu-exec"):
            name = libexec + program
            self.assertEqual(self.collect([(name, image)]), [("amd64", name, len(image), digest)])
            link = zipfile.ZipInfo(name)
            link.external_attr = 0o120777 << 16
            self.assertEqual(self.collect([(link, image)]), [])
            self.assertEqual(self.collect([(name, b"#!/bin/bash\n" + bytes(64))]), [])
            self.assertEqual(self.collect([(pv + "bin/" + program, image)]), [])
            self.assertEqual(self.collect([(libexec + "other/" + program, image)]), [])
            wrong = bytearray(image)
            wrong[18:20] = (3).to_bytes(2, "little")
            with self.assertRaisesRegex(ValueError, "amd64"):
                self.collect([(name, wrong)])
            loader = b"/lib64/ld-linux-x86-64.so.2"
            self.assertIn(loader, image)
            bad_loader = image.replace(loader, b"/tmp64/ld-linux-x86-64.so.2")
            self.assertEqual(self.collect([(name, bad_loader)]), [])
        for other in ("exec", "i386-linux-gnu-exec", "x86_64-linux-gnu-exec.extra"):
            self.assertEqual(self.collect([(libexec + other, image)]), [])
        self.assertEqual(self.collect([(pv + "bin/steam-runtime-launcher-service", image)]), [])

    def test_webhelper_size(self):
        image = Path("/usr/bin/true").read_bytes().ljust(24 << 20, b"\0")
        name = "steamrt64/steamwebhelper"
        digest = hashlib.sha256(image).hexdigest()
        self.assertEqual(self.collect([(name, image)]), [("amd64", name, len(image), digest)])
        self.assertEqual(self.collect([(name, image + b"\0")]), [])
        self.assertEqual(self.collect([("steamrt64/steam", image)]), [])

    def test_runtime_wrappers(self):
        base = "steamrt64/pv-runtime/steam-runtime-steamrt/"
        for entry in ("run", "_v2-entry-point", "pressure-vessel/bin/pressure-vessel-unruntime"):
            name = base + entry
            script = b"#!/bin/sh\nexit 3\n"
            digest = hashlib.sha256(script).hexdigest()
            self.assertEqual(self.collect([(name, script)]), [("shell", name, len(script), digest)])
            link = zipfile.ZipInfo(name)
            link.external_attr = 0o120777 << 16
            self.assertEqual(self.collect([(link, script)]), [])
            self.assertEqual(self.collect([(name, b"../some-target")]), [])
            self.assertEqual(self.collect([(name, Path("/usr/bin/true").read_bytes())]), [])
            self.assertEqual(self.collect([("unrelated/" + entry, script)]), [])

    def test_shell_snapshots(self):
        name = "steamrt64/steamwebhelper.sh"
        data = b"#!/usr/bin/env bash\nexit 0\n"
        self.assertEqual(self.collect([(name, data)]),
                         [("shell", name, len(data), hashlib.sha256(data).hexdigest())])
        for bad in (b"#!/bin/unknown\n", data + b"\0", data + b"echo $BASH_SOURCE\n",
                    data + b"#" * 65536):
            self.assertEqual(self.collect([(name, bad)]), [])

    @patch("builtins.print")
    def test_approval_capacity(self, _log):
        for abi in ("amd64", "i386", "shell"):
            key = client.SHARE + "approved-" + abi

            def volume():
                # add_client installs its own test script digest.
                files = {"/usr/bin/steam-probe": b"launcher"}
                if abi != "shell":
                    files[key] = b"a" * 64
                return SimpleNamespace(files=files)

            count = 48 - (1 if abi == "shell" else 2)
            records = [(abi, f"fixture-{i}", 64, hashlib.sha256(bytes([i])).hexdigest())
                       for i in range(count)]
            records.append(records[0])  # One digest shared by two releases.
            with patch.object(client, "collect", return_value=records):
                exact = volume()
                client.add_client(exact)
                self.assertEqual(len(exact.files[key]), 48 * 32)
                records.append((abi, "overflow", 64, "ff" * 32))
                with self.assertRaisesRegex(ValueError, "allowlist length"):
                    client.add_client(volume())

    def test_volume_contains_only_metadata(self):
        original = b"a" * 64
        volume = SimpleNamespace(files={
            client.SHARE + "approved-i386": original,
            "/usr/bin/steam-probe": b"guest launcher",
        })
        records = [
            ("i386", "ubuntu12_32/steam", 123, "12" * 32),
            ("amd64", "steamrt64/steam", 456, "34" * 32),
            ("amd64", "steamrt64/steamwebhelper", 789, "56" * 32),
            ("shell", "steamrt64/steamwebhelper.sh", 24, "78" * 32),
        ]
        with patch.object(client, "collect", return_value=records):
            client.add_client(volume)
        self.assertEqual(volume.files[client.SHARE + "approved-i386"], original + b"\x12" * 32)
        self.assertEqual(volume.files[client.SHARE + "approved-amd64"], b"\x34" * 32 + b"\x56" * 32)
        self.assertEqual(volume.files[client.SHARE + "approved-shell"],
                         hashlib.sha256(client.TEST_SCRIPT).digest() + b"\x78" * 32)
        self.assertEqual(volume.files[client.SHARE + "steam.clients"],
                         b"ubuntu12_32/steam 123 " + b"12" * 32 + b"\n" +
                         b"steamrt64/steam 456 " + b"34" * 32 + b"\n")
        self.assertEqual(volume.files["/usr/bin/steam"], volume.files["/usr/bin/steam-probe"])


if __name__ == "__main__":
    unittest.main()
