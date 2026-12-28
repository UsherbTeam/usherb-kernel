# SPDX-License-Identifier: GPL-2.0-only
"""Put the pinned amd64 bootstrap into the disposable test image as data."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import zipfile

from steam_client import ARCHIVES, SHARE, acquire, inspect

# One client per VM. The first is installed by the i386 updater and the
# second is the subsequent amd64 channel. Use the same reviewed archive
# pins as the launcher and keep the data outside the guest's PATH.
RELEASES = {
    "1792618285": "steam_steamrt_ubuntu12.zip.",
    "1797911173": "steam_steamrt_steamrt64.zip.",
}
CLIENT = "steamrt64/steam"
HEADER = b"USHERB-STEAM64\n"


def add_steam64_audit(volume):
    if os.environ.get("NATIVE_DIAGNOSTICS") != "1" or not os.environ.get("USHERB_ELF_AUDIT"):
        raise ValueError("Steam audit data is restricted to the disposable diagnostic VM")
    manifest = volume.files[SHARE + "steam.clients"].splitlines()
    hashes = volume.files.get(SHARE + "approved-amd64", b"")
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        for version, prefix in RELEASES.items():
            pin, = (entry for entry in ARCHIVES if entry[0].startswith(prefix))
            archive = work / "package.zip"
            if not acquire(archive, *pin):
                continue
            with zipfile.ZipFile(archive) as package:
                item, = (e for e in package.infolist()
                         if e.filename.replace("\\", "/").removeprefix("./") == CLIENT)
                if not 64 <= item.file_size <= 16 << 20 or item.is_dir():
                    raise ValueError(f"Unexpected Valve client size for {version}")
                data = package.read(item)
            arch, name, size, digest = inspect(work, CLIENT, data)
            if (arch != "amd64" or f"{name} {size} {digest}".encode("ascii") not in manifest or
                    bytes.fromhex(digest) not in {hashes[i:i+32] for i in range(0, len(hashes), 32)}):
                raise ValueError(f"Valve client {version} is not approved by the release image")
            # The disk builder classifies direct ELF and #! objects as executable.
            # An envelope makes this a data-only resource until the guest
            # copies it into an empty, user-owned installation and verifies it.
            volume.files["/opt/audit/steam64-" + version] = HEADER + data
            print("Isolated Valve amd64 audit data", version, size, digest)
        program = work / "prepare-steam64"
        sp.run(["gcc", "-O2", "-fno-pie", "-no-pie", "-Wall", "-Wextra",
                "tests/steam64.c", "-o", program], check=True)
        volume.files["/opt/audit/prepare-steam64"] = program.read_bytes()
