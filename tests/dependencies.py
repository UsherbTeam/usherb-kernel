# SPDX-License-Identifier: GPL-2.0-only
"""Offline tests. Run with python3 tests/dependencies.py from a checkout."""
from pathlib import Path
import struct
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import dependencies as deps

BASE = 0x400000
DYNAMIC = 64 + 2 * 56
LIB = "lib/x86_64-linux-gnu/"


def elf(*names, static=False):
    """Sectionless ELF64 fixture. Addresses differ from file offsets."""
    strings = bytearray(b"\0")
    tags = []
    for name in names:
        tags.append((1, len(strings)))
        strings.extend(name.encode("ascii") if isinstance(name, str) else name)
        strings.append(0)
    addr = BASE + DYNAMIC + (len(tags) + 3) * 16
    tags.extend(((5, addr), (10, len(strings)), (0, 0)))
    dynamic = b"".join(struct.pack("<QQ", *pair) for pair in tags)
    count = 1 if static else 2
    size = 64 + count * 56 + (0 if static else len(dynamic) + len(strings))
    data = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\x02\x01\x01",
                       2 if static else 3, 62, 1, BASE, 64, 0, 0, 64, 56, count, 0, 0, 0)
    data += struct.pack("<IIQQQQQQ", 1, 5, 0, BASE, BASE, size, size, 4096)
    if static:
        return data
    data += struct.pack("<IIQQQQQQ", 2, 4, DYNAMIC, BASE + DYNAMIC, 0,
                        len(dynamic), len(dynamic), 8)
    return data + dynamic + strings


class Metadata(unittest.TestCase):
    def test_static_pie_and_duplicates(self):
        self.assertEqual(deps.needed(elf(static=True)), ())
        self.assertEqual(deps.needed(elf()), ())
        self.assertEqual(deps.needed(elf("libm.so.6", "libstdc++.so.6", "libm.so.6")),
                         ("libm.so.6", "libstdc++.so.6"))

    def test_truncation_and_offsets(self):
        good = elf("libjq.so.1")
        for size in range(len(good)):
            with self.assertRaises(ValueError):
                deps.needed(good[:size])
        for offset, fmt, value in (
            (4, "B", 1), (5, "B", 2), (18, "H", 183),
            (32, "Q", 2**64 - 1), (54, "H", 0), (56, "H", 65535),
            (64 + 56 + 8, "Q", 0),       # PT_DYNAMIC offset disagrees with VA
            (DYNAMIC + 8, "Q", 9999),    # DT_NEEDED outside string table
            (DYNAMIC + 24, "Q", 1),      # unmapped DT_STRTAB
            (DYNAMIC + 40, "Q", 4),      # NUL outside DT_STRSZ
            (DYNAMIC + 48, "Q", 21),     # missing DT_NULL
        ):
            data = bytearray(good)
            struct.pack_into("<" + fmt, data, offset, value)
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                deps.needed(bytes(data))

    def test_unsafe_names_and_counts(self):
        for name in (b"", b"../libjq.so.1", b"-o", b"lib\xff", b"lib\n", b"a" * 128):
            with self.subTest(name=name), self.assertRaises(ValueError):
                deps.needed(elf(name))
        with self.assertRaises(ValueError):
            deps.needed(elf(*(["libc.so.6"] * 129)))


class Resolution(unittest.TestCase):
    def resolve(self, manager, names, packages, expected, missing=()):
        files = {"usr/bin/example": (True, elf(*names))}
        calls = []

        def add(package):
            calls.append(package)
            for name, needed in packages[package].items():
                files[LIB + name] = (False, elf(*needed))

        self.assertEqual(deps.resolve(manager, files, add), list(missing))
        self.assertEqual(calls, expected)

    def test_jq(self):
        self.resolve("apt", ["libjq.so.1", "libc.so.6"], {
            "libjq1": {"libjq.so.1": ["libonig.so.5", "libm.so.6"]},
            "libonig5": {"libonig.so.5": ["libc.so.6"]},
        }, ["libjq1", "libonig5"])
        self.resolve("pacman", ["libonig.so.5"], {
            "oniguruma": {"libonig.so.5": []},
        }, ["oniguruma"])

    def test_multiple_providers_and_cycles(self):
        self.resolve("apt", ["libsqlite3.so.0", "libreadline.so.8"], {
            "libreadline8t64": {"libreadline.so.8": ["libtinfo.so.6"]},
            "libtinfo6": {"libtinfo.so.6": []},
            "libsqlite3-0": {"libsqlite3.so.0": ["libz.so.1"]},
        }, ["libreadline8t64", "libsqlite3-0", "libtinfo6"])
        self.resolve("pacman", ["libzstd.so.1"], {
            "zstd": {"libzstd.so.1": ["liblz4.so.1"]},
            "lz4": {"liblz4.so.1": ["libzstd.so.1"]},
        }, ["zstd", "lz4"])

    def test_siblings_optional_libraries_and_base(self):
        self.resolve("apt", ["libbrotlicommon.so.1", "libbrotlidec.so.1"], {
            "libbrotli1": {"libbrotlidec.so.1": ["libbrotlicommon.so.1"],
                           "libbrotlicommon.so.1": [], "liboptional.so": ["libjq.so.1"]},
        }, ["libbrotli1"])
        files = {LIB + "liboptional.so": (False, b"not inspected")}
        self.assertEqual(deps.resolve("apt", files, self.fail), [])
        files["bin/tool"] = (True, elf(*sorted(deps.BASE)))
        self.assertEqual(deps.resolve("apt", files, self.fail), [])

    def test_missing_and_no_progress(self):
        self.resolve("apt", ["libunknown.so", "libjq.so.1", "libabc.so", "libabc.so"],
                     {"libjq1": {"libjq.so.2": []}}, ["libjq1"],
                     ["libabc.so", "libjq.so.1", "libunknown.so"])

    def test_fallback_candidates_and_shared_quota(self):
        files = {"bin/sample": (True, elf("libalpha.so.1"))}
        calls = []

        def provider(package, required=None):
            calls.append((package, required))
            if package == "libalpha1":
                files[LIB + required] = (False, elf("libonig.so.5"))
            elif package == "libonig5":
                files[LIB + "libonig.so.5"] = (False, elf())

        def discover(name):
            return ("other", "libalpha1") if name == "libalpha.so.1" else ()

        self.assertEqual(deps.resolve("apt", files, provider, discover), [])
        self.assertEqual(calls, [("other", "libalpha.so.1"), ("libalpha1", "libalpha.so.1"),
                                 ("libonig5", None)])
        files = {"bin/sample": (True, elf("libalpha.so.1"))}
        with patch.object(deps, "MAX_PACKAGES", 2):
            with self.assertRaisesRegex(ValueError, "Dependency limit"):
                deps.resolve("apt", files, provider, discover)

    def test_quota_and_invalid_requests(self):
        with patch.object(deps, "MAX_PACKAGES", 1):
            with self.assertRaisesRegex(ValueError, "^Dependency limit exceeded$"):
                self.resolve("apt", ["libjq.so.1"], {
                    "libjq1": {"libjq.so.1": ["libonig.so.5"]},
                }, [])
        with self.assertRaises(ValueError):
            deps.resolve("other", {}, self.fail)
        with self.assertRaises(ValueError):
            deps.resolve("apt", {"bin/example": (True, b"bad")}, self.fail)


if __name__ == "__main__":
    unittest.main()
