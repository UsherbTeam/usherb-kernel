# SPDX-License-Identifier: GPL-2.0-only
"""Package the local SLR4 verifier without a downloader or execution roles."""
import hashlib
import json
from pathlib import Path
import struct

ROOT = Path(__file__).resolve().parents[1]
REFERENCE = ROOT / "tests/slr4-reference.json"
REFERENCE_SHA256 = "af4d297dac18bf04572c0e41e47b9412ccd84378c89969209083ab0cf999c075"
# Metadata confirmed by the separate, offline guest checks in 73n and 73o.
LAYOUT = bytes.fromhex("3961e5584da1ddfff1b9764d7ca5c72c1978883d71e2d604e6cacc30895df2e8")
TRANSFER = (19560, bytes.fromhex("d27b74a2224bd2eb2faab0d1dfb751c0b9325a97082aa3fcbd9e09e8d78fe351"))


def add_prepare(volume):
    """Call after add_proton. Never change approved-* or install a Valve file."""
    files = volume.files
    if not files.get("/usr/bin/python3.12") or not files.get("/usr/lib/python3.12/ctypes/__init__.py"):
        raise ValueError("SLR4 prepare requires the packaged Python interpreter and ctypes")
    raw = REFERENCE.read_bytes()
    reference = json.loads(raw)
    compact = json.dumps(reference, ensure_ascii=True, sort_keys=True, separators=(",", ":"))
    if (hashlib.sha256(compact.encode("ascii")).hexdigest() != REFERENCE_SHA256
            or raw != (json.dumps(reference, ensure_ascii=True, sort_keys=True, indent=2) + "\n").encode("ascii")):
        raise ValueError("Changed SLR4 metadata reference")

    payloads = {"slr4-layout.sha256": LAYOUT, "slr4-transfer.v1": struct.pack("<I32s", *TRANSFER)}
    for name in ("slr4_inventory.py", "slr4_stage.py", "slr4_prepare.py"):
        code = (ROOT / "examples" / name).read_bytes()
        compile(code, name, "exec")
        payloads[name] = code
    inventory = payloads["slr4_inventory.py"]
    if any(reference[key].encode("ascii") not in inventory for key in ("tree_sha256", "release")):
        raise ValueError("SLR4 verifier and metadata target different releases")
    additions = {"/usr/share/usherb/" + key: value for key, value in payloads.items()}
    for key, value in additions.items():
        if key in files and files[key] != value:
            raise ValueError("Conflicting SLR4 verifier input")
    files.update(additions)
