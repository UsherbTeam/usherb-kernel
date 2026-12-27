#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Load trusted amd64 packages as data. Never run maintainer scripts."""
from dependencies import resolve
from python_runtime import PythonRuntime

import hashlib
import io
import os
from pathlib import Path, PurePosixPath
import re
import struct
import subprocess as sp
import sys
import tarfile
import tempfile
from urllib.parse import unquote, urlparse

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
LIMIT = 24 * 1024 * 1024
DELTA_LIMIT = 32 * 1024 * 1024
DOWNLOAD_LIMIT = 128 * 1024 * 1024
MANIFEST = "etc/usherb.packages"
RESERVED = set("bash sh pkg net fbtest apt pacman uname cat ls mkdir touch rm write clear halt reboot".split())
NAME = re.compile(r"[a-z0-9][a-z0-9+._-]{0,62}")
SAFE = re.compile(r"[a-zA-Z0-9_+.-]+")
CORE_LIBS = {"ld-linux-x86-64.so.2", "libc.so.6", "libm.so.6", "libpthread.so.0",
             "libresolv.so.2", "libdl.so.2", "librt.so.1", "libutil.so.1"}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def command(*args, cwd=None):
    return sp.check_output(args, cwd=cwd, text=True, env={**os.environ, "LC_ALL": "C"}).strip()


def pacman_record(opts, repo, name, version, url):
    """Pacman 6.0 doesn't expose arch or sha256 in --print-format.
    Read its matching local sync record without updating the host database.
    """
    require(SAFE.fullmatch(repo) and repo not in (".", ".."), "Invalid Pacman repo")
    root = Path(command("pacman-conf", *opts, "DBPath"))
    database = root / "sync" / (repo + ".db")
    filename = unquote(urlparse(url).path.rsplit("/", 1)[-1])
    with tarfile.open(database, "r:*") as db:
        for member in db:
            if not (member.isfile() and member.name.endswith("/desc") and
                    member.name.startswith(name + "-") and member.size < 1024 * 1024):
                continue
            text = db.extractfile(member).read().decode()
            fields = {}
            for block in text.strip().split("\n\n"):
                lines = block.splitlines()
                if len(lines) >= 2:
                    fields[lines[0]] = lines[1]
            if (fields.get("%NAME%") == name and fields.get("%VERSION%") == version
                    and fields.get("%FILENAME%") == filename):
                return fields.get("%ARCH%", ""), fields.get("%SHA256SUM%", "")
    raise ValueError(f"No matching {repo}/{name} in the local Pacman sync database")


def validate(manager, name):
    require(manager in ("apt", "pacman") and isinstance(name, str) and NAME.fullmatch(name),
            "Invalid package request")


