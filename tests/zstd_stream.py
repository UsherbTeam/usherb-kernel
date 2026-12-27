# SPDX-License-Identifier: GPL-2.0-only
"""Offline tests for package decompression. No zstd executable needed."""
import ctypes as c
import io
from pathlib import Path
import random
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import zstd_stream as reader

# Standard single-segment Zstandard frames with raw and RLE blocks.
HELLO = bytes.fromhex("28 b5 2f fd 20 05 29 00 00") + b"hello"
REPEAT = bytes.fromhex("28 b5 2f fd a0 a0 86 01 00 03 35 0c 41")  # 100,000 A's


def compress(data):
    """Make an ordinary compressed tar frame with the system library."""
    lib = c.CDLL("libzstd.so.1")
    lib.ZSTD_compress.argtypes = [c.c_void_p, c.c_size_t, c.c_char_p, c.c_size_t, c.c_int]
    lib.ZSTD_compress.restype = c.c_size_t
    out = c.create_string_buffer(2 * len(data) + 1024)
    size = lib.ZSTD_compress(out, len(out), data, len(data), 3)
    if not 0 < size <= len(out):
        raise AssertionError("Could not generate test frame")
    return out.raw[:size]


class StreamTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / "probe.pkg.tar.zst"

    def test_concatenated_frames_and_eof(self):
        self.path.write_bytes(HELLO + REPEAT + HELLO)
        with reader.open_zstd(self.path) as stream:
            self.assertEqual(stream.read(0), b"")
            self.assertEqual(stream.read(2), b"he")
            prefix = bytearray(3)
            self.assertEqual(stream.readinto(prefix), 3)
            self.assertEqual(prefix, b"llo")
            self.assertEqual(stream.read(65536), b"A" * 65536)
            self.assertEqual(stream.read(65536), b"A" * 34464 + b"hello")
            self.assertEqual(stream.read(65536), b"")
            self.assertEqual(stream.read(), b"")
        self.assertTrue(stream.closed)

    def test_tar_stream_and_partial_close(self):
        # Exercise both input refills and buffered output flushes.
        data = random.Random(7).randbytes(180000) + bytes(range(256)) * 1024
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w") as archive:
            entry = tarfile.TarInfo("usr/bin/probe")
            entry.size = len(data)
            archive.addfile(entry, io.BytesIO(data))
        self.path.write_bytes(compress(buf.getvalue()))
        with reader.open_zstd(self.path) as stream:
            with tarfile.open(fileobj=stream, mode="r|") as archive:
                entry = archive.next()
                self.assertEqual(entry.name, "usr/bin/probe")
                self.assertEqual(archive.extractfile(entry).read(), data)
            while stream.read(65536):
                pass
        with reader.open_zstd(self.path) as stream:
            self.assertEqual(stream.read(3), b"usr")
        self.assertTrue(stream.closed)

    def test_invalid_truncated_and_damaged(self):
        bad_checksum = HELLO[:4] + b"\x24" + HELLO[5:] + bytes(4)
        for data in (b"", b"not zstd", HELLO[:3], HELLO[:-1], REPEAT[:-1],
                     HELLO + REPEAT[:-1], HELLO + b"garbage", bad_checksum):
            with self.subTest(data=data), self.assertRaises((ValueError, EOFError)):
                self.path.write_bytes(data)
                with reader.open_zstd(self.path) as stream:
                    while stream.read(65536):
                        pass

    def test_limit_counts_all_frames_and_allows_exact_eof(self):
        with patch.object(reader, "MAX_OUTPUT", 5):
            self.path.write_bytes(HELLO)
            with reader.open_zstd(self.path) as stream:
                self.assertEqual(stream.read(), b"hello")
            self.path.write_bytes(HELLO + HELLO)
            with reader.open_zstd(self.path) as stream:
                self.assertEqual(stream.read(5), b"hello")
                with self.assertRaisesRegex(ValueError, "output limit"):
                    stream.read(1)


if reader._stdlib is not None:
    # Python 3.14+ also exercises the fallback used on Ubuntu 24.04.
    class NativeTests(StreamTests):
        def setUp(self):
            super().setUp()
            self.enterContext(patch.object(reader, "_stdlib", None))


if __name__ == "__main__":
    unittest.main()
