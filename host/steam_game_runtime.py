# SPDX-License-Identifier: GPL-2.0-only
"""Disposable SLR4 game runtime diagnostics. No account, client or game files.

The host streams the digest-verified depot directly to a fresh M4 disk,
never executing or extracting Valve programs to the host filesystem. Only
the existing narrow kernel roles and this project's guest probes are added
to the diagnostic system image. The M4 disk stays outside the workspace.
"""
import gzip
import hashlib
import io
import os
from pathlib import Path
import re
import stat
import struct
import subprocess as sp
import sys
import zipfile

import home_disk
import slr4_metadata as metadata
import slr4_source as source
import steam_client as steam

BUILD = Path(__file__).resolve().parents[1] / "build"
PROBES = ("slr4-test", "slr4-abi", "slr4-abi32")
AMD64, I386 = (2, 62), (1, 3)
PLATFORM = re.compile(r"(steamrt4_platform_" + re.escape(source.RELEASE) + r")/(.*)")
OS_RELEASE = "steamrt4_platform_" + source.RELEASE + "/files/lib/os-release"
PV = "pressure-vessel/"
HELPER = PV + "libexec/steam-runtime-tools-0/"
SCRIPTS = {"run", "_v2-entry-point", PV + "bin/pressure-vessel-unruntime"}
PROGRAMS = {
    **{PV + "bin/" + command: AMD64 for command in (
        "pressure-vessel-wrap", "pv-verify", "steam-runtime-check-requirements",
        "steam-runtime-supervisor")},
    **{HELPER + command: AMD64 for command in ("srt-logger", "pv-adverb", "srt-bwrap")},
    **{name.removeprefix(steam.RUNTIME): abi
       for name, abi in steam.CAPTURE_ELFS.items() if name.startswith(steam.LIBEXEC)},
}
LOADERS = {
    "lib/x86_64-linux-gnu/ld-linux-x86-64.so.2": AMD64,
    "lib/i386-linux-gnu/ld-linux.so.2": I386,
}
RT_TOOLS = {"bin/" + command: command for command in steam.RT_TOOLS}
RT_TOOLS["libexec/lsof"] = "lsof"
# Only paths explicitly listed above may acquire an execution role.
PIN_LIMIT = 16 << 20


def valid_elf(data, abi, *, interpreter=False):
    """Check the pinned ELF as bytes. Never invoke a loader or write an ELF."""
    cls, machine = abi
    header = struct.Struct("<16sHHIQQQIHHHHHH" if cls == 2 else "<16sHHIIIIIHHHHHH")
    phdr = struct.Struct("<IIQQQQQQ" if cls == 2 else "<IIIIIIII")
    dynamic = struct.Struct("<QQ" if cls == 2 else "<II")
    if not header.size <= len(data) <= (steam.LD_LIMIT if interpreter else PIN_LIMIT):
        return False
    ident, kind, cpu, version, entry, off, _, _, size, stride, count, *_ = header.unpack_from(data)
    if (ident[:7] != b"\x7fELF" + bytes((cls, 1, 1)) or ident[7] not in (0, 3)
            or kind not in (2, 3) or (interpreter and kind != 3)
            or cpu != machine or version != 1 or not entry
            or size != header.size or stride != phdr.size or not 1 <= count <= 128
            or off < size or off + count * stride > len(data)):
        return False
    images, tables, interp = [], [], []
    for i in range(count):
        fields = phdr.unpack_from(data, off + i * stride)
        if cls == 2:
            tag, flags, start, addr, _, filesz, memsz, _ = fields
        else:
            tag, start, addr, _, filesz, memsz, flags, _ = fields
        if start + filesz > len(data):
            return False
        if tag == 1:  # PT_LOAD
            if filesz > memsz or (flags & 3) == 3:
                return False
            images.append((addr, filesz, start, flags))
        elif tag == 2:  # PT_DYNAMIC
            tables.append((start, filesz))
        elif tag == 3:  # PT_INTERP
            interp.append(data[start:start + filesz])
    if len(tables) != 1 or not any(flags & 1 and a <= entry < a + n for a, n, _, flags in images):
        return False
    loader = steam.ABI[abi][1].encode("ascii") + b"\0"
    if not interpreter:
        return interp == [loader]
    start, size = tables[0]
    if interp or size % dynamic.size:
        return False
    values = {}
    for tag, value in dynamic.iter_unpack(data[start:start + size]):
        if not tag:
            break
        if tag in (5, 10, 14):  # DT_STRTAB, DT_STRSZ, DT_SONAME
            if tag in values:
                return False
            values[tag] = value
    else:
        return False
    if len(values) != 3:
        return False
    name = loader.rsplit(b"/", 1)[1]
    if values[14] + len(name) > values[10]:
        return False
    bases = [pos + values[5] - addr for addr, n, pos, _ in images
             if addr <= values[5] and values[5] + values[10] <= addr + n]
    return len(bases) == 1 and data.startswith(name, bases[0] + values[14])