def fetch(manager, name, work):
    validate(manager, name)
    folder = Path(tempfile.mkdtemp(dir=work))
    print("Downloading", manager, name, file=sys.stderr, flush=True)
    if manager == "apt":
        # APT checks package hashes against the host's authenticated indexes.
        # Keep stdout free for the binary transport when called by serve.py.
        sp.run(["apt-get", "-o", "APT::Get::AllowUnauthenticated=false",
                "-o", "Acquire::AllowInsecureRepositories=false",
                "-o", "Acquire::Retries=1", "-o", "Acquire::http::Timeout=30",
                "-o", "Acquire::https::Timeout=30", "download", "--", name + ":amd64"],
               cwd=folder, stdout=sys.stderr, check=True)
        files = list(folder.glob("*.deb"))
        require(len(files) == 1 and files[0].is_file() and not files[0].is_symlink(),
                "APT did not return one .deb")
        require(files[0].stat().st_size <= DOWNLOAD_LIMIT, "APT archive too large")
        return files[0]
    # Resolve with the user's current Pacman sync database, without installing
    # or upgrading any host packages. Accept HTTPS and verify the database hash.
    config = os.environ.get("USHERB_PACMAN_CONFIG")
    opts = ["--config", config] if config else []
    # A cached host package can make %l a file:// URI. Ask for the mirror
    # location instead, without granting the guest access to arbitrary paths.
    info = command("pacman", *opts, "--cachedir", str(folder.resolve()), "-Spdd",
                   "--print-format", "%n|%v|%r|%l|%a|%h", "--", name)
    fields = info.split("|")
    require(len(fields) == 6 and "\n" not in info, "Invalid Pacman metadata")
    pkg, version, repo, url, arch, digest = fields
    require(pkg == name, "Downloaded package does not match request")
    mirror = urlparse(url)
    require(mirror.hostname and mirror.scheme in ("https", "http"),
            "Select an HTTPS Pacman mirror for the requested package")
    # Prefer a configured HTTPS server even when the first mirror uses HTTP.
    # Preserve the exact filename, then still check the local database digest.
    if mirror.scheme == "http":
        require(SAFE.fullmatch(repo) and repo not in (".", ".."), "Invalid Pacman repo")
        try:
            servers = command("pacman-conf", *opts, "--repo", repo, "Server").splitlines()
        except (FileNotFoundError, sp.CalledProcessError):
            servers = []
        server = next((s for s in servers if s.startswith("https://") and
                       urlparse(s).hostname and "$" not in s), None)
        require(server, "Select an HTTPS Pacman mirror for the requested package")
        url = server.rstrip("/") + "/" + mirror.path.rsplit("/", 1)[-1]
    if not re.fullmatch("[a-f0-9]{64}", digest) or arch == "%a":
        arch, digest = pacman_record(opts, repo, name, version, url)
    require(arch == "x86_64" and re.fullmatch("[a-f0-9]{64}", digest),
            "Need an x86_64 package with a SHA-256 entry in the Pacman database")
    target = folder / "package.pkg.tar.zst"
    sp.run(["curl", "-q", "--proto", "=https", "--proto-redir", "=https", "-fsSL",
            "--max-time", "120", "--max-filesize", str(DOWNLOAD_LIMIT),
            "-o", target, "--", url], check=True)
    require(target.stat().st_size <= DOWNLOAD_LIMIT, "Pacman archive too large")
    with target.open("rb") as src:
        sha = hashlib.sha256()
        for block in iter(lambda: src.read(65536), b""):
            sha.update(block)
    require(sha.hexdigest() == digest, "Pacman archive checksum mismatch")
    return target


def library_path(name):
    prefix = "lib64/" if name == "ld-linux-x86-64.so.2" else "lib/x86_64-linux-gnu/"
    return prefix + name


def elf_path(member, package=None):
    p = PurePosixPath(member.name)
    if p.is_absolute() or ".." in p.parts or not SAFE.fullmatch(p.name):
        return None
    if package == "git":
        # Either end of the /usr/bin/git <-> git-core/git hard link may
        # carry the payload. Both map to a single in-guest executable.
        if (p.name == "git" and str(p.parent) in
                ("bin", "usr/bin", "usr/lib/git-core", "usr/libexec/git-core")
                and member.mode & 0o111):
            return "usr/bin/git", True
        return None
    if str(p.parent) in ("bin", "usr/bin"):
        if p.name not in RESERVED and member.mode & 0o111:
            return str(p), True
    if str(p.parent) in ("lib", "lib64", "usr/lib", "usr/lib64",
                        "lib/x86_64-linux-gnu", "usr/lib/x86_64-linux-gnu"):
        if ".so" in p.name:
            return library_path(p.name), False
    return None


def soname(data):
    """Read ELF64 DT_SONAME from the dynamic table without running the binary."""
    offset, = struct.unpack_from("<Q", data, 32)
    stride, count = struct.unpack_from("<HH", data, 54)
    if stride < 56 or count > 512 or offset + stride * count > len(data):
        return None
    segments = []
    strings = index = None
    for i in range(count):
        kind, _, pos, addr, _, size = struct.unpack_from("<IIQQQQ", data, offset + stride * i)
        if pos + size > len(data):
            continue
        if kind == 1:  # PT_LOAD maps virtual addresses to file offsets
            segments.append((pos, addr, size))
        elif kind == 2:  # PT_DYNAMIC
            for j in range(pos, pos + size - 15, 16):
                tag, value = struct.unpack_from("<QQ", data, j)
                if tag == 0:
                    break
                if tag == 5:
                    strings = value
                elif tag == 14:
                    index = value
    if strings is None or index is None:
        return None
    for pos, addr, size in segments:
        delta = strings + index - addr
        if 0 <= delta < size:
            start = pos + delta
            end = data.find(b"\0", start, min(pos + size, start + 100))
            if end > start and data[start:end].isascii():
                name = data[start:end].decode("ascii")
                if SAFE.fullmatch(name) and ".so" in name:
                    return library_path(name)
    return None


