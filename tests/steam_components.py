# SPDX-License-Identifier: GPL-2.0-only
"""Compare the release indexer to the guest code using synthetic files."""
import hashlib
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "host"))
import steam_client as client


def main(work):
    sp.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", str(ROOT / "tests/steam_components.c"),
            "-o", "check", "-lcrypto"], cwd=work, check=True)
    root = work / "ui"
    root.mkdir()
    ui, records = {}, []
    for channel in ("bridge", "current"):
        pin = next(pin for pin, branch in client.UI_BRANCHES.items() if branch == channel)
        files = {name: (name + "-" + channel).encode() * 23001 for name in client.UI_FILES}
        digest = hashlib.sha256(files["steam"]).hexdigest()
        records.append(("amd64", "steamrt64/steam", len(files["steam"]), digest))
        with zipfile.ZipFile(work / "sample", "w") as archive:
            for name, data in files.items():
                archive.writestr("steamrt64/" + name, data)
                (root / name).write_bytes(data)
        with zipfile.ZipFile(work / "sample") as archive:
            for member in archive.infolist():
                client.component(ui, pin, archive, member, member.filename)
            try:
                client.component(ui, pin, archive, member, member.filename)
            except ValueError:
                pass
            else:
                raise RuntimeError("Duplicate UI component accepted")
    index = client.ui_manifest(ui, records)

    def verify(expected, *, manifest=index, key=digest):
        result = sp.run(["./check", key], input=manifest, cwd=work, capture_output=True, timeout=15)
        if result.returncode != int(expected == 0) or result.stdout != f"{expected}\n".encode():
            raise RuntimeError((result.returncode, result.stdout, result.stderr))

    verify(5)
    verify(0, key=records[0][3])
    verify(0, key="a" * 64)
    verify(0, manifest=index + index)
    verify(0, manifest=index.replace(b"steamclient.so ", b"../steamclient.so "))
    verify(0, manifest=b"\n".join(line for line in index.splitlines() if b"steamui.so " not in line))
    for name in client.UI_FILES[1:]:
        path = root / name
        original = path.read_bytes()
        path.write_bytes(original[:131073] + b"!" + original[131074:])
        verify(0)
        path.write_bytes(original[:-1])
        verify(0)
        path.write_bytes(original + b"!")
        verify(0)
        path.unlink()
        verify(0)
        (work / "other").write_bytes(original)
        path.symlink_to("../other")
        verify(0)
        path.unlink()
        path.write_bytes(original)
    verify(5)
    print("Steam component set, release binding, file type and streaming SHA256 OK")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        main(Path(work))