def candidate(name):
    """Return a narrow role and ABI for a single regular archive name."""
    if name in SCRIPTS:
        return "shell", None
    if name in PROGRAMS:
        abi = PROGRAMS[name]
        return steam.ABI[abi][0], abi
    match = PLATFORM.fullmatch(name)
    if not match or not match[2].startswith("files/"):
        return None
    path = match[2][6:].removeprefix("usr/")
    if path in LOADERS:
        abi = LOADERS[path]
        return "ld-" + steam.ABI[abi][0], abi
    if path in RT_TOOLS:
        return "rt-" + RT_TOOLS[path], AMD64
    return None


def verify_role(name, spec, data):
    role, abi = spec
    if role == "shell":
        valid = (len(data) <= 65536 and data.startswith(steam.SHEBANG)
                 and b"\0" not in data and b"BASH_SOURCE" not in data)
    else:
        valid = valid_elf(data, abi, interpreter=role.startswith("ld-"))
    if not valid:
        # Some helper names can be scripts or links in newer depots.
        # Never grant a different role on the basis of the file contents.
        print("SLR4 skipped incompatible candidate", repr(name), role, len(data),
              "shebang accepted", data.startswith(steam.SHEBANG), "BASH_SOURCE", b"BASH_SOURCE" in data)
        return None
    if role == "shell":
        tokens = re.findall(r"[a-zA-Z0-9_.-]+", data.decode("utf-8", "replace"))
        print("SLR4 script tool references", repr(name), *sorted(steam.TOOL_NAMES.intersection(tokens)))
    digest = hashlib.sha256(data).digest()
    print("SLR4 approved", repr(name), role, len(data), digest.hex())
    return role, digest


def append_policy(files, approvals):
    for role, digests in approvals.items():
        key = steam.SHARE + "approved-" + role
        previous = files.get(key, b"")
        if len(previous) % 32 or any(len(d) != 32 for d in digests):
            raise ValueError("Malformed digest policy")
        old = {previous[i:i + 32] for i in range(0, len(previous), 32)}
        combined = previous + b"".join(sorted(set(digests) - old))
        if len(combined) > 32 * steam.MAX_APPROVED:
            raise ValueError(f"Too many approved {role} digests")
        if combined:
            files[key] = combined


def mtree_estimate(name, data):
    """pressure-vessel may construct a second tree of links under var/."""
    if name.endswith(".gz"):
        with gzip.GzipFile(fileobj=io.BytesIO(data)) as stream:
            data = stream.read((64 << 20) + 1)
    if len(data) > 64 << 20:
        raise ValueError("Oversized SLR4 mtree manifest")
    entries = links = 0
    for line in io.BytesIO(data):
        if line.startswith(b"./"):
            entries += 1
            links += b" type=link" in line
    return entries, links


def emit(stream, kind, name, size=0):
    raw = name.encode("utf-8")
    stream.write(struct.pack("<III", kind, len(raw), size))
    stream.write(raw)