def runtime_files(package, found, links):
    """Materialize one regular file per runtime library, never archive links."""
    result = {}
    libraries = {}
    for key, (executable, data) in found.items():
        if executable:
            result[key] = (True, data)
        else:
            libraries.setdefault(data, set()).add(key)
    for alias, target in links.items():
        # Resolve links only within the selected archive members.
        for _ in range(32):
            if target in found:
                executable, data = found[target]
                if not executable and alias.startswith("lib"):
                    libraries[data].add(alias)
                elif executable and alias.startswith(("bin/", "usr/bin/")):
                    result[alias] = (True, data)
                break
            if target not in links:
                break
            target = links[target]
    for data, paths in libraries.items():
        # Prefer the loader's actual name. A versioned link also works for
        # old objects that do not carry a DT_SONAME entry.
        path = soname(data) or min(paths, key=lambda x: (
            not bool(re.search(r"\.so\.[0-9]+$", x)), len(x), x))
        if package in ("libc6", "glibc") and PurePosixPath(path).name not in CORE_LIBS:
            continue
        require(path not in result, f"Conflicting objects for {path}")
        result[path] = (False, data)
    return result


def read_package(path, runtime=None):
    deb = path.name.endswith(".deb")
    require(deb or path.name.endswith(".pkg.tar.zst"), "Expected .deb or .pkg.tar.zst")
    if deb:
        name, version, arch = [command("dpkg-deb", "-f", path, field)
                               for field in ("Package", "Version", "Architecture")]
        unpack = ["dpkg-deb", "--fsys-tarfile", path]
    else:
        name = version = arch = None
        unpack = ["zstd", "-dc", "--", path]
    arch_python = False
    found, links = {}, {}
    total = 0
    with sp.Popen(unpack, stdout=sp.PIPE) as proc:
        with tarfile.open(fileobj=proc.stdout, mode="r|") as archive:
            for member in archive:
                if not deb and str(PurePosixPath(member.name)) == ".PKGINFO" and member.isfile():
                    require(name is None and member.size < 65536, "Invalid Pacman metadata")
                    metadata = dict(line.split(" = ", 1) for line in
                                    archive.extractfile(member).read().decode().splitlines() if " = " in line)
                    name, version, arch = (metadata.get(k) for k in ("pkgname", "pkgver", "arch"))
                    if name == "python":
                        runtime = PythonRuntime()
                        arch_python = True
                    continue
                if runtime and runtime.capture(archive, member):
                    continue
                dest = elf_path(member, name)
                if not dest:
                    continue
                key, executable = dest
                require(name, "Missing package metadata before ELF payload")
                if member.issym() or member.islnk():
                    target = PurePosixPath(member.linkname).name
                    # Only materialize aliases to filtered, same-directory ELF files.
                    if executable and SAFE.fullmatch(target) and target not in RESERVED:
                        destpath = PurePosixPath(key)
                        link = PurePosixPath(member.linkname)
                        if (link.parent == PurePosixPath(".") or
                                str(link.parent) in (str(destpath.parent), "/" + str(destpath.parent))):
                            links[key] = str(destpath.with_name(target))
                    if not executable and SAFE.fullmatch(target) and ".so" in target:
                        links[key] = library_path(target)
                    continue
                if not member.isfile() or not (64 <= member.size <= DELTA_LIMIT):
                    continue
                if name in ("libc6", "glibc") and executable:
                    continue
                data = archive.extractfile(member).read()
                if not (data.startswith(b"\x7fELF\x02\x01\x01") and data[18:20] == b"\x3e\x00"
                        and data[16:18] in (b"\x02\x00", b"\x03\x00")):
                    continue
                if key in found:
                    require(found[key] == (executable, data), f"Conflicting ELF file {key}")
                    continue
                total += len(data)
                require(total <= DELTA_LIMIT, "ELF payload exceeds 32 MiB")
                found[key] = (executable, data)
        # dpkg-deb may still be streaming the final archive padding.
        while proc.stdout.read(65536):
            pass
        require(proc.wait() == 0, "Could not read package")
    require(arch == ("amd64" if deb else "x86_64"), "Only x86-64 packages are supported")
    require(name and NAME.fullmatch(name) and version and re.fullmatch(r"[a-zA-Z0-9_.:+~-]+", version),
            "Invalid package metadata")
    found = runtime_files(name, found, links)
    if arch_python:
        runtime.finish(found)
    require(found or runtime, f"{name}: no supported ELF files")
    return ("apt" if deb else "pacman"), name, version, found


