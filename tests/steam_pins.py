# SPDX-License-Identifier: GPL-2.0-only
"""Test Steam update policy offline with an Ubuntu executable and a local ZIP."""
import hashlib
from pathlib import Path
import subprocess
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

    def collect(self, entries, pin=None):
        def generate(path, *_):
            with zipfile.ZipFile(path, "w") as archive:
                for name, data in entries:
                    archive.writestr(name, data)
            return True

        with patch.object(client, "ARCHIVES", [pin or ("test.zip", 0, "")]), \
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

    def test_capture_helpers(self):
        # Use real, local ELF headers and PT_INTERP, without requiring
        # multilib libc, any Steam files, network access or guest execution.
        prefix = ("steamrt64/pv-runtime/steam-runtime-steamrt/pressure-vessel/"
                  "libexec/steam-runtime-tools-0/")
        helpers = (
            ("x86_64-linux-gnu", "amd64", "--64", "elf_x86_64", "/lib64/ld-linux-x86-64.so.2"),
            ("i386-linux-gnu", "i386", "--32", "elf_i386", "/lib/ld-linux.so.2"),
        )
        entries = []
        expected = []
        with tempfile.TemporaryDirectory() as work:
            for triplet, arch, bits, emulation, loader in helpers:
                name = prefix + triplet + "-capsule-capture-libs"
                obj = Path(work) / "fixture.o"
                exe = Path(work) / "fixture"
                subprocess.run(["as", bits, "-o", obj, "-"], check=True,
                               input=b".text\n.globl _start\n_start: ud2\n")
                subprocess.run(["ld", "-m", emulation, "-pie", "--dynamic-linker", loader,
                                "-o", exe, obj], check=True)
                image = exe.read_bytes()
                variant = "ubuntu12_" + bits[2:] + "/vulkandriverquery"
                self.assertEqual(self.collect([(variant, image)]),
                                 [(arch, variant, len(image), hashlib.sha256(image).hexdigest())])
                opposite = "ubuntu12_" + ("32" if bits == "--64" else "64") + "/vulkandriverquery"
                self.assertEqual(self.collect([(opposite, image), (variant + ".bak", image)]), [])
                # The stable steamrt64 archive may supply only its four
                # graphics probes. Even an otherwise valid executable with
                # a different role may not be learned from this ZIP.
                self.assertIn(client.GRAPHICS_ARCHIVE, client.ARCHIVES)
                gl = variant.replace("vulkandriverquery", "gldriverquery")
                probe_entries = [(variant, image), (gl, image), (opposite, image),
                                 (name, image), (variant + ".bak", image),
                                 ("steamrt64/steam", image)]
                self.assertEqual(self.collect(probe_entries, client.GRAPHICS_ARCHIVE),
                                 [(arch, n, len(image), hashlib.sha256(image).hexdigest())
                                  for n in (gl, variant)])
                entries.append((name, image))
                expected.append((arch, name, len(image), hashlib.sha256(image).hexdigest()))
                self.assertIn(loader.encode(), image)
                bad_loader = image.replace(loader.encode(), ("/bad" + loader[4:]).encode())
                self.assertEqual(self.collect([(name, bad_loader)]), [])
                self.assertEqual(self.collect([(name, bytes(80))]), [])
                relocatable = image[:16] + b"\x01\x00" + image[18:]
                self.assertEqual(self.collect([(name, relocatable)]), [])
                self.assertEqual(self.collect([(name + ".bak", image)]), [])
                self.assertEqual(self.collect([(prefix + "other/" + name.rsplit("/", 1)[1], image)]), [])
                link = zipfile.ZipInfo(name)
                link.external_attr = 0o120777 << 16
                self.assertEqual(self.collect([(link, image)]), [])
        self.assertEqual(self.collect(entries), sorted(expected))
        self.assertEqual(self.collect([(entries[0][0], entries[1][1]),
                                       (entries[1][0], entries[0][1])]), [])
        self.assertEqual(self.collect([(prefix + "capsule-capture-libs", entries[0][1])]), [])

    @patch("builtins.print")
    def test_missing_capture_pins(self, _log):
        # Neither an absent ZIP member nor a failed archive transfer may
        # add a fallback approval for either ABI.
        self.assertEqual(self.collect([]), [])
        existing = {client.SHARE + "approved-" + arch: b"a" * 32 for arch in ("amd64", "i386")}
        volume = SimpleNamespace(files={**existing, "/usr/bin/steam-probe": b"launcher"})
        with patch.dict(client.os.environ, {"USHERB_SRT_AUDIT": "0"}), \
             patch.object(client, "acquire", return_value=False):
            client.add_client(volume)
        for key, original in existing.items():
            self.assertEqual(volume.files[key], original)
        self.assertEqual(volume.files[client.SHARE + "steam.clients"], b"")

    def test_runtime_socket_utility(self):
        image = Path("/usr/bin/true").read_bytes()
        pin = next(p for p in client.LD_ROOTS if "_steamrt64." in p[0])
        for path in ("bin/lsof", "libexec/lsof"):
            member = zipfile.ZipInfo(client.LD_ROOTS[pin] + path)
            member.external_attr = 0o100755 << 16
            digest = hashlib.sha256(image).hexdigest()
            self.assertEqual(self.collect([(member, image)], pin),
                             [("rt-lsof", member.filename, len(image), digest)])
            self.assertEqual(self.collect([(member, image)]), [])
            alias = zipfile.ZipInfo(member.filename)
            alias.external_attr = 0o120777 << 16
            self.assertEqual(self.collect([(alias, image)], pin), [])

        for variant, root in client.LD_ROOTS.items():
            if variant != pin:
                self.assertNotIn((variant, root + "libexec/lsof"), client.RT_MEMBERS)
            self.assertNotIn((variant, root + "libexec/unlisted"), client.RT_MEMBERS)

    def test_interpreter_digests(self):
        # Build two non-runnable test DSOs with entry points and SONAMEs.
        # Neither the host nor the guest invokes them.
        root = ("steamrt64/pv-runtime/steam-runtime-steamrt/"
                "steamrt3c_platform_3c.0.20261110.268876/files/lib/")
        targets = (
            ("x86_64-linux-gnu", "amd64", "--64", "elf_x86_64", "/lib64/ld-linux-x86-64.so.2"),
            ("i386-linux-gnu", "i386", "--32", "elf_i386", "/lib/ld-linux.so.2"),
        )
        self.assertEqual(len(client.LD_ARCHIVES), 2)
        pin = next(pin for pin in client.LD_ARCHIVES if "_steamrt64." in pin[0])
        members = []
        expected = []
        packaged = {}
        with tempfile.TemporaryDirectory() as work:
            for triplet, arch, bits, emulation, ld in targets:
                soname = Path(ld).name
                name = root + triplet + "/" + soname
                obj = Path(work) / "ld.o"
                exe = Path(work) / "ld.so"
                subprocess.run(["as", bits, "-o", obj, "-"], check=True,
                               input=b".text\n.globl _start\n_start: ud2\n")
                build = ["ld", "-m", emulation, "-e", "_start", "-soname", soname,
                         "-o", exe, obj]
                subprocess.run(build + ["-shared"], check=True)
                image = exe.read_bytes()
                members.append((name, image))
                expected.append(("ld-" + arch, name, len(image), hashlib.sha256(image).hexdigest()))
                packaged[ld] = image + b"\x00"
                # A PIE with the correct SONAME and an interpreter is
                # still a program. No loader approval can result.
                subprocess.run(build + ["-pie", "--dynamic-linker", ld], check=True)
                wrong = image.replace(soname.encode(), b"x" * len(soname))
                for bad in (exe.read_bytes(), wrong, image[:64], image[:16] + b"\x02\x00" + image[18:],
                            image.ljust((2 << 20) + 1, b"\x00")):
                    self.assertEqual(self.collect([(name, bad)], pin), [])
                link = zipfile.ZipInfo(name)
                link.external_attr = 0o120777 << 16
                self.assertEqual(self.collect([(link, image)], pin), [])
                self.assertEqual(self.collect([(name.replace("/lib/", "/other/"), image)], pin), [])
        self.assertEqual(self.collect(members), [])
        self.assertEqual(self.collect(members, (pin[0], pin[1], "0" * 64)), [])
        self.assertEqual(self.collect([(members[0][0], members[1][1]),
                                       (members[1][0], members[0][1])], pin), [])
        self.assertEqual(self.collect(members, pin), sorted(expected))
        bridge = next(p for p in client.LD_ARCHIVES if "_ubuntu12." in p[0])
        def bridge_name(name):
            return name.replace("20261110.268876", "20260824.257593").rsplit("/", 1)[0] + "/ld-2.31.so"
        older = [(bridge_name(name), data) for name, data in members]
        self.assertEqual(self.collect(older, bridge),
                         sorted((k, bridge_name(n), s, d) for k, n, s, d in expected))
        self.assertEqual(self.collect(older, pin), [])
        self.assertEqual(self.collect(members, bridge), [])

        def add(extra, records):
            volume = SimpleNamespace(files={**extra, "/usr/bin/steam-probe": b"launcher"})
            with patch.object(client, "collect", return_value=records):
                client.add_client(volume)
            return volume.files

        missing = add({}, [])
        ubuntu = add(packaged, [])
        combined = add(packaged, expected * 2)
        for (_, arch, _, _, ld), (_, image) in zip(targets, members):
            key = client.SHARE + "approved-ld-" + arch
            self.assertNotIn(key, missing)
            local_hash = hashlib.sha256(packaged[ld]).digest()
            valve_hash = hashlib.sha256(image).digest()
            self.assertEqual(ubuntu[key], local_hash)
            self.assertEqual(combined[key], b"".join(sorted([local_hash, valve_hash])))
            self.assertNotIn(client.SHARE + "approved-" + arch, combined)
            self.assertEqual(combined[client.SHARE + "steam.clients"], b"")
            with self.assertRaisesRegex(ValueError, "Invalid packaged"):
                add({ld: b"bad"}, [])
            full = [("ld-" + arch, "fixture", 64, f"{i:064x}") for i in range(48)]
            self.assertEqual(len(add({}, full)[key]), 48 * 32)
            with self.assertRaisesRegex(ValueError, "allowlist length"):
                add(packaged, full)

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