def populate(archive, stream):
    entries, pending, approvals = {}, {}, {}
    records, roles = {}, {}
    release_hash = None
    implicit, platforms, approved = set(), set(), set()
    blocks = platform_entries = platform_links = manifest_entries = manifest_links = 0
    for name, item, package in source.members(archive):
        parts = name.split("/")
        for i in range(1, len(parts)):
            directory = "/".join(parts[:i])
            if directory not in entries:
                entries[directory] = 1
                records[directory] = metadata.DIRECTORY
                implicit.add(directory)
                emit(stream, 1, directory)
            elif entries[directory] != 1:
                raise ValueError("SLR4 parent is not a directory")
        if name in entries:
            if name in implicit and item.isdir():
                implicit.remove(name)
                continue
            raise ValueError("Duplicate SLR4 member")
        match = PLATFORM.fullmatch(name)
        manifest = False
        if match:
            platforms.add(match[1])
            manifest = match[2] in ("usr-mtree.txt", "usr-mtree.txt.gz")
            if match[2].startswith("files/"):
                platform_entries += 1
                platform_links += item.issym()
        if item.isdir():
            entries[name] = 1
            records[name] = metadata.DIRECTORY
            emit(stream, 1, name)
        elif item.issym():
            target = item.linkname.encode("utf-8")
            if not 0 < len(target) < 512 or b"\0" in target:
                raise ValueError("Invalid SLR4 symbolic link")
            entries[name] = 2
            records[name] = (2, len(target), hashlib.sha256(target).digest())
            emit(stream, 2, name, len(target))
            stream.write(target)
            blocks += 1
        elif item.islnk():
            entries[name] = 5
            pending[name] = source.relative(item.linkname)
        else:
            spec = candidate(name)
            # M4 has no setuid, setgid, ownership or xattr import. Only a
            # checked, explicit role may be executed by the guest kernel.
            kind = 4 if item.mode & 0o111 or spec else 3
            entries[name] = kind
            emit(stream, kind, name, item.size)
            blocks += (item.size + source.BLOCK - 1) // source.BLOCK
            payload = hashlib.sha256()
            with package.extractfile(item) as src:
                if spec or manifest or name == OS_RELEASE:
                    if item.size > PIN_LIMIT:
                        raise ValueError("Oversized SLR4 policy candidate")
                    data = src.read()
                    if len(data) != item.size:
                        raise ValueError("Incomplete SLR4 member")
                    payload.update(data)
                    stream.write(data)
                    if name == OS_RELEASE:
                        if not 0 < len(data) < 8191 or b"steamrt" not in data:
                            raise ValueError("Invalid SLR4 os-release")
                        release_hash = payload.digest()
                        print("SLR4 platform os-release SHA-256", release_hash.hex())
                    if spec and (record := verify_role(name, spec, data)):
                        role, digest = record
                        approvals.setdefault(role, set()).add(digest)
                        roles[name] = record
                        approved.add(name)
                    if manifest:
                        manifest_entries, manifest_links = mtree_estimate(name, data)
                else:
                    remaining = item.size
                    while remaining:
                        chunk = src.read(min(remaining, source.BLOCK))
                        if not chunk:
                            raise ValueError("Incomplete SLR4 file")
                        payload.update(chunk)
                        stream.write(chunk)
                        remaining -= len(chunk)
            records[name] = (kind, item.size, payload.digest())
        if len(entries) + 512 > source.MAX_ENTRIES or blocks + 1024 > 64512:
            raise ValueError("SLR4 source tree exceeds M4 capacity")
    for name, target in pending.items():
        seen = {name}
        while target in pending:
            if target in seen:
                raise ValueError("SLR4 hard-link cycle")
            seen.add(target)
            target = pending[target]
        if entries.get(target) not in (3, 4):
            raise ValueError("Invalid SLR4 hard-link target")
        raw = target.encode("utf-8")
        records[name] = records[target]
        emit(stream, 5, name, len(raw))
        stream.write(raw)
    if (len(platforms) != 1 or not release_hash or "run" not in entries
            or "VERSIONS.txt" not in entries or "toolmanifest.vdf" not in entries):
        raise ValueError("Missing or ambiguous Steam Linux Runtime 4 platform")
    required = {HELPER + name for name in ("pv-adverb", "srt-bwrap")}
    required.add(PV + "bin/pressure-vessel-wrap")
    if (required - approved or not {"shell", "ld-amd64", "ld-i386"} <= approvals.keys()
            or not approved.intersection({"run", "_v2-entry-point"})):
        raise ValueError("Missing SLR4 typed helper or interpreter approvals")
    inodes = len(entries) + max(platform_entries, manifest_entries)
    storage = blocks + max(platform_links, manifest_links)
    print("SLR4 estimated M4 usage including pressure-vessel copy", inodes,
          "inodes,", storage, "blocks,", storage * source.BLOCK, "bytes", flush=True)
    if inodes + 512 > source.MAX_ENTRIES or storage + 1024 > 64512:
        raise ValueError("SLR4 source and private runtime tree exceed the M4 budget")
    if records.keys() != entries.keys():
        raise ValueError("Incomplete SLR4 reference tree")
    reference = metadata.reference(records, roles, OS_RELEASE)
    stream.write(bytes(12))
    stream.write(bytes.fromhex(reference["tree_sha256"]))
    return approvals, release_hash, reference, metadata.tree_hash(records, layout=True)


