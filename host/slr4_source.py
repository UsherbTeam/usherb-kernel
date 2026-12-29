# SPDX-License-Identifier: GPL-2.0-only
"""Valve's public Steam Linux Runtime 4, for disposable CI probes only.

Valve documents the depot archive in ValveSoftware/steam-runtime at
doc/reporting-steamlinuxruntime-bugs.md, "Changing the runtime version".
Fixed release and SHA-256 independently cross-checked against the published
manifests geoffwoollams/pogue@6c76a45/src/runners.txt and
riccardobl/jaime-canopy-demo@b6ea3df/gradle/libs/desktop-release.gradle.
No executable, archive or manifest is fetched from either project.
"""
import argparse
from contextlib import contextmanager
import hashlib
import os
import re
import ssl
import tarfile
import tempfile
import time
import urllib.error
import urllib.request

RELEASE = "4.0.20261110.268882"
ROOT = "SteamLinuxRuntime_4"
ARCHIVE = ROOT + ".tar.xz"
SHA256 = "44ac1a893aab6d8b602e08f36e857c1aaae268a7842731683b09db83dc627f24"
SOURCE = f"https://repo.steampowered.com/steamrt4/images/{RELEASE}/"
HOME = "/home/games/" + ROOT
MAX_ARCHIVE = 1536 << 20
MAX_BYTES = 6 << 30
MAX_ENTRIES = 61440
BLOCK = 128 << 10


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def _open(name, method="GET"):
    tls = ssl.create_default_context()
    tls.minimum_version = ssl.TLSVersion.TLSv1_2
    opener = urllib.request.build_opener(_NoRedirect, urllib.request.HTTPSHandler(context=tls))
    request = urllib.request.Request(SOURCE + name, method=method,
                                     headers={"Accept-Encoding": "identity"})
    response = opener.open(request, timeout=60)
    if response.status != 200 or response.url != request.full_url or (
            response.headers.get("Content-Encoding", "identity") != "identity"):
        response.close()
        raise ValueError("Unexpected Steam Runtime response")
    return response


def check_sums(raw):
    """Require one unambiguous record for the pinned file, no moving alias."""
    expected = ARCHIVE.encode("ascii")
    matches = []
    for line in raw.splitlines():
        m = re.fullmatch(rb"([0-9a-f]{64}) [ *](?:\./)?(.+)", line)
        if m and m[2] == expected:
            matches.append(m[1])
    if matches != [SHA256.encode("ascii")]:
        raise ValueError("Valve's SHA256SUMS does not match the pinned SLR4 archive")


def metadata():
    if os.getenv("GITHUB_ACTIONS") != "true" or os.getenv("NATIVE_INSTALL_TARGET"):
        raise RuntimeError("SLR4 is restricted to disposable CI, outside installer builds")
    with _open("SHA256SUMS") as response:
        sums = response.read((4 << 20) + 1)
    if len(sums) > 4 << 20:
        raise ValueError("Unexpected SHA256SUMS length")
    check_sums(sums)
    print("SLR4 HTTPS release checksums match static pin", RELEASE, SHA256, flush=True)
    # Reporting availability is distinct from verifying a signature. The
    # Steam installer APT key is not a trust root for SteamRT depot files.
    for suffix in (".asc", ".sig", ".gpg"):
        name = "SHA256SUMS" + suffix
        try:
            with _open(name, "HEAD") as response:
                status = response.status
        except urllib.error.HTTPError as error:
            status = error.code
            error.close()
        except (OSError, ValueError):
            status = "unknown"
        print("SLR4 detached signature endpoint", name, "HTTP", status, "(unverified)")
    try:
        with _open(ARCHIVE, "HEAD") as response:
            length = int(response.headers.get("Content-Length", "0"))
    except urllib.error.HTTPError as error:
        if error.code not in (405, 501):
            raise
        error.close()
        length = 0
    if not 0 <= length <= MAX_ARCHIVE:
        raise ValueError("SLR4 compressed archive exceeds limit")
    print("SLR4 compressed bytes announced", length or "not advertised", flush=True)
    return length