def load_base(tar):
    with tarfile.open(tar, "r:") as archive:
        files = {f.name: (bool(f.mode & 0o111), archive.extractfile(f).read())
                 for f in archive if f.isfile() or f.islnk()}
    return files, files.pop(MANIFEST)[1].decode().splitlines()


def save(tar, files, manifest, limit=LIMIT):
    entries = dict(files)
    entries[MANIFEST] = (False, ("\n".join(sorted(manifest)) + "\n").encode())
    require(len(entries) <= 192, "Too many package files (maximum 192)")
    with tarfile.open(tar, "w", format=tarfile.USTAR_FORMAT) as out:
        programs = {}
        for path, (executable, data) in sorted(entries.items()):
            require(len(path) <= 99 and not path.startswith("/") and
                    all(SAFE.fullmatch(x) and x not in (".", "..") for x in path.split("/")),
                    "Invalid image path")
            header = tarfile.TarInfo(path)
            header.mode = 0o555 if executable else 0o444
            if executable and data in programs:
                header.type = tarfile.LNKTYPE
                header.linkname = programs[data]
                out.addfile(header)
            else:
                if executable:
                    programs[data] = path
                header.size = len(data)
                out.addfile(header, io.BytesIO(data))
    require(tar.stat().st_size <= limit, "Image too large")


def append(files, manifest, archive, expected=None):
    manager, name, version, entries = read_package(archive)
    if expected is not None:
        require((manager, name) == expected, "Downloaded package does not match request")
    label = f"{manager} {name} {version}"
    if label in manifest:
        return
    for path, entry in entries.items():
        require(path not in files or files[path] == entry,
                f"Conflicting package file {path}. Start from the base image to change versions.")
    files.update(entries)
    manifest.append(label)
    print(label, "=>", ", ".join(sorted(entries)), file=sys.stderr)


def apt_python(files, manifest, work):
    # The Debian python3 package selects a minor release. The interpreter,
    # startup codecs, stdlib and shared extensions live in separate packages.
    meta = fetch("apt", "python3", work)
    require(command("dpkg-deb", "-f", meta, "Package") == "python3",
            "Downloaded package does not match request")
    version = command("dpkg-deb", "-f", meta, "Version")
    minor = re.fullmatch(r"(3\.\d{1,2})\.[a-zA-Z0-9_.:+~-]+", version)
    require(minor, "Invalid package metadata")
    base = "python" + minor[1]
    runtime = PythonRuntime()
    manifest.append(f"apt python3 {version}")
    for package in (base + "-minimal", "lib" + base + "-minimal", "lib" + base + "-stdlib"):
        manager, actual, release, items = read_package(fetch("apt", package, work), runtime)
        require((manager, actual) == ("apt", package), "Downloaded package does not match request")
        for path, entry in items.items():
            require(path not in files or files[path] == entry, "Conflicting package file")
            files[path] = entry
        manifest.append(f"apt {actual} {release}")
    runtime.finish(files)


def arch_libc(files, manifest, work, programs):
    # Keep Arch's loader and glibc together, separate from the Ubuntu base.
    # Mark only the programs requesting this runtime. No ELF is patched.
    manager, name, version, items = read_package(fetch("pacman", "glibc", work))
    require((manager, name) == ("pacman", "glibc"), "Downloaded package does not match request")
    prefix = "usr/lib/usherb-arch/"
    for path, entry in items.items():
        dest = prefix + PurePosixPath(path).name
        require(dest not in files or files[dest] == entry, "Conflicting package file")
        files[dest] = entry
    for lib in ("ld-linux-x86-64.so.2", "libc.so.6", "libm.so.6"):
        require(prefix + lib in files, "Python requires a newer glibc")
    for path in programs:
        files[prefix + "app-" + PurePosixPath(path).name] = (False, b"arch\n")
    label = "pacman glibc " + version
    if label not in manifest:
        manifest.append(label)


