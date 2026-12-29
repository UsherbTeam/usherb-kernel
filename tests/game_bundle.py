# SPDX-License-Identifier: GPL-2.0-only
"""Host-only checks of game ZIP transport. Nothing from a ZIP is executed."""
import binascii
import hashlib
import importlib.util
import io
import os
from pathlib import Path
import stat
import struct
import tempfile
import unittest
from unittest.mock import patch
import zipfile

SOURCE = Path(__file__).resolve().parents[1] / "examples/game_bundle.py"
SPEC = importlib.util.spec_from_file_location("game_bundle_impl", SOURCE)
bundle = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(bundle)


def inert_header(machine=0x8664, flags=2, magic=0x20b):
    """Just enough metadata for validation. No entry point, code or imports."""
    data = bytearray(512)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 60, 64)
    struct.pack_into("<4sHHIIIHHH", data, 64, b"PE\0\0", machine, 1, 0, 0, 0, 240, flags, magic)
    return bytes(data)


class GameBundle(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.common = self.root / "common"
        self.game = self.common / "Game folder"
        self.game.mkdir(parents=True)
        self.exe = self.game / "test.exe"
        self.exe.write_bytes(inert_header())
        self.empty = self.root / "stage"
        self.empty.mkdir(mode=0o700)
        self.uid = os.geteuid()

    def pack(self, program=None):
        return bundle.pack(self.common, program or self.exe, self.uid)

    def rejected(self, data):
        with self.assertRaises((ValueError, OSError)):
            bundle.extract(data, self.empty)
        self.assertEqual(list(self.empty.iterdir()), [])

    def test_cleanup_keeps_saves_and_replaced_inputs(self):
        data = self.pack()
        entry = bundle.extract(data, self.empty)
        save = self.empty / "save.dat"
        save.write_bytes(b"score")
        self.assertFalse(bundle.cleanup(data, entry, self.empty))
        self.assertEqual(save.read_bytes(), b"score")
        self.assertTrue(entry.exists())
        save.unlink()
        entry.write_bytes(inert_header() + b"changed")
        self.assertFalse(bundle.cleanup(data, entry, self.empty))
        entry.unlink()
        entry.symlink_to(self.exe)
        self.assertFalse(bundle.cleanup(data, entry, self.empty))
        self.assertTrue(entry.is_symlink())
        self.assertEqual(self.exe.read_bytes(), inert_header())

    def test_cleanup_nested_executable(self):
        (self.game / "nested").mkdir()
        main = self.game / "nested" / "app.exe"
        main.write_bytes(inert_header())
        data = self.pack(main)
        entry = bundle.extract(data, self.empty)
        self.assertTrue(bundle.cleanup(data, entry, self.empty))
        self.assertFalse(self.empty.exists())

    def test_interoperable_and_reproducible(self):
        sub = self.game / "bin"
        sub.mkdir()
        (self.game / "empty").mkdir()
        (self.game / "zero").touch()
        main = sub / "Игра с пробелами.EXE"
        main.write_bytes(inert_header())
        dll = sub / "local.dll"
        dll.write_bytes(b"only inert test data")
        (self.common / "unrelated").write_bytes(b"outside")
        data = self.pack(main)
        self.assertEqual(data, self.pack(main))
        os.utime(main, (1234567890, 1234567890))
        dll.chmod(0o644)
        self.assertEqual(data, self.pack(main))
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            self.assertIsNone(archive.testzip())
            self.assertEqual(archive.namelist(), ["bin/" + main.name, "bin/", "bin/local.dll",
                                                "empty/", "test.exe", "zero"])
            for item in archive.infolist():
                self.assertEqual(item.compress_type, zipfile.ZIP_STORED)
                self.assertEqual(item.date_time, (1980, 1, 1, 0, 0, 0))
                self.assertEqual((item.extra, item.comment), (b"", b""))
                self.assertEqual(item.flag_bits, 0x800)
                self.assertEqual(item.external_attr >> 16,
                                 stat.S_IFDIR | 0o700 if item.is_dir() else stat.S_IFREG | 0o600)
        target = bundle.extract(data, self.empty)
        self.assertEqual(target, self.empty / "bin" / main.name)
        self.assertEqual(target.read_bytes(), main.read_bytes())
        self.assertEqual((target.parent / dll.name).read_bytes(), dll.read_bytes())
        self.assertTrue((self.empty / "empty").is_dir())
        self.assertEqual((self.empty / "zero").read_bytes(), b"")
        self.assertFalse((self.empty / "unrelated").exists())
        self.assertFalse(target.stat().st_mode & 0o177)
        self.assertEqual(self.pack(main), data)

    def test_digest_binds_program_and_all_siblings(self):
        other = self.game / "also.exe"
        other.write_bytes(self.exe.read_bytes())
        def digest(program):
            return hashlib.sha256(self.pack(program)).digest()
        original = digest(self.exe)
        self.assertNotEqual(digest(other), original)
        other.write_bytes(inert_header() + b"changed")
        self.assertNotEqual(digest(self.exe), original)
        other.write_bytes(inert_header())
        self.assertEqual(digest(self.exe), original)
        (self.game / "empty").mkdir()
        self.assertNotEqual(digest(self.exe), original)

    def test_source_scope(self):
        outside = self.common / "loose.exe"
        outside.write_bytes(inert_header())
        for path in (outside, self.game / ".." / "loose.exe", self.root / "loose.exe",
                     self.game / "absent.exe", self.game / "data.bin"):
            with self.subTest(path=path), self.assertRaises((ValueError, OSError)):
                self.pack(path)
        with self.assertRaises(ValueError):
            bundle.pack(self.common, self.exe, self.uid + 1)

    def test_invalid_images(self):
        for bad in (b"", b"MZ", inert_header(machine=0x14c), inert_header(magic=0x10b),
                    inert_header(flags=0x2002), inert_header(flags=0), inert_header()[:350],
                    b"MZ" + bytes(58) + b"\xff" * 4):
            self.exe.write_bytes(bad)
            with self.assertRaises(ValueError):
                self.pack()

    def test_links_and_special_files(self):
        link = self.game / "bad"
        for make in (lambda: link.symlink_to(self.exe), lambda: link.symlink_to(self.root),
                     lambda: link.symlink_to("missing"), lambda: os.link(self.exe, link),
                     lambda: os.mkfifo(link)):
            make()
            with self.assertRaises((ValueError, OSError)):
                self.pack()
            link.unlink()
        for source in (self.game, self.common):
            alias = source.with_name("linked")
            alias.symlink_to(source)
            with self.assertRaises((ValueError, OSError)):
                if source == self.game:
                    self.pack(alias / self.exe.name)
                else:
                    bundle.pack(alias, alias / self.game.name / self.exe.name, self.uid)
            alias.unlink()

    def test_final_open_race(self):
        real_open = os.open
        def replace(path, flags, *args, **kwargs):
            if path == self.exe.name and not flags & os.O_DIRECTORY:
                self.exe.unlink()
                self.exe.symlink_to("/dev/null")
            return real_open(path, flags, *args, **kwargs)
        with patch.object(bundle.os, "open", replace), self.assertRaises((OSError, ValueError)):
            self.pack()
        self.assertTrue(self.exe.is_symlink())

    def test_unsafe_windows_names(self):
        for name in ("con", "aux.dat", "pRn .dat", "COM1", "COM¹.txt", "lpt9.foo", "NUL",
                     "conin$", "CONOUT$.log", "trailing ", "dot.", "evil:stream", "dir\\file",
                     "bad?", "bad*", 'bad"', "bad<", "bad|", "a\nb", "a\u202eb", "e\u0301"):
            with self.subTest(name=name):
                path = self.game / name
                path.touch()
                with self.assertRaises(ValueError):
                    self.pack()
                path.unlink()

    def test_case_collisions(self):
        for left, right in (("TEST.EXE", None), ("Foo", "foo"), ("Текст", "текст"),
                            ("fi", "ﬁ"), ("straẞe", "STRASSE")):
            with self.subTest(left=left):
                (self.game / left).mkdir()
                if right:
                    (self.game / right).touch()
                with self.assertRaises(ValueError):
                    self.pack()
                (self.game / left).rmdir()
                if right:
                    (self.game / right).unlink()

    def test_size_and_count_include_overhead_and_directories(self):
        data = self.pack()
        self.assertEqual(bundle.MAX_BYTES, 64 << 20)
        self.assertEqual(bundle.MAX_ENTRIES, 1024)
        with patch.object(bundle, "MAX_BYTES", len(data)):
            self.assertEqual(data, self.pack())
        with patch.object(bundle, "MAX_BYTES", len(data) - 1):
            with self.assertRaises(ValueError):
                self.pack()
            self.rejected(data)
        (self.game / "sub").mkdir()
        two = self.pack()
        with patch.object(bundle, "MAX_ENTRIES", 1):
            with self.assertRaises(ValueError):
                self.pack()
            self.rejected(two)
        # Sparse file, rejected during inventory, before reading its bytes.
        with (self.game / "large").open("xb") as f:
            f.truncate(bundle.MAX_BYTES)
        with self.assertRaises(ValueError):
            self.pack()

    def test_malformed_archives(self):
        (self.game / "12345678").write_bytes(b"payload")
        data = self.pack()
        for bad in (b"", b"PK", data[:-1], data + b"x", data + data,
                    data.replace(b"payload", b"changed"), data.replace(b"MZ", b"NO"),
                    data.replace(b"test.exe", b"test.dll"),
                    data.replace(b"12345678", b"TEST.EXE"), data.replace(b"12345678", b"NUL.txtx"),
                    data.replace(b"12345678", b"../other"), data.replace(b"12345678", b"/outside"),
                    data.replace(b"12345678", b"a\\escape"), data.replace(b"12345678", b"miss/sub"),
                    data.replace(b"12345678", b"\x00badname"), data.replace(b"12345678", b"\xffbadname")):
            self.rejected(bad)
        central = data.index(b"PK\x01\x02")
        for offset in (0, 6, 8, 10, 14, 18, 22, 26, 28, central + 28, central + 30,
                       central + 32, central + 38, central + 42, -12, -6):
            with self.subTest(offset=offset):
                bad = bytearray(data)
                bad[offset] ^= 1
                self.rejected(bytes(bad))
        symlink = bytearray(data)
        struct.pack_into("<I", symlink, central + 38, (stat.S_IFLNK | 0o777) << 16)
        self.rejected(bytes(symlink))

    def test_extract_checks_pe_again_even_with_valid_crc(self):
        data = bytearray(self.pack())
        start = 30 + len(self.exe.name)
        bad = inert_header(flags=0x2002)
        data[start:start + len(bad)] = bad
        crc = binascii.crc32(bad)
        struct.pack_into("<I", data, 14, crc)
        struct.pack_into("<I", data, data.index(b"PK\x01\x02") + 16, crc)
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            self.assertIsNone(archive.testzip())
        self.rejected(bytes(data))

    def test_unexpected_sibling_during_staging(self):
        data = self.pack()
        write = os.write

        def inject(fd, block):
            (self.empty / "extra.dll").write_bytes(b"unexpected inert data")
            return write(fd, block)

        with patch.object(bundle.os, "write", inject), self.assertRaises(ValueError):
            bundle.extract(data, self.empty)
        self.assertTrue((self.empty / "extra.dll").exists())

    def test_destination_must_be_private_empty_and_real(self):
        data = self.pack()
        self.empty.chmod(0o755)
        self.rejected(data)
        self.empty.chmod(0o700)
        existing = self.empty / "sentinel"
        existing.write_bytes(b"do not replace")
        with self.assertRaises(ValueError):
            bundle.extract(data, self.empty)
        self.assertEqual(existing.read_bytes(), b"do not replace")
        existing.unlink()
        alias = self.root / "link"
        alias.symlink_to(self.empty)
        with self.assertRaises((OSError, ValueError)):
            bundle.extract(data, alias)
        self.assertFalse(list(self.empty.iterdir()))


if __name__ == "__main__":
    unittest.main()