@contextmanager
def verified_archive():
    """Stream into one anonymous descriptor. The tar reader only sees checked bytes."""
    length = metadata()
    with tempfile.TemporaryFile(dir=os.environ["RUNNER_TEMP"]) as archive:
        actual = hashlib.sha256()
        with _open(ARCHIVE) as response:
            announced = int(response.headers.get("Content-Length", "0"))
            if not 0 <= announced <= MAX_ARCHIVE:
                raise ValueError("SLR4 compressed archive exceeds limit")
            deadline = time.monotonic() + 480
            while chunk := response.read(1 << 20):
                if time.monotonic() > deadline or archive.tell() + len(chunk) > MAX_ARCHIVE:
                    raise RuntimeError("SLR4 download exceeded time or size limit")
                actual.update(chunk)
                archive.write(chunk)
        size = archive.tell()
        if any(n and n != size for n in (length, announced)) or actual.hexdigest() != SHA256:
            raise ValueError("Invalid SLR4 archive size or SHA-256")
        print("SLR4 complete verified archive bytes", size, flush=True)
        archive.seek(0)
        yield archive


def relative(raw):
    """Return a guest-relative name. Never use an archive member as a host path."""
    value = raw.removeprefix("./").removesuffix("/")
    if value == ROOT:
        return ""
    if not value.startswith(ROOT + "/"):
        raise ValueError("Unexpected SLR4 top-level member")
    name = value[len(ROOT) + 1:]
    if (len((HOME + "/" + name).encode("utf-8")) >= 512 or "\\" in name or "\x00" in name or
            any(part in ("", ".", "..") or len(part.encode("utf-8")) > 255
                for part in name.split("/"))):
        raise ValueError("Invalid SLR4 guest path")
    return name


def members(archive):
    count = total = 0
    with tarfile.open(fileobj=archive, mode="r|xz") as package:
        for item in package:
            name = relative(item.name)
            if not name and item.isdir():
                continue
            if (not name or not (item.isdir() or item.isreg() or item.issym() or item.islnk()) or
                    item.issparse() or item.size < 0 or item.size > 1 << 30 or
                    (not item.isreg() and item.size)):
                raise ValueError("Invalid SLR4 archive member")
            count += 1
            total += item.size
            if count > MAX_ENTRIES or total > MAX_BYTES:
                raise ValueError("SLR4 archive exceeds M4 diagnostic budget")
            yield name, item, package


def inventory():
    """Report source and M4 storage bounds without writing an extracted tree."""
    count = total = blocks = platform = 0
    with verified_archive() as archive:
        for name, item, _ in members(archive):
            count += 1
            total += item.size
            blocks += (item.size + BLOCK - 1) // BLOCK + item.issym()
            if "/files/" in name:
                platform += 1
            if (name in ("run", "_v2-entry-point", "toolmanifest.vdf", "VERSIONS.txt") or
                    name.endswith(("/usr-mtree.txt.gz", "/lib/os-release", "/ld-linux.so.2",
                                   "/ld-linux-x86-64.so.2", "/pressure-vessel-wrap", "/srt-bwrap"))):
                print("SLR4 member", repr(name), "bytes", item.size,
                      "link" if item.issym() or item.islnk() else "file")
    print("SLR4 payload bytes", total, "members", count, "platform entries", platform)
    print("SLR4 M4 source blocks", blocks, "of 64512, estimated bytes", blocks * BLOCK)
    print("SLR4 M4 source plus second platform tree estimate", count + platform,
          "of 61440 inodes. The runtime manifest can add more links.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--inventory", action="store_true",
                        help="also verify and scan the complete archive as a stream")
    if parser.parse_args().inventory:
        inventory()
    else:
        metadata()
