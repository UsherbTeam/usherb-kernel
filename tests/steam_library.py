# SPDX-License-Identifier: GPL-2.0-only
"""Host-only synthetic AppState and PE headers. No game code or account."""
from contextlib import redirect_stdout, redirect_stderr
import io
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "examples"))
import steam_library as library
sys.path.pop(0)


def header(machine=0x8664, flags=2, magic=0x20b):
    data = bytearray(512)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 60, 64)
    struct.pack_into("<4sHHIIIHHH", data, 64, b"PE\0\0", machine, 1, 0, 0, 0, 240, flags, magic)
    return bytes(data)


class SteamLibrary(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.addCleanup(os.umask, os.umask(0o077))
        self.home = Path(work.name).resolve() / "steam"
        self.apps = self.home / ".local/share/Steam/steamapps"
        self.common = self.apps / "common"
        self.common.mkdir(parents=True)
        self.uid = os.geteuid()

    def catalog(self):
        return library.catalog(self.home, self.uid)

    def exe(self, relative, data=None):
        path = self.common / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(header() if data is None else data)
        return path

    def manifest(self, app, directory, body=None):
        path = self.apps / f"appmanifest_{app}.acf"
        if body is None:
            body = ('"AppState" {\n"appid" "' + str(app) + '"\n"installdir" "' + directory +
                    '"\n"LastOwner" "PRIVATE-FIXTURE"\n}').encode()
        path.write_bytes(body)
        return path

    def test_only_direct_fields_and_literal_shell_words(self):
        self.manifest(101, "Outer", b'\xef\xbb\xbf"AppState"\r\n{\r\n'
                      b'"nested" { "installdir" "Ignored" "appid" "18" }\n'
                      b'"name" "ignore \\"appid\\" { }" "LastOwner" "PRIVATE-FIXTURE"\n'
                      b'"installdir" "Outer" "appid" "101" }\r\n')
        self.exe("Outer/jump.exe")
        self.exe("Ignored/no.exe")
        self.exe("Missing/no.exe")
        self.manifest(7, "Sea of Stars")
        self.exe("Sea of Stars/bin/SeaOfStars.EXE")
        name = "Sea of Stars/A 'Light' $(example); !.exe"
        self.exe(name)
        output = io.StringIO()
        with redirect_stdout(output), redirect_stderr(output):
            lines = self.catalog()
        self.assertEqual(output.getvalue(), "")
        self.assertEqual(lines, ["7 'Sea of Stars/bin/SeaOfStars.EXE'",
                                 "7 'Sea of Stars/A '\\''Light'\\'' $(example); !.exe'",
                                 "101 'Outer/jump.exe'"])
        self.assertEqual(shlex.split(lines[1]), ["7", name])
        self.assertNotIn("PRIVATE-FIXTURE", "".join(lines))

    def test_ascii_bash_words_round_trip(self):
        # The production scanner never executes a shell. Exercise Bash's
        # quoting on fixed, local, synthetic data only.
        for folder, name in (("Игра", "bin/Маяк09Af 'A'; $TAG!.exe"),
                             ("Demo's Dir", "It's a test; $TAG !.exe")):
            path = folder + "/" + name
            self.manifest(31, folder)
            self.exe(path)
            line, = self.catalog()
            self.assertTrue(line.isascii() and line.isprintable())
            app, word = line.split(" ", 1)
            self.assertEqual(app, "31")
            self.assertEqual(library.unique_path(self.home, self.uid, app), path)
            out = subprocess.run(["/bin/bash", "--noprofile", "--norc", "-c",
                                  "set -- " + word + '; [[ $# == 1 ]] && printf "%s" "$1"'],
                                 env={"LC_ALL": "C", "PATH": "", "TAG": "forbidden"},
                                 capture_output=True, check=True, timeout=5)
            self.assertEqual(out.stdout, path.encode("utf-8"))
            self.assertEqual(out.stderr, b"")

    def test_no_invisible_or_ambiguous_names(self):
        self.manifest(23, "Demo")
        for name in ("Game.exe", "game.EXE", "Bait.exe", "Ｂait.exe", "a\u0301.exe",
                     "a\ufe0f.exe", "a\u200d.exe", "\u115f.exe", "hidden\u2066.exe",
                     "a\x7f.exe", "a\x85.exe", "a\u2028.exe", "x\u00a0y.exe", "a\tb.exe"):
            self.exe("Demo/" + name)
        self.assertEqual(self.catalog(), [])
        self.exe("Demo/ok.exe")
        self.assertEqual(self.catalog(), ["23 'Demo/ok.exe'"])
        with self.assertRaises(ValueError):
            library.unique_path(self.home, self.uid, "23")
        self.exe("DEMO/other.exe")
        self.assertEqual(self.catalog(), [])
        with self.assertRaises(ValueError):
            library.unique_path(self.home, self.uid, "23")

    def test_unique_requires_one_complete_match_before_display_limits(self):
        def choose(app):
            return library.unique_path(self.home, self.uid, app)

        self.manifest(50, "Demo")
        self.exe("Demo/bin/test.exe")
        for app in ("", "0", "050", "50 ", "５0", "4294967295", "51", 50, None):
            with self.assertRaises(ValueError):
                choose(app)
        self.assertEqual(choose("50"), "Demo/bin/test.exe")
        self.manifest(9, "Other")
        self.exe("Other/main.exe")
        with patch.object(library, "_MAX_LINES", 1):
            self.assertEqual(self.catalog(), ["9 'Other/main.exe'"])
            self.assertEqual(choose("50"), "Demo/bin/test.exe")
        for limit in ("_MAX_MANIFESTS", "_MAX_VISITS", "_MAX_HEADERS"):
            with patch.object(library, limit, 0), self.assertRaises(ValueError):
                choose("50")
        # A second valid PE still counts when it cannot fit on a TTY line.
        long_path = "Demo/" + "Ж" * 90 + "/" + "Я" * 50 + ".exe"
        self.exe(long_path)
        self.assertEqual(self.catalog(), ["9 'Other/main.exe'", "50 'Demo/bin/test.exe'"])
        with self.assertRaises(ValueError):
            choose("50")
        (self.common / "Demo/bin/test.exe").unlink()
        self.assertEqual(choose("50"), long_path)
        self.exe("Demo/" + "bin/" * 10 + "another.exe")
        with self.assertRaises(ValueError):
            choose("50")

    def test_malformed_and_ambiguous_records(self):
        self.exe("Demo/sample.exe")
        valid = b'"appid" "7" "installdir" "Demo"'
        for fields in (b"", b'"appid" "7"', b'"installdir" "Demo"', b'"appid" "8" "installdir" "Demo"',
                       b'"nested" {' + valid + b'}', b'"appid" "7" "installdir" {}',
                       valid + b' "appid" "7"', valid + b' "AppID" "8"',
                       valid + b' "installdir" "Demo"', valid + b' "InstallDir" "Other"',
                       valid + b' "broken"', valid + b' "x" "bad\x00"', valid + b' "x" "unterminated',
                       valid + b' "x" {' * 13 + b'}' * 13):
            self.manifest(7, "", b'"AppState" {' + fields + b'}')
            self.assertEqual(self.catalog(), [], fields)
        block = b'"AppState" {' + valid + b'}'
        for data in (block[:-1], block + block, block + b"!", block.replace(b"AppState", b"Other"),
                     b'#include "outside" ' + block, block + b' ' * 65536):
            self.manifest(7, "", data)
            self.assertEqual(self.catalog(), [])
        self.manifest(7, "Demo")
        self.manifest(8, "demo")
        self.assertEqual(self.catalog(), [])

    def test_decimal_ids_and_components(self):
        self.exe("Demo/app.exe")
        for app in ("", "0", "0007", "７", "-1", "4294967295", "99999999999"):
            self.manifest(app, "Demo")
        for name in ("", ".", "..", ".hidden", "../Demo", "/Demo", "Demo/.", "Demo\\bin",
                     "Demo\n", "Demo\u202e", "Demo ", "Demo.", "NUL", "a" * 256):
            self.manifest(7, name)
            self.assertEqual(self.catalog(), [])
        self.manifest(4294967294, "Demo")
        self.assertEqual(self.catalog(), ["4294967294 'Demo/app.exe'"])

    def test_reject_unsafe_names_and_non_programs(self):
        self.manifest(20, "Demo")
        for name in ("setup.exe", "unins000.exe", "vc_redist.x64.exe", "CrashReportClient.exe",
                     "NUL.exe", "demo．exe", "a\nb.exe", "a\x1b[2J.exe", "a\u202eb.exe", "a\\b.exe"):
            self.exe("Demo/" + name)
        for i, data in enumerate((b"MZ", header(0x14c), header(flags=0x2002), header(magic=0x10b))):
            self.exe(f"Demo/other{i}.exe", data)
        self.assertEqual(self.catalog(), [])

    def test_no_links_fifos_or_foreign_trees(self):
        acf = self.manifest(50, "Demo")
        exe = self.exe("Demo/bin/test.exe")
        (exe.parent / "copy.exe").symlink_to(exe)
        (exe.parent.parent / "extra").symlink_to(exe.parent)
        os.mkfifo(exe.parent / "special.exe")
        os.mkfifo(self.apps / "appmanifest_51.acf")
        self.assertEqual(self.catalog(), ["50 'Demo/bin/test.exe'"])
        self.assertEqual(library.catalog(self.home, self.uid + 1), [])
        for path in (acf, exe):
            link = path.with_suffix(".hardlink")
            os.link(path, link)
            self.assertEqual(self.catalog(), [])
            link.unlink()
            path.chmod(0o666)
            self.assertEqual(self.catalog(), [])
            path.chmod(0o600)
        for path in (acf, exe, exe.parent, self.common / "Demo", self.common,
                     self.apps, self.home / ".local", self.home):
            saved = self.home.parent / "held"
            path.rename(saved)
            path.symlink_to(saved)
            self.assertEqual(self.catalog(), [], path)
            path.unlink()
            saved.rename(path)
        self.assertEqual(self.catalog(), ["50 'Demo/bin/test.exe'"])

    def test_read_only_and_bounded(self):
        acf = self.manifest(20, "Demo")
        exe = self.exe("Demo/test.exe", header() + bytes(65536))
        self.exe("Demo/other.bin")
        self.exe("Unlisted/other.exe")
        (self.apps / "libraryfolders.vdf").write_bytes(b"ignored")
        opened, sizes = [], []
        real_open, real_read = os.open, os.read

        def checked_open(name, flags, *args, **kwargs):
            self.assertTrue(flags & os.O_NOFOLLOW)
            self.assertFalse(flags & (os.O_ACCMODE | os.O_CREAT | os.O_TRUNC))
            if not flags & os.O_DIRECTORY:
                opened.append(name)
            return real_open(name, flags, *args, **kwargs)

        def checked_read(fd, size):
            sizes.append(size)
            return real_read(fd, size)

        with patch.object(os, "open", checked_open), patch.object(os, "read", checked_read):
            self.assertEqual(self.catalog(), ["20 'Demo/test.exe'"])
        self.assertEqual(opened, [acf.name, exe.name])
        self.assertEqual(sizes, [acf.stat().st_size, 8192])
        for limit in ("_MAX_MANIFESTS", "_MAX_VISITS", "_MAX_HEADERS"):
            with patch.object(library, limit, 0), self.assertRaisesRegex(ValueError, "scan limit"):
                self.catalog()

    def test_replacement_is_ignored(self):
        self.manifest(20, "Demo")
        exe = self.exe("Demo/test.exe")
        other = self.exe("Demo/unused.bin")
        real_open = os.open

        def replaced(name, flags, *args, **kwargs):
            if name == exe.name:
                os.replace(other, exe)
            return real_open(name, flags, *args, **kwargs)

        with patch.object(os, "open", replaced):
            self.assertEqual(self.catalog(), [])

    def test_missing_tree_and_display_limits(self):
        self.common.rmdir()
        self.assertEqual(self.catalog(), [])
        self.assertFalse(self.common.exists())
        self.manifest(9, "Demo")
        self.exe("Demo/" + "bin/" * 10 + "Demo.exe")
        self.assertEqual(self.catalog(), [])
        for index in range(10):
            self.exe(f"Demo/game{index}.exe")
        self.assertEqual(self.catalog(), [f"9 'Demo/game{i}.exe'" for i in range(8)])
        with patch.object(library, "_MAX_LINES", 1):
            self.assertEqual(self.catalog(), ["9 'Demo/game0.exe'"])


if __name__ == "__main__":
    unittest.main()
