# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the GAME package and staging rules without launching a PE or a client."""
import hashlib
import importlib.util
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/valve-wine"
sys.path.insert(0, str(ROOT / "examples"))
import proton_steam as tool
sys.path.pop(0)


def load(which):
    spec = importlib.util.spec_from_file_location("play_" + which, ROOT / which / "proton_play.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


host, guest = load("host"), load("examples")


class PlayRules(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        volume = SimpleNamespace(files={})
        host.add_runtime(volume, BUILD)
        cls.files = volume.files
        cls.manifest = cls.files[host.RUNTIME + "/manifest.sha256"]
        cls.expected = guest.parse_manifest(cls.manifest)
        cls.pe = (BUILD / "folder.exe").read_bytes()

    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.game = self.root / "play-12345678"
        self.game.mkdir(mode=0o700)

    def test_inventory(self):
        self.assertEqual(str(guest.RUNTIME), host.RUNTIME)
        self.assertEqual(set(self.files), {host.RUNTIME + "/" + name for name in self.expected}
                         | {host.RUNTIME + ".sha256", host.RUNTIME + "/manifest.sha256"})
        self.assertLessEqual(len(self.manifest), 65536)
        self.assertEqual(self.files[host.RUNTIME + ".sha256"],
                         (f"{guest.digest(self.manifest)}  manifest.sha256\n"
                          f"{self.expected['proton_play.py']}  proton_play.py\n").encode("ascii"))
        for name, digest in self.expected.items():
            data = self.files[host.RUNTIME + "/" + name]
            self.assertEqual(hashlib.sha256(data).hexdigest(), digest)
            if name.endswith(".exe"):
                self.assertIn(name, {host.WINDOWS + exe for exe in guest.PROGRAMS})
            if name.endswith(".py"):
                self.assertIn(name, ("proton_play.py", "filelock.py"))
            self.assertNotIn(Path(name).name, {"wineboottest", "winegditest", "session-play.sha256"})
        self.assertEqual(self.expected["files/share/wine/wine.inf"], host.INF)
        for key in ("LICENSE", "LICENSE.proton", "files/share/doc/wine/COPYING.LIB"):
            self.assertIn(key, self.expected)
        for suffix in ("", "-preloader"):
            self.assertEqual(self.expected["files/lib/wine/i386-unix/wine64" + suffix],
                             self.expected[host.UNIX + "wine" + suffix])
        for lib in host.DLLS:
            self.assertEqual(self.expected[host.WINDOWS + lib + ".dll"],
                             self.expected[host.WINDOWS + lib.upper() + ".DLL"])

    def test_reject_incomplete_or_ambiguous_runtime(self):
        stripped = b"".join(line for line in self.manifest.splitlines(True) if not line.endswith(b"/steam.exe\n"))
        self.assertRaises(ValueError, guest.parse_manifest, stripped)
        for name in (b"filelock.py", b"user_settings.py", b"../other", b"files//game"):
            self.assertRaises(ValueError, guest.parse_manifest, self.manifest + b"0" * 64 + b"  " + name + b"\n")
        source = (BUILD / "SOURCE").read_text(encoding="ascii")
        inventory = self.root / "SOURCE"
        for changed in (source.replace(host.PROTON, "0" * 40), source.replace(host.INF, "0" * 64),
                        source.replace("  cryptbase.dll\n", "  unrelated.dll\n"),
                        source + "0" * 64 + "  wine\n", source + "0" * 64 + "  extra.dll\n"):
            inventory.write_text(changed, encoding="ascii")
            self.assertRaises(ValueError, host.verified_sources, self.root)
        inventory.write_text(source, encoding="ascii")
        (self.root / "wineserver").write_bytes((BUILD / "wine").read_bytes())
        dest = SimpleNamespace(files={})
        self.assertRaises(ValueError, host.add_runtime, dest, self.root)
        self.assertEqual(dest.files, {})

    def test_no_direct_entry(self):
        fields = dict(game_root=self.game, program=self.game / "game.exe", prefix=self.root / "pfx",
                      directory=self.root, snapshot=self.pe)
        for app in ("", "0", "01", "4294967295", "1/2", "4294967294"):
            self.assertRaises(ValueError, guest.run, app=app, **fields)
        self.assertRaises(TypeError, guest.run, app="1", args=["--play"], **fields)
        self.assertFalse((self.root / "pfx").exists())

    def test_staged_bytes_and_program(self):
        game = self.game / "game.exe"
        game.write_bytes(self.pe)
        game.chmod(0o600)
        with patch.object(tool, "UID", os.getuid()), patch.object(guest, "UID", os.getuid()):
            check = guest.checked_target
            self.assertEqual(check(tool, self.game, game, self.pe), r"G:\game.exe")
            self.assertRaises(ValueError, check, tool, self.game, game, self.pe[:-1])
            (self.game / "board.bin").write_bytes(b"L R L 3")
            self.assertRaises(ValueError, check, tool, self.game, game, self.pe)
            folder = self.game / "bin"
            folder.mkdir(mode=0o700)
            exe = game.rename(folder / "Board Game.exe")
            data = tool.game_bundle.pack(self.root, exe, os.getuid())
            self.assertEqual(check(tool, self.game, exe, data), r"G:\bin\Board Game.exe")
            self.assertRaises(ValueError, check, tool, self.game, self.root / "board.exe", data)
            (self.game / "board.bin").write_bytes(b"LOAD v1")
            self.assertRaises(ValueError, check, tool, self.game, exe, data)
            asset = self.game / "board.bin"
            asset.replace(self.root / "asset")
            asset.symlink_to(self.root / "asset")
            self.assertRaises((ValueError, OSError), check, tool, self.game, exe, data)
            asset.unlink()
            exe = exe.rename(folder / "STEAM.EXE")
            data = tool.game_bundle.pack(self.root, exe, os.getuid())
            self.assertRaises(ValueError, check, tool, self.game, exe, data)

    def test_private_prefix(self):
        # Supply actual packaged service bytes from the in-memory image.
        # Neither the launch gate nor the live display is invoked on the host.
        prefix = self.root / "run-12345678/pfx"
        prefix.parent.mkdir(mode=0o700)
        mask = os.umask(0o077)
        self.addCleanup(os.umask, mask)
        with patch.object(tool, "UID", os.getuid()), patch.object(tool, "HOME", self.root), \
                patch.object(guest, "installed", lambda path: self.files[str(path)]):
            profile = guest.prepare(tool, self.root, prefix, self.game, self.expected)
            self.assertEqual(profile["USERPROFILE"], r"S:\Player")
            self.assertEqual({p.name for p in (prefix / "dosdevices").iterdir()}, {"c:", "s:", "g:"})
            for name in guest.SAVE_PATHS:
                self.assertTrue((prefix / "drive_c/users/Player" / name).samefile(self.root / "saves/Player" / name))
            saved = self.root / "saves/Player/Saved Games/board.sav"
            saved.write_bytes(b"WIN3/3")
            guest.retire(tool, self.root, prefix, prefix.lstat(), self.expected)
            self.assertEqual(saved.read_bytes(), b"WIN3/3")
            self.assertFalse(prefix.parent.exists())
            prefix.parent.mkdir(mode=0o700)
            guest.prepare(tool, self.root, prefix, self.game, self.expected)
            local = prefix / "drive_c/save.bin"
            local.write_bytes(b"retained")
            with self.assertRaises(OSError):
                guest.retire(tool, self.root, prefix, prefix.lstat(), self.expected)
            self.assertEqual(local.read_bytes(), b"retained")
            self.assertEqual(saved.read_bytes(), b"WIN3/3")


if __name__ == "__main__":
    unittest.main()
