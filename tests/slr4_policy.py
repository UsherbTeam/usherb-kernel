# SPDX-License-Identifier: GPL-2.0-only
"""Host-only checks of SLR4 input handling. No network, VM or program launches."""
from contextlib import redirect_stdout
import gzip
import hashlib
import io
import importlib.util
import json
import os
from pathlib import Path
import struct
import sys
import tarfile
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import slr4_metadata as metadata
import slr4_prepare as packaging
import slr4_source as source
import steam_game_runtime as runtime
import steam_client as steam

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "examples"))
import slr4_inventory as inventory
import slr4_stage as stage
# Host and guest intentionally use the same basename. Load the guest as
# an ordinary module so its command-line and profile gate are not run.
spec = importlib.util.spec_from_file_location("guest_slr4_prepare",
                                              Path(sys.path[0]) / "slr4_prepare.py")
prepare = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prepare)
sys.path.pop(0)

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


class Reference(unittest.TestCase):
    def setUp(self):
        self.payload = hashlib.sha256(b"hi").digest()
        self.target = hashlib.sha256(b"../d/x").digest()
        self.records = {
            "d/x": (4, 2, self.payload), "d": metadata.DIRECTORY,
            "r": (3, 0, metadata.EMPTY), "é": (2, 6, self.target),
        }

    def test_exact_record_format(self):
        def word(n):
            return n.to_bytes(4, "little")

        # Count, type, path and payload lengths are little-endian uint32s.
        # The path is bytewise UTF-8. Link targets remain literal bytes.
        raw = (b"Usherb SLR4 tree v1\0" + word(4)
               + word(1) + word(1) + word(0) + b"d" + hashlib.sha256(b"").digest()
               + word(4) + word(3) + word(2) + b"d/x" + self.payload
               + word(3) + word(1) + word(0) + b"r" + hashlib.sha256(b"").digest()
               + word(2) + word(2) + word(6) + b"\xc3\xa9" + self.target)
        for items in (self.records, dict(reversed(list(self.records.items())))):
            self.assertEqual(metadata.tree_hash(items), hashlib.sha256(raw).digest())

    def test_changed_records(self):
        root = metadata.tree_hash(self.records)
        for patch in ({"d/x": (4, 2, hashlib.sha256(b"ok").digest())},
                      {"d/x": (3, 2, self.payload)}, {"d/x": (4, 1, self.payload)},
                      {"é": (2, 6, hashlib.sha256(b"../d/y").digest())},
                      {"extra": metadata.DIRECTORY}):
            self.assertNotEqual(root, metadata.tree_hash(self.records | patch))
        saved = self.records.pop("d/x")
        self.assertNotEqual(root, metadata.tree_hash(self.records))
        self.records["d/y"] = saved
        self.assertNotEqual(root, metadata.tree_hash(self.records))

    def test_reject_ambiguous_names_and_types(self):
        for patch in ({"é/y": self.records["r"]}, {"../r": metadata.DIRECTORY},
                      {"d/": metadata.DIRECTORY}, {"d/x": (5, 2, self.payload)},
                      {"d/x": (4, 2, b"")}, {"d/x": (4, 0, self.payload)},
                      {"d": (2, 6, self.target)}, {"é": (2, 512, self.target)}):
            with self.subTest(patch=patch), self.assertRaises(ValueError):
                metadata.tree_hash(self.records | patch)

    def test_pinned_reference(self):
        ref = json.loads(metadata.REFERENCE.read_bytes())
        self.assertEqual(ref["archive_sha256"], source.SHA256)
        self.assertEqual(ref["release"], source.RELEASE)
        metadata.verify(ref)
        for path, (role, digest) in ref["roles"].items():
            self.assertEqual(runtime.candidate(path)[0], role)
            self.assertRegex(digest, r"^[0-9a-f]{64}$")
        for changed in ({"tree_sha256": "0" * 64}, {"roles": {}},
                        {"roles": ref["roles"] | {"extra": ["shell", "0" * 64]}}):
            with self.assertRaisesRegex(ValueError, "reviewed reference"):
                metadata.verify(ref | changed)

    def test_typed_roles_and_report(self):
        roles = {"d/x": ("shell", self.payload)}
        ref = metadata.reference(self.records, roles, "r")
        self.assertEqual(ref["logical_bytes"], 8)
        self.assertEqual(ref["roles"], {"d/x": ["shell", self.payload.hex()]})
        self.assertEqual(ref["counts"], dict(directories=1, data=1, programs=1, symlinks=1))
        output = io.StringIO()
        with redirect_stdout(output):
            metadata.report(ref)
        header, *lines = output.getvalue().splitlines()
        for i, line in enumerate(lines, 1):
            self.assertTrue(line.startswith(f"SLR4-METADATA {i}/{len(lines)} "))
        raw = "".join(line.split(" ", 2)[2] for line in lines)
        self.assertEqual(json.loads(raw), ref)
        digest = hashlib.sha256(raw.encode("ascii")).hexdigest()
        self.assertEqual(header, f"SLR4-METADATA SHA256 {digest} bytes {len(raw)}")
        for path, digest in (("r", metadata.EMPTY), ("d/x", self.target),
                             ("é", self.target), ("absent", self.payload)):
            with self.subTest(path=path), self.assertRaises(ValueError):
                metadata.reference(self.records, {path: ("shell", digest)}, "r")


