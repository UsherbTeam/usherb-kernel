# SPDX-License-Identifier: GPL-2.0-only
"""Offline tests for the Arch HTTPS fallback. No live sockets or Pacman needed."""
from collections import Counter
import hashlib
import io
from pathlib import Path
import ssl
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch
from urllib.error import HTTPError, URLError
from urllib.request import Request

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import archmirror as mirror

CORE = "https://geo.mirror.pkgbuild.com/core/os/x86_64/"
EXTRA = "https://geo.mirror.pkgbuild.com/extra/os/x86_64/"
PAYLOAD = b"package bytes, never executed"
DIGEST = hashlib.sha256(PAYLOAD).hexdigest()


def entry(name="demo", version="1.0-1", arch="any", **changes):
    fields = dict(NAME=name, VERSION=version, ARCH=arch, SHA256SUM=DIGEST,
                  CSIZE=len(PAYLOAD), FILENAME=f"{name}-{version}-{arch}.pkg.tar.zst")
    fields.update(changes)
    desc = "".join(f"%{key}%\n{value}\n\n" for key, value in fields.items()
                   if value is not None)
    return f"{name}-{version}/desc", desc.encode("ascii")


def index(*entries):
    image = io.BytesIO()
    with tarfile.open(fileobj=image, mode="w:gz") as tar:
        for name, data in entries:
            member = tarfile.TarInfo(name)
            member.size = len(data)
            tar.addfile(member, io.BytesIO(data))
    return image.getvalue()


class Response(io.BytesIO):
    status = 200

    def __init__(self, url, data, headers=None):
        super().__init__(data)
        self.url = url
        self.headers = headers if headers is not None else {"Content-Length": str(len(data))}

    def geturl(self):
        return self.url


