# SPDX-License-Identifier: GPL-2.0-only
"""Inspect Valve's signed stable installer on an isolated CI builder.

Never install it on the runner, run maintainer scripts, log into Steam or
copy the redistributable into a VM archive. Only inspect the file headers.
"""
import hashlib
import argparse
from pathlib import Path
import re
import subprocess as sp
import tarfile
import tempfile

REPO = "https://repo.steampowered.com/steam/"
# ValveSoftware/steam-for-linux#12050, Valve Linux packaging key (2025).
KEY = "DB23C56BF0F377FD02970A2A84706F31879D59CB"


def acquire(work, manifest):
    home = work / "gpg"
    home.mkdir(mode=0o700)
    gpg = ["gpg", "--homedir", home, "--batch"]
    sp.run(["curl", "-fsSL", "--retry", "3", "--max-time", "40",
            REPO + "archive/stable/steam.gpg", "-o", "keys"], check=True, cwd=work)
    sp.run([*gpg, "--import", work/"keys"], check=True)
    keyring = work/"valve.gpg"
    sp.run([*gpg, "--output", keyring, "--export", KEY], check=True)
    if not keyring.is_file() or not keyring.stat().st_size:
        raise RuntimeError("The pinned Valve signing key is not available")
    listed = sp.check_output([*gpg, "--with-colons", "--show-keys", keyring], text=True)
    fingerprints = [line.split(":")[9] for line in listed.splitlines()
                    if line.startswith("fpr:")]
    if not fingerprints or fingerprints[0] != KEY:
        raise RuntimeError("Unexpected Valve signing key")
    sources = work/"valve.list"
    sources.write_text(f"deb [arch=amd64 signed-by={keyring}] {REPO} stable steam\n")
    (work/"lists/partial").mkdir(parents=True)
    opts = ["-o", "Acquire::Retries=2", "-o", "Acquire::https::Timeout=25",
            "-o", f"Dir::Etc::sourcelist={sources}", "-o", "Dir::Etc::sourceparts=-",
            "-o", f"Dir::State::lists={work}/lists", "-o", "Dir::Cache::pkgcache=",
            "-o", "Dir::Cache::srcpkgcache=", "-o", "APT::Get::List-Cleanup=0",
            "-o", "APT::Update::Error-Mode=any"]
    sp.run(["apt-get", *opts, "update"], check=True, cwd=work)
    sp.run(["apt-get", *opts, "download", "steam-launcher"], check=True, cwd=work)
    package, = work.glob("steam-launcher*.deb")
    digest = hashlib.sha256(package.read_bytes()).hexdigest()
    index = sp.check_output(["apt-cache", *opts, "show", "steam-launcher"], text=True)
    if f"SHA256: {digest}" not in index.splitlines():
        raise RuntimeError("Valve installer hash does not match the signed index")
    if manifest is not None:
        record, = (r for r in index.split("\n\n") if f"SHA256: {digest}" in r.splitlines())
        relative, = (line[10:] for line in record.splitlines() if line.startswith("Filename: "))
        if not re.fullmatch(r"pool/[A-Za-z0-9._+%/~:-]+[.]deb", relative) or ".." in relative:
            raise RuntimeError("Unexpected Valve pool path")
        manifest.extend(["/steam/" + relative, str(package.stat().st_size), digest])
    print("Validated stable package", package.name, digest, flush=True)
    sp.run(["dpkg-deb", "-f", package, "Depends", "Recommends"], check=True)
    sp.run(["dpkg-deb", "-x", package, work/"package"], check=True)
    return work/"package"


def inspect(work, bootstrap=None, manifest_path=None):
    manifest = [] if manifest_path else None
    directory = acquire(work, manifest)
    programs = 0
    for archive in sorted(directory.rglob("*.tar*")):
        if archive.is_symlink() or not archive.is_file() or not tarfile.is_tarfile(archive):
            continue
        print("Valve archive", archive.relative_to(directory))
        with tarfile.open(archive, "r:*") as stream:
            for entry in stream:
                if not entry.isfile() or not 52 <= entry.size <= 128 << 20:
                    continue
                if Path(entry.name).name not in ("steam", "steamwebhelper", "steamerrorreporter"):
                    continue
                with stream.extractfile(entry) as src:
                    data = src.read()
                if not data.startswith(b"\x7fELF"):
                    continue
                target = work/"inspect.elf"
                target.write_bytes(data)
                info = sp.check_output(["readelf", "-Whld", target], text=True)
                print("Valve bootstrap", entry.name, len(data))
                if (bootstrap or manifest_path) and entry.name.removeprefix("./") == "ubuntu12_32/steam":
                    if (not data.startswith(b"\x7fELF\x01\x01") or data[18:20] != b"\x03\x00"
                            or "Requesting program interpreter: /lib/ld-linux.so.2]" not in info):
                        raise RuntimeError("Valve bootstrap ABI changed. Review the new binary first.")
                    if bootstrap:
                        with bootstrap.open("xb") as out:
                            out.write(data)
                    if manifest_path:
                        inner = str(archive.relative_to(directory))
                        if inner != "usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz":
                            raise RuntimeError("Unexpected bootstrap location")
                        if len(data) > 16 << 20 or len(manifest) != 3:
                            raise RuntimeError("Oversized or ambiguous bootstrap")
                        manifest.extend([str(len(data)), hashlib.sha256(data).hexdigest()])
                    print("Isolated diagnostic object", hashlib.sha256(data).hexdigest())
                for line in info.splitlines():
                    if any(s in line for s in ("Class:", "Machine:", "Requesting program interpreter", "NEEDED")):
                        print(line.strip())
                programs += 1
    if not programs:
        raise RuntimeError("No bootstrap ELF found in this installer. Check the package layout.")
    if bootstrap and not bootstrap.is_file():
        raise RuntimeError("No compatible client object for the diagnostic VM")
    if manifest_path:
        if len(manifest) != 5:
            raise RuntimeError("Cannot pin the official bootstrap")
        # Only the HTTPS path, lengths and digests enter the downloadable VM.
        manifest_path.write_text("\n".join(manifest) + "\n", encoding="ascii")
        print("Pinned Valve package", manifest[0], manifest[1])
    print("Installer inspection only. No Steam process has been started.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--diagnostic-object", type=Path)
    parser.add_argument("--manifest", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        inspect(Path(temp), args.diagnostic_object, args.manifest)