def disk_path():
    if (os.getenv("GITHUB_ACTIONS") != "true" or os.getenv("NATIVE_INSTALL_TARGET")
            or os.getenv("NATIVE_DIAGNOSTICS") != "1" or os.getenv("USHERB_SLR4_TEST") != "1"):
        raise ValueError("SLR4 requires a disposable diagnostic CI image")
    root = Path(os.environ["RUNNER_TEMP"]).resolve(strict=True)
    if root.is_relative_to(BUILD.parent):
        raise ValueError("SLR4 fixture must stay outside the workspace")
    return root / "usherb-slr4" / "data.raw"


def paired():
    return os.getenv("USHERB_SRT_AUDIT") == os.getenv("USHERB_SLR4_PE") == "1"


def add_client_runtime(fd):
    """Populate only steamrt64, with no user files or Steam executable.

    add_client already cached this public archive for the diagnostic job.
    Consume the checked bytes once. No request, fallback or host extraction.
    """
    path = Path(os.environ["RUNNER_TEMP"]) / "usherb-srt.zip"
    pin, = (p for p in steam.LD_ARCHIVES if "_steamrt64." in p[0])
    flags = os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK
    with os.fdopen(os.open(path, flags), "rb") as src:
        info = os.fstat(src.fileno())
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid()
                or info.st_mode & 0o022 or info.st_nlink != 1 or info.st_size != pin[1]):
            raise ValueError("Invalid cached SRT client runtime")
        data = src.read(pin[1] + 1)
    if len(data) != pin[1] or hashlib.sha256(data).hexdigest() != pin[2]:
        raise ValueError("SRT client runtime failed revalidation")

    saved_path = sys.path[:]
    try:
        sys.path.insert(0, str(BUILD.parent / "tests"))
        from steam_runtime import populate as import_srt
    finally:
        sys.path[:] = saved_path
    with zipfile.ZipFile(io.BytesIO(data)) as package:
        # Even if Valve were to add a client to this runtime in the future,
        # keep the fixture limited to the separate launch service.
        for item in package.infolist():
            name = item.filename.replace("\\", "/").removeprefix("./").rstrip("/")
            if name == "steamrt64/steam":
                raise ValueError("Unexpected client in the SRT archive")
        with sp.Popen([BUILD / "steam-home", str(fd)], stdin=sp.PIPE, pass_fds=(fd,)) as proc:
            with proc.stdin:
                import_srt(package, proc.stdin)
            if proc.wait():
                raise RuntimeError("Could not write paired SRT runtime")
    print("SLR4 paired client runtime from revalidated offline cache", pin[2], flush=True)


def add_runtime(volume):
    disk = disk_path()
    for name in PROBES:
        volume.add(BUILD / name, "/usr/bin/" + name)
    disk.parent.mkdir(mode=0o700)
    try:
        with source.verified_archive() as archive:
            home_disk.write_image(disk)
            disk.chmod(0o600)
            with disk.open("r+b") as output:
                fd = output.fileno()
                writer = [BUILD / "slr4-home", str(fd)]
                if paired():
                    add_client_runtime(fd)
                    writer.append("--after-srt")
                with sp.Popen(writer, stdin=sp.PIPE, pass_fds=(fd,)) as proc:
                    with proc.stdin:
                        approvals, release_hash, reference, layout = populate(archive, proc.stdin)
                    if proc.wait():
                        raise RuntimeError("Could not write SLR4 test volume")
        metadata.verify(reference)
        append_policy(volume.files, approvals)
        volume.files[steam.SHARE + "slr4-release.sha256"] = release_hash
        volume.files[steam.SHARE + "slr4-layout.sha256"] = layout
        print("SLR4 local layout SHA256", layout.hex(), flush=True)
        metadata.report(reference)
    except BaseException:
        disk.unlink(missing_ok=True)
        disk.parent.rmdir()
        raise