class ArchMirror(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.files = {CORE + "core.db": index(entry()), EXTRA + "extra.db": index(),
                      CORE + "demo-1.0-1-any.pkg.tar.zst": PAYLOAD}
        self.calls = Counter()
        stub = patch.object(mirror, "build_opener", return_value=self)
        self.opener = stub.start()
        self.addCleanup(stub.stop)

    def open(self, request, timeout):
        self.assertGreater(timeout, 0)
        url = request.full_url
        self.calls[url] += 1
        data = self.files[url]
        if isinstance(data, list):
            data = data.pop(0)
        if isinstance(data, BaseException):
            raise data
        return Response(url, data)

    def test_snapshot_only_for_missing_neofetch(self):
        older = mirror.NEOFETCH_ARCHIVE
        self.files[older + "extra.db"] = index(entry("neofetch", "7.1.0-2"), entry("other"))
        self.files[older + "neofetch-7.1.0-2-any.pkg.tar.zst"] = PAYLOAD
        path, version, arch = mirror.fetch("neofetch", self.work)
        self.assertEqual((path.read_bytes(), version, arch), (PAYLOAD, "7.1.0-2", "any"))
        with self.assertRaisesRegex(ValueError, "No matching"):
            mirror.fetch("other", self.work)
        self.files[older + "neofetch-7.1.0-2-any.pkg.tar.zst"] = b"wrong"
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            mirror.fetch("neofetch", self.work)

    def test_both_repos_and_scoped_cache(self):
        self.files[EXTRA + "extra.db"] = index(entry("neofetch-doc"), entry("neofetch", "7.1.0-1"),
                                               entry("python", "3.14.2-1", "x86_64"))
        self.files[EXTRA + "neofetch-7.1.0-1-any.pkg.tar.zst"] = PAYLOAD
        self.files[EXTRA + "python-3.14.2-1-x86_64.pkg.tar.zst"] = PAYLOAD
        for name, version, arch in (("neofetch", "7.1.0-1", "any"),
                                    ("python", "3.14.2-1", "x86_64"), ("demo", "1.0-1", "any")):
            path, actual, cpu = mirror.fetch(name, self.work)
            self.assertEqual((actual, cpu), (version, arch))
            self.assertEqual(path.parent, self.work)
            self.assertTrue(path.name.endswith(".pkg.tar.zst"))
            self.assertEqual(path.read_bytes(), PAYLOAD)
        self.assertEqual(self.calls[CORE + "core.db"], 1)
        self.assertEqual(self.calls[EXTRA + "extra.db"], 1)
        with tempfile.TemporaryDirectory() as fresh:
            mirror.fetch("demo", Path(fresh))
        self.assertEqual(self.calls[CORE + "core.db"], 2)

    def test_reject_bad_names_before_network(self):
        for name in ("", "A", "../demo", "--x", "a/b", "a%2fb", "a" * 64):
            with self.subTest(name=name), self.assertRaises(ValueError):
                mirror.fetch(name, self.work)
        self.assertFalse(self.calls)

    def test_no_prefix_or_mismatched_name(self):
        self.files[CORE + "core.db"] = index(entry("demo-data"), entry(NAME="another"))
        with self.assertRaisesRegex(ValueError, "No matching"):
            mirror.fetch("demo", self.work)
        self.assertEqual(sum(self.calls.values()), 2)

    def test_untrusted_record_fields_never_form_urls(self):
        for fields in ({"FILENAME": "../target.pkg.tar.zst"}, {"FILENAME": "https://bad.example/x"},
                       {"FILENAME": "demo-1.0-1-x86_64.pkg.tar.zst"}, {"VERSION": "2.0-1"},
                       {"ARCH": "arm"}, {"SHA256SUM": None}, {"SHA256SUM": "a" * 63},
                       {"CSIZE": mirror.PACKAGE_LIMIT + 1}):
            with self.subTest(fields=fields), tempfile.TemporaryDirectory() as work:
                self.files[CORE + "core.db"] = index(entry(**fields))
                with self.assertRaises(ValueError):
                    mirror.fetch("demo", Path(work))
        self.assertEqual(set(self.calls), {CORE + "core.db"})

    def test_duplicate_fields_and_unsafe_tar_path(self):
        path, data = entry()
        for item in ((path, data + b"%ARCH%\nany\n\n"), ("../" + path, data)):
            self.files[CORE + "core.db"] = index(item)
            with tempfile.TemporaryDirectory() as work, self.assertRaises(ValueError):
                mirror.fetch("demo", Path(work))

    def test_checksum_mismatch_discards_partial_file(self):
        self.files[CORE + "core.db"] = index(entry(SHA256SUM="0" * 64))
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            mirror.fetch("demo", self.work)
        self.assertFalse(list(self.work.glob("*.pkg.tar.zst")))
        self.assertEqual(sum(self.calls.values()), 2)

    def test_transfer_limits_and_truncation(self):
        for headers in ({}, {"Content-Length": "10"}, {"Content-Length": "2"}):
            with self.subTest(headers=headers), self.assertRaises(ValueError):
                mirror.transfer(Response(CORE, b"abcd", headers), io.BytesIO(), 3,
                                "Too large", float("inf"))
        with self.assertRaises(ValueError):
            mirror.transfer(Response(CORE, b"ab", {"Content-Length": "3"}), io.BytesIO(), 3,
                            "Too large", float("inf"))
        with patch.object(mirror, "DB_LIMIT", 4), self.assertRaisesRegex(ValueError, "database"):
            mirror.fetch("demo", self.work)
        self.assertFalse((self.work / "core.db").exists())

    def test_https_redirects_only(self):
        handler = mirror.HTTPSOnly()
        for dest in ("http://example.org/a", "file:///tmp/x", "https://user:pass@example.org/x"):
            with self.subTest(url=dest), self.assertRaises(ValueError):
                handler.redirect_request(Request(CORE), None, 302, "redirect", {}, dest)
        good = handler.redirect_request(Request(CORE), None, 302, "redirect", {}, EXTRA)
        self.assertEqual(good.full_url, EXTRA)
        with self.assertRaises(ValueError):
            mirror.transfer(Response("http://example.org", b"xx"), io.BytesIO(), 3,
                            "Too large", float("inf"))

    def test_only_transient_errors_retry(self):
        url = CORE + "core.db"
        self.files[url] = [HTTPError(url, 503, "retry", {}, None), self.files[url]]
        with patch.object(mirror.time, "sleep"):
            mirror.fetch("demo", self.work)
        self.assertEqual(self.calls[url], 2)
        for error in (URLError(ssl.SSLCertVerificationError("untrusted")),
                      HTTPError(url, 404, "absent", {}, None)):
            self.files[url] = error
            self.calls.clear()
            with tempfile.TemporaryDirectory() as work, self.assertRaises(ValueError):
                mirror.fetch("demo", Path(work))
            self.assertEqual(self.calls[url], 1)


if __name__ == "__main__":
    unittest.main()
