# SPDX-License-Identifier: GPL-2.0-only
"""Offline provider tests. No real manager, network, or downloaded code."""
import io
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import providers as hints


def tar(records, compressed=False):
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w:gz" if compressed else "w") as archive:
        for name, text in records:
            entry = tarfile.TarInfo(name)
            raw = text.encode("utf-8")
            entry.size = len(raw)
            archive.addfile(entry, io.BytesIO(raw))
    return data.getvalue()


def deb(deps, arch="amd64"):
    return f"Package: probe\nArchitecture: {arch}\nDepends: {deps}\n".encode()


def arch(fields, name="probe"):
    return tar([(".PKGINFO", f"pkgname = {name}\narch = x86_64\n{fields}\n")])


class ProviderTests(unittest.TestCase):
    def test_deb_fields_alternatives_and_abi(self):
        p = hints.Providers("apt")
        metadata = deb("libcurl4:amd64 (>= 7.0) | libcurl4t64, libpopt0:any,\n"
                       " libx11-6, libstdc++6, libusb-1.0-0, libzstd1") + b"Pre-Depends: libfoo2\n"
        with patch.object(hints, "output", return_value=metadata) as query:
            self.assertTrue(p.record("example.deb"))
            self.assertEqual(p.candidates("libcurl.so.4"), ("libcurl4t64", "libcurl4"))
            self.assertEqual(p.candidates("libpopt.so.0"), ("libpopt0",))
            self.assertEqual(p.candidates("libX11.so.6"), ("libx11-6",))
            self.assertEqual(p.candidates("libstdc++.so.6"), ("libstdc++6",))
            self.assertEqual(p.candidates("libusb-1.0.so.0"), ("libusb-1.0-0",))
            self.assertEqual(p.candidates("libfoo.so.2"), ("libfoo2",))
            self.assertEqual(p.candidates("libcurl.so.5"), ())
            self.assertEqual(p.candidates("libunknown.so.1"), ())
            query.assert_called_once_with("dpkg-deb", "-f", Path("example.deb").absolute(),
                                          "Package", "Architecture", "Depends", "Pre-Depends")

    def test_only_safe_verified_hints_survive(self):
        p = hints.Providers("apt")
        with patch.object(hints, "output", side_effect=[
                deb("libfoo1", "i386"), deb("libfoo1:i386, libfoo1;other, ../libfoo1, "
                                           "libfoo1 bad, libfoo12, libfoo1-dev, libc6"),
                FileNotFoundError(), deb("libfoo1")]):
            self.assertFalse(p.record("other.deb"))
            self.assertTrue(p.record("root.deb"))
            self.assertFalse(p.record("bad.deb"))
            self.assertEqual(p.candidates("libfoo.so.1"), ())
            self.assertTrue(p.record("provider.deb"))
            self.assertEqual(p.candidates("libfoo.so.1"), ("libfoo1",))
        for bad in (None, b"libfoo.so.1", "libc.so.6", "../libfoo.so.1", "-libfoo.so.1",
                    "libfoo.so.1\n", "libfoo.so.1 arg", "libfoo.so.1;bad", "libfoo.so." + "1"*128):
            self.assertEqual(p.candidates(bad), ())
        with self.assertRaises(ValueError):
            hints.Providers("other")

    def test_arch_dependencies_and_provides_without_sync_db(self):
        p = hints.Providers("pacman")
        info = arch("depend = popt>=1.19\ndepend = curl\noptdepend = notused\n"
                    "provides = libsample.so=3-64\nprovides = lib:libother.so.2\n"
                    "provides = libwrong.so=2-32\nprovides = lib32:libwrong.so.2")
        with patch.object(hints, "output", side_effect=[info, FileNotFoundError()]) as query:
            self.assertTrue(p.record("root.pkg.tar.zst"))
            self.assertEqual(p.candidates("libpopt.so.0"), ("popt",))
            self.assertEqual(p.candidates("libcurl.so.4"), ("curl",))
            self.assertEqual(p.candidates("libsample.so.3"), ("probe",))
            self.assertEqual(p.candidates("libother.so.2"), ("probe",))
            self.assertEqual(p.candidates("libwrong.so.2"), ())
            self.assertEqual(p.candidates("libnotused.so.1"), ())
            self.assertEqual(query.call_count, 2)

    def test_local_sync_exact_providers_are_prioritized_and_bounded(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work) / "sync"
            folder.mkdir()
            entries = []
            for name, abi in (("bad/name", "x86_64"), ("foreign", "i686"), ("alternate", "x86_64"),
                              ("declared", "x86_64"), ("three", "x86_64"),
                              ("four", "x86_64"), ("five", "x86_64")):
                record = (f"%NAME%\n{name}\n\n%ARCH%\n{abi}\n\n"
                          "%PROVIDES%\nlibcomplex.so=12-64\nlib:libother.so.1\n")
                entries.append((name + "-1.0-1/desc", record))
            (folder / "core.db").write_bytes(tar(entries, compressed=True))
            p = hints.Providers("pacman")
            with patch.object(hints, "output", side_effect=[
                    arch("depend = declared\ndepend = libcomplex.so=12-64"),
                    work.encode(), b"../ignored\nmissing\ncore\n"]) as query:
                self.assertTrue(p.record("root.pkg.tar.zst"))
                expected = ("declared", "alternate", "three", "four")
                self.assertEqual(p.candidates("libcomplex.so.12"), expected)
                self.assertEqual(p.candidates("libcomplex.so.11"), ())
                self.assertEqual(p.candidates("libother.so.1"), expected)
                self.assertEqual(query.call_count, 3)

    def test_quotas_and_invalid_archive(self):
        p = hints.Providers("pacman")
        with patch.object(hints, "output", return_value=b"not a tar") as query, \
                patch.object(hints, "MAX_RECORDS", 1):
            self.assertFalse(p.record("broken.pkg.tar.zst"))
            self.assertFalse(p.record("extra.pkg.tar.zst"))
            self.assertEqual(query.call_count, 1)
        p = hints.Providers("apt")
        with patch.object(hints, "output", return_value=deb("libfoo1, libbar1")), \
                patch.object(hints, "MAX_HINTS", 1):
            self.assertFalse(p.record("oversized.deb"))
            self.assertEqual(p.candidates("libfoo.so.1"), ())


if __name__ == "__main__":
    unittest.main()