def add_request(files, manifest, manager, name, work):
    validate(manager, name)
    if any(row.startswith(f"{manager} {name} ") for row in manifest):
        return
    initial = set(files)
    if (manager, name) == ("apt", "python3"):
        apt_python(files, manifest, work)
    else:
        append(files, manifest, fetch(manager, name, work), expected=(manager, name))

    def provider(package):
        if any(row.startswith(f"{manager} {package} ") for row in manifest):
            return
        delta, labels = {}, []
        append(delta, labels, fetch(manager, package, work), expected=(manager, package))
        for path, entry in delta.items():
            if entry[0]:
                continue  # don't add unrelated commands from library providers
            require(path not in files or files[path] == entry, "Conflicting package file")
            files[path] = entry
        manifest.extend(labels)

    missing = resolve(manager, files, provider)
    require(not missing, "Unresolved shared library")
    if manager == "pacman":
        programs = [p for p, (exe, _) in files.items() if exe and p not in initial]
        newer = any(re.search(rb"GLIBC_2\.(?:4[0-9]|[5-9][0-9])\x00", data)
                    for path, (_, data) in files.items() if path not in initial)
        if programs and (name == "python" or newer):
            arch_libc(files, manifest, work, programs)


def download_delta(manager, name, work):
    """Build one bounded USTAR response using only the selected host manager."""
    validate(manager, name)
    files, manifest = {}, []
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        folder = Path(tmp)
        add_request(files, manifest, manager, name, folder)
        image = folder / "delta.tar"
        save(image, files, manifest, DELTA_LIMIT)
        return image.read_bytes()


def requests(args):
    if args == ["sync"]:
        disk = ROOT / "data.img"
        require(not disk.is_symlink() and disk.is_file() and disk.stat().st_size == 4194304,
                "No valid Usherb data.img")
        orders = command("debugfs", "-R", "cat /etc/usherb.request", disk)
        require(0 < len(orders) <= 1024, "No pending package requests")
        pairs = [line.split() for line in orders.splitlines()]
    else:
        require(len(args) >= 2, "Supply a manager and a package name")
        pairs = [[args[0], n] for n in args[1:]]
    require(0 < len(pairs) <= 16, "Request 1 to 16 packages at a time")
    for pair in pairs:
        require(len(pair) == 2 and pair[0] in ("apt", "pacman") and NAME.fullmatch(pair[1]),
                "Invalid package request")
    return list(dict.fromkeys(tuple(pair) for pair in pairs))


def sync(args):
    pairs = requests(args)
    base = BUILD / "usherb.iso"
    custom = BUILD / "local.iso"
    require(base.is_file(), "Missing build/usherb.iso")
    require(not (args[0] == "sync" and len(args) != 1), "Usage: sh run.sh --sync")
    with tempfile.TemporaryDirectory(dir=BUILD) as tmp:
        folder = Path(tmp)
        old = custom if custom.is_file() else base
        tar = folder / "packages.tar"
        sp.run(["xorriso", "-osirrox", "on", "-indev", old, "-extract",
                "/boot/packages.tar", tar], check=True)
        files, manifest = load_base(tar)
        for manager, name in pairs:
            add_request(files, manifest, manager, name, folder)
        tar.unlink()
        save(tar, files, manifest)
        image = folder / "new.iso"
        sp.run(["xorriso", "-abort_on", "FAILURE", "-indev", base, "-outdev", image,
                "-overwrite", "on", "-map", tar, "/boot/packages.tar",
                "-boot_image", "any", "replay", "-commit", "-end"], check=True)
        image.replace(custom)


def main(args):
    if args and args[0] == "build":
        files, manifest = {}, []
        for source in args[2:]:
            append(files, manifest, Path(source).resolve())
        save(Path(args[1]), files, manifest)
    else:
        sync(args)


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except (OSError, ValueError, tarfile.TarError, sp.CalledProcessError) as exc:
        sys.exit(f"Package import failed: {exc}")
