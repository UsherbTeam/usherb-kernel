# SPDX-License-Identifier: GPL-2.0-only
"""Host-only checks of SLR4 input handling. No network, VM or program launches."""
import gzip
import io
import os
from pathlib import Path
import struct
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import slr4_source as source
import steam_game_runtime as runtime
import steam_client as steam

BASE = source.ROOT + "/"
FILES = "steamrt4_platform_" + source.RELEASE + "/files/"


def archive(*items):
    """Inert byte strings and directory entries only."""
    output = io.BytesIO()
    with tarfile.open(fileobj=output, mode="w:xz", format=tarfile.GNU_FORMAT) as tar:
        for name, kind, value in items:
            info = tarfile.TarInfo(BASE + name)
            info.type = kind
            if kind == tarfile.REGTYPE:
                info.size = len(value)
                tar.addfile(info, io.BytesIO(value))
            else:
                info.linkname = value
                tar.addfile(info)
    output.seek(0)
    return output


class Depot(unittest.TestCase):
    def test_exact_published_record(self):
        record = f"{source.SHA256}  {source.ARCHIVE}\n".encode()
        source.check_sums(record)
        source.check_sums(record.replace(b"  ", b" *./"))
        for bad in (b"", record + record, b"0" * 64 + record[64:], record.rstrip() + b".gz"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                source.check_sums(bad)

    def test_reject_before_tar_parser(self):
        with tempfile.TemporaryDirectory() as work, patch.dict(os.environ, {"RUNNER_TEMP": work}):
            broken = io.BytesIO(b"broken")
            broken.headers = {"Content-Length": "6"}
            with patch.object(source, "metadata", return_value=6), \
                    patch.object(source, "_open", return_value=broken), \
                    self.assertRaisesRegex(ValueError, "SHA-256"):
                with source.verified_archive():
                    self.fail("Unauthenticated bytes were returned")

    def test_directory_confinement(self):
        self.assertEqual(source.relative("./" + BASE + "files/lib/"), "files/lib")
        for bad in ("./", "/etc", "../", "different/run", BASE + "../a", BASE + "/a",
                    BASE + "a//b", BASE + "a/./b", BASE + "a\\b", BASE + "a\0b",
                    BASE + "é" * 128, BASE + ("abcd/" * 100) + "f"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                source.relative(bad)

    def test_reject_special_entries(self):
        for kind in (tarfile.FIFOTYPE, tarfile.BLKTYPE, tarfile.CHRTYPE):
            with self.subTest(kind=kind), self.assertRaisesRegex(ValueError, "archive member"):
                list(source.members(archive(("x", kind, ""))))

    def test_reject_redefinitions(self):
        file = ("a", tarfile.REGTYPE, b"data")
        child = ("a/b", tarfile.REGTYPE, b"data")
        link = ("a", tarfile.SYMTYPE, "../outside")
        for items in ((file, file), (file, child), (link, child), (child, link)):
            with self.subTest(items=items), self.assertRaisesRegex(ValueError, "Duplicate|parent"):
                runtime.populate(archive(*items), io.BytesIO())

    def test_m4_symlink_is_only_literal_data(self):
        stream = io.BytesIO()
        with self.assertRaisesRegex(ValueError, "platform"):
            runtime.populate(archive(("ln", tarfile.SYMTYPE, "../target")), stream)
        self.assertEqual(stream.getvalue(), struct.pack("<III", 2, 2, 9) + b"ln../target")

    def test_hardlink_failures(self):
        for items in ((("x", tarfile.LNKTYPE, BASE + "missing"),),
                      (("x", tarfile.LNKTYPE, BASE + "y"), ("y", tarfile.LNKTYPE, BASE + "x")),
                      (("x", tarfile.LNKTYPE, BASE + "y"), ("y", tarfile.SYMTYPE, "where"))):
            with self.subTest(items=items), self.assertRaisesRegex(ValueError, "hard-link"):
                runtime.populate(archive(*items), io.BytesIO())

    def test_directory_synthesis_and_forward_links(self):
        stream = io.BytesIO()
        with self.assertRaisesRegex(ValueError, "platform"):
            runtime.populate(archive(("a/x", tarfile.LNKTYPE, BASE + "y"),
                                     ("a", tarfile.DIRTYPE, ""),
                                     ("y", tarfile.REGTYPE, b"hi")), stream)
        self.assertEqual(stream.getvalue(), struct.pack("<III", 1, 1, 0) + b"a" +
                         struct.pack("<III", 3, 1, 2) + b"yhi" +
                         struct.pack("<III", 5, 3, 1) + b"a/xy")

    def test_private_copy_budget(self):
        data = b"#mtree\n/set uid=0\n./bin type=dir\n./bin/sh type=link link=dash\n"
        self.assertEqual(runtime.mtree_estimate("usr-mtree.txt", data), (2, 1))
        self.assertEqual(runtime.mtree_estimate("usr-mtree.txt.gz", gzip.compress(data)), (2, 1))


class Pinning(unittest.TestCase):
    def test_strict_role_separation(self):
        self.assertEqual(runtime.candidate("run"), ("shell", None))
        self.assertEqual(runtime.candidate(FILES + "bin/bash"), ("rt-bash", runtime.AMD64))
        self.assertEqual(runtime.candidate(FILES + "lib/i386-linux-gnu/ld-linux.so.2"),
                         ("ld-i386", runtime.I386))
        self.assertEqual(runtime.candidate(runtime.HELPER + "srt-bwrap"), ("amd64", runtime.AMD64))
        for bad in ("bin/bash", "extra/run", FILES + "bin/python3", FILES + "lib/ld-linux.so.2",
                    FILES.replace(source.RELEASE, "4.0.20000101.1") + "bin/bash",
                    "pressure-vessel-arm64/bin/pressure-vessel-wrap"):
            self.assertIsNone(runtime.candidate(bad))

    def test_policy_limits(self):
        key = steam.SHARE + "approved-shell"
        original, new = b"1" * 32, b"2" * 32
        files = {key: original}
        runtime.append_policy(files, {"shell": {new, original}})
        self.assertEqual(files, {key: original + new})
        for malformed in (b"partial", original * steam.MAX_APPROVED):
            with self.subTest(length=len(malformed)), self.assertRaises(ValueError):
                runtime.append_policy({key: malformed}, {"shell": {new}})

    def test_elf_roles(self):
        # The CI image already supplies these files. Only inspect bytes.
        loader = Path(steam.ABI[runtime.AMD64][1]).read_bytes()
        program = Path("/usr/bin/true").read_bytes()
        valid = runtime.valid_elf
        self.assertTrue(valid(program, runtime.AMD64))
        self.assertTrue(valid(loader, runtime.AMD64, interpreter=True))
        self.assertFalse(valid(program, runtime.AMD64, interpreter=True))
        self.assertFalse(valid(loader, runtime.AMD64))
        self.assertFalse(valid(loader, runtime.I386, interpreter=True))
        self.assertFalse(valid(program[:63], runtime.AMD64))
        self.assertFalse(valid(program.replace(b"ld-linux-x86-64", b"xx-linux-x86-64"), runtime.AMD64))
        self.assertFalse(valid(loader.replace(b"ld-linux-x86-64", b"xx-linux-x86-64"),
                               runtime.AMD64, interpreter=True))
        path = Path(steam.ABI[runtime.I386][1])
        if path.is_file():
            self.assertTrue(valid(path.read_bytes(), runtime.I386, interpreter=True))

    def test_installer_forbidden(self):
        env = dict(NATIVE_DIAGNOSTICS="1", USHERB_SLR4_TEST="1", GITHUB_ACTIONS="true",
                   NATIVE_INSTALL_TARGET="1")
        with patch.dict(os.environ, env), self.assertRaises(ValueError):
            runtime.disk_path()


if __name__ == "__main__":
    unittest.main()