class Inventory(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.home = Path(work.name) / "steam"
        self.home.mkdir(mode=0o700)
        self.root = self.home
        for part in inventory.ROOT:
            self.root /= part
            self.root.mkdir(mode=0o700)
        (self.root / "d").mkdir(mode=0o700)
        self.data = self.root / "d" / "data"
        self.data.write_bytes(b"payload")
        self.data.chmod(0o600)
        os.link(self.data, self.root / "hard")
        self.leaf = self.root / "r"
        self.leaf.write_bytes(b"inert")
        self.leaf.chmod(0o700)
        self.link = self.root / "d" / "alias"
        self.link.symlink_to("../r")
        file = (3, 7, hashlib.sha256(b"payload").digest())
        self.entries = {"d": metadata.DIRECTORY, "d/data": file, "hard": file,
                        "d/alias": (2, 4, hashlib.sha256(b"../r").digest()),
                        "r": (4, 5, hashlib.sha256(b"inert").digest())}
        self.expected = (5, 23, metadata.tree_hash(self.entries))

    def capture(self, output=None):
        layout = metadata.tree_hash(self.entries, layout=True)
        return inventory.inspect(str(self.home), inventory.ROOT, os.getuid(), self.expected,
                                 layout, staging=output)

    def local_fixture(self, label):
        home = self.home.parent / label
        home.mkdir(mode=0o700)
        return home

    def transfer(self, *, framed=False):
        layout = metadata.tree_hash(self.entries, layout=True)
        args = (str(self.home), inventory.ROOT, os.getuid(), self.expected, layout)
        plan = stage.plan_transfer(*args)
        stream = io.BytesIO()
        stage.transmit(plan, stream, *args)
        if framed:
            manifest = plan.encode()
            return manifest, stream.getvalue(), layout, (len(plan.parts), stage.fingerprint(manifest))
        return stream.getvalue(), layout

    def test_private_transfer_with_pinned_manifest(self):
        payload = b"abc" * 100000
        self.leaf.write_bytes(payload)
        self.entries["r"] = (4, len(payload), hashlib.sha256(payload).digest())
        self.expected = (5, 18 + len(payload), metadata.tree_hash(self.entries))
        manifest, raw, layout, pin = self.transfer(framed=True)
        self.assertEqual(len(manifest), 4 + 36 * pin[0])
        self.assertEqual(pin[1], hashlib.sha256(b"Usherb SLR4 transfer v1\0" + manifest).digest())
        stream = stage.VerifiedInput(io.BytesIO(manifest + raw), pin)
        home = self.local_fixture("verified")
        root = Path(stage.receive(stream, str(home), os.getuid(), self.expected, layout))
        self.assertEqual((root / "r").read_bytes(), payload)
        self.assertEqual(os.readlink(root / "d" / "alias"), "../r")

    def test_block_manifest_rejected_before_unpack(self):
        manifest, raw, layout, pin = self.transfer(framed=True)
        bad = (manifest[:-1], bytes(4) + manifest[4:] + raw,
               manifest[:4] + bytes(36) + manifest[40:] + raw, raw)
        home = self.local_fixture("untrusted")
        for i, data in enumerate(bad):
            with self.subTest(case=i), self.assertRaises(inventory.InvalidTree):
                stream = stage.VerifiedInput(io.BytesIO(data), pin)
                stage.receive(stream, str(home), os.getuid(), self.expected, layout)
            self.assertFalse(list(home.iterdir()))
        for count in (0, stage.MAX_PARTS + 1):
            source = io.BytesIO(manifest + raw)
            with self.assertRaises(inventory.InvalidTree):
                stage.VerifiedInput(source, (count, pin[1]))
            self.assertEqual(source.tell(), 0)

    def test_corrupted_transfer_record_rejected_before_write(self):
        manifest, raw, layout, pin = self.transfer(framed=True)
        for i, data in enumerate((raw.replace(b"inert", b"other", 1),
                                  raw.replace(b"d/data", b"d/name", 1), raw[:-1], raw + b"extra")):
            home = self.local_fixture("altered-" + str(i))
            stream = stage.VerifiedInput(io.BytesIO(manifest + data), pin)
            with self.subTest(case=i), self.assertRaises(inventory.InvalidTree):
                stage.receive(stream, str(home), os.getuid(), self.expected, layout)
            child, = home.iterdir()
            dest = child / inventory.ROOT[-1]
            self.assertFalse(os.path.lexists(dest / "d" / "name"))
            self.assertFalse(os.path.lexists(dest / "d" / "alias"))
            if (dest / "r").exists():
                self.assertNotEqual((dest / "r").read_bytes(), b"other")
                self.assertFalse((dest / "r").stat().st_mode & 0o111)

    def test_transfer_private_copy(self):
        raw, layout = self.transfer()
        home = self.local_fixture("games")
        root = Path(stage.receive(io.BytesIO(raw), str(home), os.getuid(), self.expected, layout))
        self.assertEqual(root.parent.parent, home)
        self.assertEqual(root.name, inventory.ROOT[-1])
        self.assertEqual((root / "r").stat().st_mode & 0o777, 0o700)
        self.assertEqual((root / "d" / "data").stat().st_mode & 0o777, 0o600)
        self.assertEqual(os.readlink(root / "d" / "alias"), "../r")
        self.assertNotEqual(self.data.stat().st_ino, (root / "d" / "data").stat().st_ino)
        self.data.write_bytes(b"changed")
        self.assertEqual((root / "d" / "data").read_bytes(), b"payload")
        self.assertEqual((root / "hard").read_bytes(), b"payload")

    def test_changed_source_block_never_forwarded(self):
        layout = metadata.tree_hash(self.entries, layout=True)
        args = (str(self.home), inventory.ROOT, os.getuid(), self.expected, layout)
        plan = stage.plan_transfer(*args)
        self.leaf.write_bytes(b"other")
        output = io.BytesIO()
        with self.assertRaises(inventory.InvalidTree):
            stage.transmit(plan, output, *args)
        self.assertNotIn(b"other", output.getvalue())
        self.assertFalse(output.getvalue().endswith(bytes(12) + self.expected[2]))

    def test_malformed_stream_cannot_enable_files(self):
        raw, layout = self.transfer()
        for i, malformed in enumerate((raw.replace(b"inert", b"other", 1), raw[:-1],
                                       raw + b"extra", raw[:-32] + bytes(32))):
            home = self.local_fixture("incomplete-" + str(i))
            with self.subTest(case=i), self.assertRaises(inventory.InvalidTree):
                stage.receive(io.BytesIO(malformed), str(home), os.getuid(), self.expected, layout)
            child, = home.iterdir()
            dest = child / inventory.ROOT[-1]
            self.assertFalse(os.path.lexists(dest / "d" / "alias"))
            self.assertFalse((dest / "r").stat().st_mode & 0o111)

    def test_malformed_record_names_and_sizes(self):
        raw, layout = self.transfer()
        broken = (raw.replace(b"d/data", b"../xxx", 1),
                  raw.replace(b"d/data", b"d/../x", 1),
                  raw.replace(b"d/data", b"d//xxx", 1),
                  raw.replace(b"d/data", b"d/\0xxx", 1),
                  raw.replace(b"d/data", b"d\\data", 1),
                  struct.pack("<III", 3, 1, (1 << 30) + 1) + raw[12:],
                  struct.pack("<III", 5, 1, 0) + raw[12:])
        for i, malformed in enumerate(broken):
            home = self.local_fixture("invalid-" + str(i))
            with self.subTest(case=i), self.assertRaises(inventory.InvalidTree):
                stage.receive(io.BytesIO(malformed), str(home), os.getuid(), self.expected, layout)
            self.assertFalse(list(home.rglob("xxx")))

    def test_short_reads_keep_record_boundaries(self):
        original, _ = self.transfer()
        read = os.read
        with patch.object(inventory.os, "read", side_effect=lambda fd, n: read(fd, min(n, 2))):
            fragmented, _ = self.transfer()
        self.assertEqual(fragmented, original)

    def prepare_fixture(self):
        manifest, data, layout, pin = self.transfer(framed=True)
        home = self.local_fixture("receiver")
        space = SimpleNamespace(f_bsize=inventory.BLOCK, f_frsize=inventory.BLOCK,
                                f_blocks=64512, f_files=61440, f_bfree=13501,
                                f_bavail=13501, f_ffree=17124)
        self.enterContext(patch.multiple(prepare, UID=os.getuid(), EXPECTED=self.expected,
                                         GAME=str(home)))
        self.enterContext(patch.object(inventory, "HOME", str(self.home)))
        self.enterContext(patch.object(os, "fstatvfs", return_value=space))
        return home, manifest + data, layout, pin, space

    def test_prepare_publish_and_check(self):
        home, payload, layout, pin, space = self.prepare_fixture()
        output = io.BytesIO()
        prepare.send(output, layout, pin)
        self.assertEqual(output.getvalue(), payload)
        self.assertEqual(prepare.game(None, layout, pin), 3)
        self.assertEqual(prepare.game(io.BytesIO(payload), layout, pin), 0)
        dest = home / prepare.INSTALLED
        self.assertEqual(list(home.iterdir()), [dest])
        root = dest / prepare.RUNTIME
        self.assertEqual((root / "r").read_bytes(), b"inert")
        self.assertEqual(os.readlink(root / "d" / "alias"), "../r")
        self.leaf.unlink()
        self.assertEqual(prepare.game(None, layout, pin), 0)
        before = dest.stat().st_ino
        repeated = io.BytesIO(payload)
        space.f_bavail = 0
        self.assertEqual(prepare.game(repeated, layout, pin), 4)
        self.assertEqual(repeated.tell(), 0)
        self.assertEqual(dest.stat().st_ino, before)
        (root / "r").write_bytes(b"other")
        for source in (None, io.BytesIO(payload)):
            with self.assertRaises(inventory.InvalidTree):
                prepare.game(source, layout, pin)
        self.assertEqual((root / "r").read_bytes(), b"other")

    def test_prepare_rejects_small_or_wrong_volume(self):
        home, payload, layout, pin, space = self.prepare_fixture()
        for field, value in (("f_bavail", 13500), ("f_ffree", 17123),
                             ("f_files", 24576), ("f_frsize", 4096)):
            with self.subTest(field=field), patch.object(space, field, value):
                source = io.BytesIO(payload)
                with self.assertRaises((OSError, inventory.InvalidTree)):
                    prepare.game(source, layout, pin)
                self.assertEqual(source.tell(), 0)
                self.assertFalse(list(home.iterdir()))

    def test_prepare_unfinished_transfer_rollback(self):
        home, payload, layout, pin, _ = self.prepare_fixture()
        unrelated = home / ".slr4-0123456789abcdef"
        unrelated.mkdir(mode=0o700)
        for data in (payload[:7], payload[:-1], payload + b"bad",
                     payload.replace(b"inert", b"other", 1)):
            with self.assertRaises(inventory.InvalidTree):
                prepare.game(io.BytesIO(data), layout, pin)
            self.assertEqual(list(home.iterdir()), [unrelated])

    def test_prepare_no_replace_even_when_destination_appears(self):
        home, payload, layout, pin, _ = self.prepare_fixture()
        actual = prepare.publish
        dest = home / prepare.INSTALLED

        def concurrent_publication(top, leaf):
            dest.mkdir(mode=0o700)
            actual(top, leaf)

        with patch.object(prepare, "publish", side_effect=concurrent_publication):
            with self.assertRaises(FileExistsError):
                prepare.game(io.BytesIO(payload), layout, pin)
        self.assertEqual(list(home.iterdir()), [dest])
        self.assertFalse(list(dest.iterdir()))

    def test_prepare_rollback_does_not_remove_replacement(self):
        home, payload, layout, pin, _ = self.prepare_fixture()
        replacement = home / "other"
        replacement.write_bytes(b"unrelated")

        def replace_inbox(top, leaf):
            os.replace(replacement, home / leaf / prepare.RUNTIME / "r")
            raise OSError("simulated publication failure")

        with patch.object(prepare, "publish", side_effect=replace_inbox):
            with self.assertRaises(inventory.InvalidTree):
                prepare.game(io.BytesIO(payload), layout, pin)
        candidate, = home.iterdir()
        self.assertNotEqual(candidate.name, prepare.INSTALLED)
        self.assertEqual((candidate / prepare.RUNTIME / "r").read_bytes(), b"unrelated")

    def test_prepare_existing_link_is_not_a_directory(self):
        home, payload, layout, pin, _ = self.prepare_fixture()
        dest = home / prepare.INSTALLED
        dest.symlink_to(self.home)
        with self.assertRaises((OSError, inventory.InvalidTree)):
            prepare.game(io.BytesIO(payload), layout, pin)
        self.assertEqual(os.readlink(dest), str(self.home))
        self.assertEqual(self.leaf.read_bytes(), b"inert")

    def test_package_preparation_only_adds_policy_and_verifiers(self):
        previous = {"/usr/bin/python3.12": b"python",
                    "/usr/lib/python3.12/ctypes/__init__.py": b"ctypes",
                    "/usr/share/usherb/approved-shell": b"unchanged"}
        volume = SimpleNamespace(files=previous.copy())
        packaging.add_prepare(volume)
        share = "/usr/share/usherb/"
        additions = {share + name for name in ("slr4-layout.sha256", "slr4-transfer.v1",
                                                "slr4_inventory.py", "slr4_stage.py", "slr4_prepare.py")}
        self.assertEqual(set(volume.files) - set(previous), additions)
        for name, value in previous.items():
            self.assertEqual(volume.files[name], value)
        for name in ("slr4-layout.sha256", "slr4-transfer.v1"):
            (self.home / name).write_bytes(volume.files[share + name])
        with patch.object(prepare, "SHARE", str(self.home)):
            self.assertEqual(prepare.policy(), (packaging.LAYOUT, packaging.TRANSFER))
        volume.files[share + "slr4-layout.sha256"] = bytes(32)
        with self.assertRaises(ValueError):
            packaging.add_prepare(volume)
        self.assertEqual(volume.files[share + "slr4-layout.sha256"], bytes(32))

    def test_guest_constants(self):
        ref = json.loads(metadata.REFERENCE.read_bytes())
        self.assertEqual(inventory.RELEASE, ref["release"])
        self.assertEqual(inventory.EXPECTED,
                         (sum(ref["counts"].values()), ref["logical_bytes"],
                          bytes.fromhex(ref["tree_sha256"])))
        self.assertEqual(Path(inventory.HOME, *inventory.ROOT),
                         Path("/home/steam/.local/share/Steam/steamapps/common/SteamLinuxRuntime_4"))

    def test_captured_bytes_are_exact(self):
        output = io.BytesIO()
        self.assertEqual(self.capture(output), self.expected[2])
        output.seek(0)
        observed = {}
        while True:
            kind, size, length = struct.unpack("<III", output.read(12))
            if not kind:
                self.assertEqual((size, length), (0, 0))
                break
            name = output.read(size).decode("utf-8")
            self.assertNotIn(name, observed)
            observed[name] = (kind, length, hashlib.sha256(output.read(length)).digest())
        self.assertEqual(observed, self.entries)
        self.assertEqual(output.read(), self.expected[2])
        # Mutation after the inventory cannot alter the captured bytes.
        self.data.write_bytes(b"changed")
        self.assertIn(b"payload", output.getvalue())
        with self.assertRaises(inventory.InvalidTree):
            self.capture()

    def test_replaced_entry_during_read(self):
        read = os.read
        inode = self.leaf.stat().st_ino
        changed = False

        def replace(fd, count):
            nonlocal changed
            data = read(fd, count)
            if not changed and os.fstat(fd).st_ino == inode:
                changed = True
                self.leaf.unlink()
                self.leaf.write_bytes(b"inert")
                self.leaf.chmod(0o700)
            return data

        output = io.BytesIO()
        with patch.object(inventory.os, "read", side_effect=replace), \
                self.assertRaises(inventory.InvalidTree):
            self.capture(output)
        self.assertTrue(changed)
        self.assertFalse(output.getvalue().endswith(bytes(12) + self.expected[2]))

    def test_previous_file_changed_before_second_pass(self):
        read = os.read
        last = self.leaf.stat().st_ino

        def update(fd, count):
            data = read(fd, count)
            if data and os.fstat(fd).st_ino == last:
                self.data.write_bytes(b"updated after capture")
            return data

        output = io.BytesIO()
        with patch.object(inventory.os, "read", side_effect=update), \
                self.assertRaises(inventory.InvalidTree):
            self.capture(output)
        self.assertIn(b"payload", output.getvalue())
        self.assertFalse(output.getvalue().endswith(bytes(12) + self.expected[2]))

    def test_short_staging_write(self):
        class Partial:
            @staticmethod
            def write(data):
                return len(data) - 1
        with self.assertRaises(inventory.InvalidTree):
            self.capture(Partial())

    def test_unknown_layout_reads_no_file_contents(self):
        # Even a same-length unexpected name invalidates the index.
        self.leaf.rename(self.root / "x")
        with patch.object(inventory.os, "read", side_effect=AssertionError("unexpected read")), \
                patch.object(inventory.os, "readlink", side_effect=AssertionError("unexpected link")), \
                self.assertRaises(inventory.InvalidTree):
            self.capture()

    def test_reject_outside_alias(self):
        os.link(self.data, self.home / "outside")
        with self.assertRaises(inventory.InvalidTree):
            self.capture()

    def test_literal_links_and_special_files(self):
        self.link.unlink()
        self.link.symlink_to("../x")
        with self.assertRaises(inventory.InvalidTree):
            self.capture()
        self.link.unlink()
        os.mkfifo(self.link)
        with self.assertRaises(inventory.InvalidTree):
            self.capture()

    def test_reject_redirected_library(self):
        actual = self.home / "elsewhere"
        self.root.rename(actual)
        self.root.symlink_to(actual)
        with self.assertRaises(inventory.InvalidTree):
            self.capture()

    def test_reject_extra_or_changed_mode(self):
        extra = self.root / "extra"
        extra.mkdir()
        with self.assertRaises(inventory.InvalidTree):
            self.capture()
        extra.rmdir()
        self.leaf.chmod(0o600)
        with self.assertRaises(inventory.InvalidTree):
            self.capture()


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
