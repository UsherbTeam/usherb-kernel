# SPDX-License-Identifier: GPL-2.0-only
"""Reference metadata for one authenticated SLR4 diagnostic image.

The root commits to exact relative names, file kinds, lengths and contents.
Follow no links. Represent each hard link by its owner's regular-file record,
so a distribution that copies identical bytes instead of linking them can
use the same reference. A future guest verifier must first pin immutable
bytes and exclude external aliases. Reopening paths after hashing is unsafe.
"""
import hashlib
import json
from pathlib import Path
import struct

import slr4_source as source

REFERENCE = Path(__file__).resolve().parents[1] / "tests/slr4-reference.json"
REFERENCE_SHA256 = "af4d297dac18bf04572c0e41e47b9412ccd84378c89969209083ab0cf999c075"
MAGIC = b"Usherb SLR4 tree v1\0"
EMPTY = hashlib.sha256(b"").digest()
DIRECTORY = (1, 0, EMPTY)
KINDS = {1: "directories", 2: "symlinks", 3: "data", 4: "programs"}


def tree_hash(records, *, layout=False):
    """Match the independent read-only M4 walk in tests/slr4_tree.h."""
    if not 0 < len(records) <= source.MAX_ENTRIES:
        raise ValueError("Invalid SLR4 tree count")
    tree = hashlib.sha256(b"Usherb SLR4 layout v1\0" if layout else MAGIC)
    tree.update(struct.pack("<I", len(records)))
    for path in sorted(records, key=lambda s: s.encode("utf-8")):
        name = path.encode("utf-8")
        kind, length, digest = records[path]
        parent = path.rpartition("/")[0]
        if (not name or source.relative(source.ROOT + "/" + path) != path
                or (parent and records.get(parent) != DIRECTORY)
                or kind not in KINDS or not 0 <= length <= 1 << 30
                or not isinstance(digest, bytes) or len(digest) != 32
                or (not length and digest != EMPTY) or (kind == 1 and length)
                or (kind == 2 and not 0 < length < 512)):
            raise ValueError("Invalid SLR4 tree record")
        tree.update(struct.pack("<III", kind, len(name), length))
        tree.update(name)
        if not layout:
            tree.update(digest)
    return tree.digest()


def reference(records, roles, os_release):
    root = tree_hash(records)
    counts = dict.fromkeys(KINDS.values(), 0)
    size = 0
    for kind, length, _ in records.values():
        counts[KINDS[kind]] += 1
        size += length
    policy = {}
    for path, (role, digest) in roles.items():
        if path not in records or records[path][0] != 4 or records[path][2] != digest:
            raise ValueError("SLR4 role does not identify a regular executable")
        policy[path] = [role, digest.hex()]
    if os_release not in records or records[os_release][0] != 3:
        raise ValueError("SLR4 OS identity must be a regular data file")
    return {
        "format": 1, "release": source.RELEASE, "archive_sha256": source.SHA256,
        "tree_sha256": root.hex(), "counts": counts, "logical_bytes": size,
        "os_release_sha256": records[os_release][2].hex(), "roles": policy,
    }


def compact(reference):
    return json.dumps(reference, ensure_ascii=True, sort_keys=True, separators=(",", ":"))


def verify(reference):
    """Require the reviewed diagnostic tree and role table as one unit.

    Compare the complete canonical bytes, including names. A list of only
    the launcher digests could silently ignore a changed library or an extra
    symlink. Never load code, newly approved roles or paths from the JSON.
    """
    raw = json.dumps(reference, ensure_ascii=True, sort_keys=True, indent=2) + "\n"
    if (hashlib.sha256(compact(reference).encode("ascii")).hexdigest() != REFERENCE_SHA256
            or raw.encode("ascii") != REFERENCE.read_bytes()):
        raise ValueError("SLR4 tree or role table differs from the reviewed reference")
    print("SLR4 verified pinned reference and typed roles", REFERENCE_SHA256, flush=True)


def report(reference):
    """Print only reproducible policy metadata after both tree walks agree."""
    data = compact(reference)
    checksum = hashlib.sha256(data.encode("ascii")).hexdigest()
    lines = [data[i:i + 320] for i in range(0, len(data), 320)]
    print("SLR4-METADATA SHA256", checksum, "bytes", len(data))
    for i, line in enumerate(lines, 1):
        print(f"SLR4-METADATA {i}/{len(lines)} {line}", flush=True)
