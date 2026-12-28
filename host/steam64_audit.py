# SPDX-License-Identifier: GPL-2.0-only
"""Put the pinned amd64 bootstrap into the disposable test image as data."""
import hashlib
import os
import re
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


# Supplemental Valve stable package pins from the same
# steam_client_ubuntu12 and steam_client_steamrt64 release manifests.
# Only acquired on an explicitly enabled, disposable audit build.
UI_ARCHIVES = {
    "1792618285": (
        ("public_all.zip.f7b7316d122d96ff7f79b6eede24edd5b142d7bf", 32358846,
         "c3cf55bac18220f9c3587c91e94777d31968781c76628154794cf15a7de6f6a0"),
        ("strings_en_all.zip.e716a67d7fa91ba70490a6417e25d45c5435e393", 114150,
         "0c56193fac4fa518eaaac0dc66ecd21a3cee510ece85594b6c308f8d31ee98a3"),
        ("resources_all.zip.213fe769fd8484a0d149453c5655e70c1d13b086", 4301386,
         "769840cdb2b22ad9798a1a3950de2fe82b8b5d3d37389dcc9b1393f77480d67b"),
        ("resources_misc_all.zip.99ed79ed868d732d8e9e9a45444b8f003191e3dd", 4317962,
         "187e562403c7544af7162e08baf7677d030ad6f60947c2cdc7dcbcbf0a7a7fe6"),
        ("steamui_websrc_all.zip.24dd80531ce5c8cf19b5bfdd2e580ab55ebf8365", 35647879,
         "275f353463226631c3a43e90994f65a64262c30a961dccd257ccfc4b08f2f1a1"),
        ("strings_all.zip.ad0779a3a2612ae06fe66604b121245d3905fd12", 4014754,
         "5a5370f3b16675cc39d928d8557ff42f4f6caa427ea4d6bc7f98ee31d8ef9513"),
        ("sdl3_steamrt_ubuntu12.zip.f674af401dd2ff2eb5f22763ea0753308509c482", 137041,
         "941f160db583cafe700650d1183da86c2fc43e2270fe345d2dba0397750f67e8"),
        ("sdl3_ubuntu12.zip.1d478feaa17b420495cddd1678ff4645ff26e000", 16562054,
         "5560bab1af09d2f5a4dd7d9fd978c280fd2f4ef8579f3c65295db92e5037ec95"),
    ),
    "1797911173": (
        ("public_all.zip.58615cf79e79660c24bd52b9a4ea7bad06df11a6", 40125618,
         "8cd056dfe1a48bff9fa0e5c73d05ac033a80b4ede74adc86d68fd92fdc273e2e"),
        ("strings_en_all.zip.feda688b91f12c45b6e576c6ca63705793617543", 114068,
         "920283d1b37cd256b9f9bb48a81dea72da0cf7cca86cfefcb2313d9433713146"),
        ("resources_all.zip.d6e6d644ba4775d6bc332e8ef44350f712b6b5ff", 5052813,
         "9fe0c18fcc82eec390fc34c3844663811382dfc8a80320365814241f21d9dd19"),
        ("resources_misc_all.zip.99ed79ed868d732d8e9e9a45444b8f003191e3dd", 4317962,
         "187e562403c7544af7162e08baf7677d030ad6f60947c2cdc7dcbcbf0a7a7fe6"),
        ("steamui_websrc_all.zip.ef2d9d2258c018527c8541cf5729f0d65cc64e86", 43484619,
         "cb98bec367eb9f2974262d95b8213a6645773618ae4cf44d655f20cc6c678411"),
        ("strings_all.zip.01b7e41cc54efb5a5b8f3166e52d4eeb282d042e", 3991708,
         "d80a34e48bf95c2b03cc5d5ab70977002013c044a0081e27fed5b8c26fb363a5"),
        ("sdl3_steamrt_steamrt64.zip.cd2567a63abd2d38669e14d82b6a77968ac276f5", 1171167,
         "1501c55e0edd5b1db9f49129c673a1b65e079fe09d771eeb4eaab0992440b059"),
        ("sdl3_steamrt64.zip.fa7ba004d646c65cf35100ac870cb08fe89e311b", 16398170,
         "1fbcb6be71a998c7e4dcfffa68a20f60ee5380cd32a515782cb908221882aaf8"),
    ),
}

