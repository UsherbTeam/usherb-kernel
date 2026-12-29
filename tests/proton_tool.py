# SPDX-License-Identifier: GPL-2.0-only
"""Host-side policy tests. No Wine, Proton or target executables are run."""
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "host"), str(ROOT / "examples")]
import proton_runtime
import proton_steam as tool
import valve_wine


class Archive:
    """Collect actual build outputs without invoking ldd or the guest binaries."""

    def __init__(self):
        self.files = {}

    def add(self, path, dest=None):
        data = Path(path).read_bytes()
        self.files[dest or str(path)] = data
        return data

    def dependencies(self, binary):
        pass


class CompatibilityTool(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        volume = Archive()
        valve_wine.add_runtime(volume, ROOT / "build/valve-wine")
        volume.add(ROOT / "vendor/valve-proton/proton", str(tool.VALVE / "proton"))
        proton_runtime.add_compat_tool(volume)
        cls.files = volume.files
        cls.system = tool.TOOL

    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        home = Path(work.name) / "steam"
        home.mkdir()
        client = home / ".local/share/Steam"
        system = Path(work.name) / "tool"
        system.mkdir()
        for name in ("approved-pe64", "toolmanifest.vdf"):
            (system / name).write_bytes(self.files[str(self.system / name)])
        self.enterContext(patch.multiple(tool, UID=os.getuid(), HOME=home, CLIENT=client,
                                         TOOL=system, COMMON=client / "steamapps/common",
                                         COMPAT=client / "steamapps/compatdata"))
        self.enterContext(patch.dict(os.environ, {
            "STEAM_COMPAT_CLIENT_INSTALL_PATH": str(client),
            "STEAM_COMPAT_DATA_PATH": str(tool.COMPAT / "0")
        }, clear=True))

    def test_beacon_is_not_an_external_program(self):
        old = os.umask(0o077)
        self.addCleanup(os.umask, old)
        with patch.multiple(tool, GAME=True, TMP=Path("/tmp")), \
                patch.dict(os.environ, HOME=str(tool.HOME), TMPDIR="/tmp"), \
                patch("os.getgid", return_value=tool.UID), patch("os.getegid", return_value=tool.UID), \
                patch.object(tool.runpy, "run_path") as run:
            for tail in (["/tmp/file"], ["run", "/tmp/file"], ["0", "run", "beacon.exe"]):
                with self.assertRaisesRegex(ValueError, "Invalid isolated game handoff"):
                    tool.main(["--isolated-game", "--session-beacon", *tail])
            with patch("os.path.lexists", return_value=True):
                with self.assertRaisesRegex(ValueError, "Expected the private game profile"):
                    tool.main(["--isolated-game", "--session-beacon"])
            run.assert_not_called()

    def test_registration(self):
        vdf = self.files[str(self.system / "compatibilitytool.vdf")]
        self.assertIn(b'"install_path" "' + bytes(self.system) + b'"', vdf)
        self.assertIn(b'"from_oslist" "windows"', vdf)
        self.assertIn(b'"to_oslist" "linux"', vdf)
        # Rebase only the test descriptor. The real binaries are never run.
        (tool.TOOL / "compatibilitytool.vdf").write_bytes(vdf.replace(bytes(self.system), bytes(tool.TOOL)))
        entry = tool.TOOL / "proton"
        entry.write_bytes(self.files[str(self.system / "proton")])
        entry.chmod(0o700)
        self.assertEqual(tool.install(), entry)
        self.assertEqual(tool.install(), entry)
        descriptor = tool.CLIENT / "compatibilitytools.d/usherb-pe64.vdf"
        copy = descriptor.with_suffix(".hardlink")
        os.link(descriptor, copy)
        with self.assertRaises(ValueError):
            tool.install()
        copy.unlink()
        descriptor.chmod(0o644)
        with self.assertRaises(ValueError):
            tool.install()
        descriptor.chmod(0o600)
        self.assertEqual(tool.install(), entry)
        self.assertFalse(list(descriptor.parent.glob(".pe64-*")))
        legacy = descriptor.read_bytes().replace(b"approved games only", b"bundled programs only")
        self.assertIn(b"bundled programs only", legacy)
        descriptor.write_bytes(legacy)
        self.assertEqual(tool.install(), entry)
        self.assertEqual(descriptor.read_bytes(), legacy)
        descriptor.write_bytes(b"other tool")
        with self.assertRaises(ValueError):
            tool.install()
        self.assertEqual(descriptor.read_bytes(), b"other tool")

    def test_canonical_pe(self):
        folder = tool.owned_dir(tool.COMMON / "With spaces", create=True)
        sample = folder / "Other name.exe"
        for name in ("hello.exe", "beacon.exe", "argv.exe"):
            expected = tool.WINDOWS / name
            data = self.files[str(expected)]
            sample.write_bytes(data)
            chosen = tool.verified_program(sample)
            sample.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
            self.assertEqual(chosen, expected)
            with self.assertRaises(ValueError):
                tool.verified_program(sample)
        sample.unlink()
        sample.symlink_to(ROOT / "build/valve-wine/argv.exe")
        with self.assertRaises(OSError):
            tool.verified_program(sample)
        sample.unlink()
        os.mkfifo(sample)
        with self.assertRaises(ValueError):
            tool.verified_program(sample)

    def test_library_selection(self):
        folder = tool.owned_dir(tool.COMMON / "With spaces", create=True)
        sample = folder / "Sample game.EXE"
        image = self.files[str(tool.WINDOWS / "argv.exe")]
        sample.write_bytes(image)
        self.assertEqual(tool.read_library_program(sample), image)
        other = tool.COMMON / "link"
        other.symlink_to(folder)
        for bad in (other / sample.name, tool.HOME / sample.name,
                    folder / ".." / folder.name / sample.name, tool.COMMON / sample.name):
            with self.assertRaises(ValueError):
                tool.read_library_program(bad)
        pe = int.from_bytes(image[60:64], "little")
        for changed in (b"not PE", b"ZZ" + image[2:],
                        image[:pe+4] + b"XX" + image[pe+6:],
                        image[:pe+23] + bytes([image[pe+23] | 32]) + image[pe+24:]):
            sample.write_bytes(changed)
            with self.assertRaises(ValueError):
                tool.read_library_program(sample)
        sample.write_bytes(image)
        os.environ["STEAM_COMPAT_DATA_PATH"] = str(tool.COMPAT / "1")
        os.environ["SteamAppId"] = "1"
        with patch.object(tool, "offer") as submit:
            verb = "waitforexitandrun"
            for bad_id in (None, "0", "2"):
                if bad_id is not None:
                    os.environ["STEAM_COMPAT_APP_ID"] = bad_id
                with self.assertRaises(ValueError):
                    tool.launch(verb, sample, [])
            os.environ["STEAM_COMPAT_APP_ID"] = "1"
            with self.assertRaises(ValueError):
                tool.launch("run", sample, [])
            with self.assertRaises(ValueError):
                tool.launch(verb, sample, ["unsupported"])
            with patch.dict(os.environ, SteamAppId=""):
                with self.assertRaises(ValueError):
                    tool.launch(verb, sample, [])
            with patch.dict(os.environ, STEAM_COMPAT_INSTALL_PATH=str(tool.COMMON / "Other")):
                with self.assertRaises(ValueError):
                    tool.launch(verb, sample, [])
            submit.assert_not_called()
            os.environ["STEAM_COMPAT_INSTALL_PATH"] = str(folder)
            tool.launch(verb, sample, [])
            submit.assert_called_once_with("1", image)
            submit.reset_mock()
            os.environ["USHERB_PLAY_FOLDER"] = "1"
            (folder / "asset.bin").write_bytes(b"fixture")
            expected = tool.read_library_folder(sample)
            tool.launch(verb, sample, [])
            submit.assert_called_once_with("1", expected)
            (folder / "asset.bin").write_bytes(b"changed")
            self.assertNotEqual(tool.read_library_folder(sample), expected)

    def test_compatdata(self):
        self.assertEqual(tool.compat_path(), tool.COMPAT / "0/usherb-pe64")
        for bad in ("/tmp", "relative", tool.COMPAT / "../0", tool.COMPAT / "0/group"):
            os.environ["STEAM_COMPAT_DATA_PATH"] = str(bad)
            with self.assertRaises(ValueError):
                tool.compat_path()
        os.environ["STEAM_COMPAT_DATA_PATH"] = str(tool.COMPAT / "1")
        os.environ["SteamAppId"] = "2"
        with self.assertRaises(ValueError):
            tool.compat_path()
        tool.owned_dir(tool.COMPAT, create=True)
        (tool.COMPAT / "2").symlink_to(tool.HOME)
        with self.assertRaises(ValueError):
            tool.owned_dir(tool.COMPAT / "2", create=True)

    def test_save_drive(self):
        for index, app in enumerate(("142", "143", "142")):
            directory = tool.owned_dir(tool.COMPAT / app / "usherb-pe64", create=True)
            with tempfile.TemporaryDirectory(dir=directory) as work:
                devices = Path(work)
                env = tool.save_drive(directory, devices)
                self.assertEqual(env["USERPROFILE"], r"S:\Player")
                self.assertTrue((devices / "s:/Player/AppData/Local").is_dir())
                score = devices / "s:/Player/Saved Games/board"
                if app == "143":
                    self.assertFalse(score.exists())
                elif index == 0:
                    score.write_bytes(b"3")
                else:
                    self.assertEqual(score.read_bytes(), b"3")
        # A stale link must never be accepted as a directory or followed.
        directory = tool.owned_dir(tool.COMPAT / "144/usherb-pe64", create=True)
        (directory / "saves").symlink_to(tool.HOME)
        with self.assertRaises(ValueError):
            tool.save_drive(directory, directory)
        self.assertFalse((directory / "s:").exists())
        self.assertFalse((tool.HOME / "Player").exists())

    def test_fresh_display_service(self):
        prefix = tool.HOME / "display"
        system32 = prefix / "drive_c/windows/system32"
        system32.mkdir(parents=True)
        helper = system32 / "explorer.exe"
        source = tool.TOOL / "explorer.exe"
        source.write_bytes(b"fixture")
        old = os.umask(0o077)
        self.addCleanup(os.umask, old)
        with patch.object(tool, "WINDOWS", tool.TOOL):
            tool.prepare_display(prefix)
            self.assertEqual(helper.read_bytes(), source.read_bytes())
            with self.assertRaises(FileExistsError):
                tool.prepare_display(prefix)
        helper.unlink()
        helper.symlink_to(source)
        tool.retire(prefix)
        self.assertEqual(source.read_bytes(), b"fixture")
        self.assertFalse(prefix.exists())

    def test_lock_and_cleanup(self):
        directory = tool.owned_dir(tool.compat_path(), create=True)
        other = tool.HOME / "unrelated"
        other.write_bytes(b"preserve")
        lock = directory / "pfx.lock"
        os.link(other, lock)
        with self.assertRaises(ValueError):
            with tool.session_lock(directory, False):
                self.fail("hardlinked lock was accepted")
        lock.unlink()
        with tool.session_lock(directory, False):
            with self.assertRaises(ValueError):
                with tool.session_lock(directory, False):
                    self.fail("parallel use of the same prefix")
        prefix = directory / "pfx"
        (prefix / "drive_c/windows/system32").mkdir(parents=True)
        (prefix / "dosdevices").mkdir()
        (prefix / "dosdevices/c:").symlink_to("../drive_c")
        (prefix / "dosdevices/z:").symlink_to(tool.HOME)
        tool.retire(prefix)
        self.assertFalse(prefix.exists())
        self.assertEqual(other.read_bytes(), b"preserve")


if __name__ == "__main__":
    unittest.main()