FONTS = (
    "clientui/fonts/GoNotoKurrent-Regular.ttf",
    "clientui/fonts/GoNotoKurrent-Bold.ttf",
    "clientui/fonts/clientui.uifont",
)
STRINGS = "public/steambootstrapper_english.txt"
SDL = ("steamrt64/libSDL3.so.0", "steamrt64/libSDL3_ttf.so.0")


def collect_ui(work, version, prefix):
    """Read only fixed members from the matching authenticated ZIPs.

    These are the client fonts, English updater strings and two libraries
    requested by CSdlUpdateUI. Do not follow ZIP symlinks. The Ubuntu
    bridge's SDL_ttf member is a relative link to its ubuntu12_64 build.
    """
    ttf = "ubuntu12_64/libSDL3_ttf.so.0" if version == "1792618285" else SDL[1]
    data_paths = (*FONTS, STRINGS)
    libs = (SDL[0], ttf)
    files = {}
    bins, = (pin for pin in ARCHIVES if pin[0].startswith("bins_" + prefix.removeprefix("steam_")))
    for pin in (*UI_ARCHIVES[version], bins):
        paths = libs if pin[0].startswith(("sdl3_", "bins_")) else data_paths
        if all(path in files for path in paths):
            continue
        archive = work / "ui.zip"
        if not acquire(archive, *pin):
            continue
        with zipfile.ZipFile(archive) as package:
            seen = set()
            for item in package.infolist():
                name = item.filename.replace("\\", "/").removeprefix("./")
                if name not in paths:
                    continue
                if (name in seen or item.is_dir() or not 8 <= item.file_size <= 32 << 20 or
                        ((item.external_attr >> 16) & 0o170000) not in (0, 0o100000)):
                    raise ValueError(f"Unexpected Valve UI member {name} in {pin[0]}")
                seen.add(name)
                data = package.read(item)
                if name in libs:
                    if (not data.startswith(b"\x7fELF\x02\x01\x01") or
                            data[16:20] != b"\x03\0\x3e\0"):
                        raise ValueError(f"Expected an amd64 shared library for {name}")
                elif data.startswith((b"\x7fELF", b"#!")):
                    raise ValueError(f"Expected non-executable data for {name}")
                if name in files and files[name] != data:
                    raise ValueError(f"Conflicting Valve UI member {name}")
                files[name] = data
                print("Valve audit UI", version, name, len(data), hashlib.sha256(data).hexdigest())
    # No substitute resources or unofficial binaries for expired archives.
    # An absent asset must fail its offline test, not the unrelated VM builds.
    for name in (*data_paths, *libs):
        if name not in files:
            print(f"::warning::Missing Valve audit UI member for {version}: {name}")
    if ttf in files and ttf != SDL[1]:
        files[SDL[1]] = files.pop(ttf)
    return files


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
            # Keep diagnostics limited to font file names. Do not fetch
            # or install additional files based on strings in the image.
            refs = re.findall(rb"[\w./-]{1,96}\.(?:ttf|otf|uifont)\0", data, re.I)
            print("Updater font references", version, sorted(set(p[:-1] for p in refs))[:10])
            base = "/opt/audit/steam64-" + version
            volume.files[base] = HEADER + data
            for member, payload in collect_ui(work, version, prefix).items():
                volume.files[base + "-ui/" + member] = HEADER + payload
            print("Isolated Valve amd64 audit data", version, size, digest)
        program = work / "prepare-steam64"
        sp.run(["gcc", "-O2", "-fno-pie", "-no-pie", "-Wall", "-Wextra",
                "tests/steam64.c", "-o", program], check=True)
        volume.files["/opt/audit/prepare-steam64"] = program.read_bytes()
