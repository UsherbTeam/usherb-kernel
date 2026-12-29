# SPDX-License-Identifier: GPL-2.0-only
"""Pin Linux Steam updates for unprivileged execve on the Native guest.

Valve's updater still authenticates and installs the release in the guest.
The image builder only reads named members, never executes them or
extracts an archive tree, and distributes only hashes and sizes.
"""
import hashlib
import os
import re
import shutil
import struct
from pathlib import Path
import subprocess as sp
import tempfile
import zipfile

# file, size, sha2 for the uncompressed-transport ZIPs in Valve's stable
# https://client-update.fastly.steamstatic.com/steam_client_{ubuntu12,steamrt64}
# manifests. Ubuntu12 is the bridge from the i386 .deb to the amd64 client.
# Review new pins when upstream updates the executables. Never learn them
# from a writable guest disk, an unpinned package or a failed download.
# Current client and Ubuntu bridge install different versions of the
# identically named graphics probes. Pin each distribution archive, even
# though the extracted paths in both have the old ubuntu12_* prefix.
GRAPHICS_ARCHIVE = (
    "bins_misc_steamrt64.zip.20bd05fe3d7ec83cea96ee368a7e9bc2cbc1839e", 30853609,
    "e2516b7425013fae82151580f0b98884c496ef7f97f9a6c0a8d7c4416b553190",
)
ARCHIVES = (
    # steam_client_ubuntu12, version 1792618285
    ("steam_ubuntu12.zip.2d79dcdc2ac3b644f2663cb2607964d537ee7f13", 4552071,
     "12fb90991a1ec79e3912cec1c06a23959cec21a18ccdab652a716048bce991a7"),
    ("steam_steamrt_ubuntu12.zip.12e605deb8653fd90e2bed5e7301871608f02b47", 4706605,
     "a6986ba56085ee9169b2a94a31dfd93fbb412118abb514492b7d235d30606f61"),
    ("bins_ubuntu12.zip.f86d2980247827d0de3da59eb96f8885f3df5207", 76110471,
     "c2343282a34fe3da7400f39d1c26a57cdb3a8d320016b103092013246fd9ae65"),
    ("bins_steamrt_ubuntu12.zip.05ace2ddaa811afa700efd8d4f3c35ce24554d7a", 109924435,
     "8c6c8605d5ab24577cae41f5b59e550d841026652eee8e65da27aee91cac20ed"),
    ("bins_misc_ubuntu12.zip.f8ced8ce928c1195f7176b442c2a8f8a731d3a2a", 29388966,
     "81cead844fbd7bc88ad089d26503fd6871c298d89e26a38bf90cacf855ff66e4"),
    ("webkit_ubuntu12.zip.e228cb81d596d47e0b829467fd6cf62c298079d8", 124887415,
     "4030d3a85d036cea241a66bafa6ded53e37323dd46d961715756855cf785c02b"),
    ("webkit_steamrt_ubuntu12.zip.c6b5282a313a4ba1558fb9c53c905d283645b590", 10630,
     "42e06107381c439efe2e323e34e3394cbe21e176f9483cb738da797f231371f0"),
    ("runtime_steamrt_ubuntu12.zip.e9edd7325258d74533681f158780da72e5c1c333", 127613727,
     "05c77fe295f385c0f6a877580976fba51093d2ea9fb1e4268d14e44cf5ffa1ee"),
    ("bins_misc_steamrt_ubuntu12.zip.baa75862df05243875fbc0f5d9c52c6ad9ca704d", 1080650,
     "67b6d63efa3a70500c5668cf71d78b3bf7046133ee8700b1371c1a1680317a8a"),
    # steam_client_steamrt64, version 1797911173
    GRAPHICS_ARCHIVE,
    ("steam_steamrt64.zip.8ea5134e47f09fa0112c21f401feed6c8c56f576", 4597279,
     "e8a89d1984cf7a8e5ab27d6311d465bd15e82f2b635f087ebac7be0c39b177ef"),
    ("steam_steamrt_steamrt64.zip.d9fec085877aafe6f9959598d3ae8fbdbf893c8c", 5692655,
     "18bde7a15d67f5780c127507fab4d15e97ee35cc35bfa1b46442088739a616f2"),
    ("bins_steamrt_steamrt64.zip.ec0b99f9d5006ee93b4f38183ada4922857eb342", 122904454,
     "00f3f1ac0c9f25363a73e3d8024dd0208409d821841d28beda746bf1346ba49b"),
    ("webkit_steamrt_steamrt64.zip.f703ab35812242ffb174ae6a2a6c03eeddf5a8ca", 124954176,
     "6cb43f41a59d255d58f35c5db14922c2d9bcd379eee8a7dc74cba32c463c52e6"),
    ("runtime_steamrt_steamrt64.zip.6d3a9d5ab19741123efdda62ca54c9e2d75eacab", 127735964,
     "d5cc9d4c3e7ba61f00b62dbdd828b5cbb505752ff11844769c47e6b10a6a6d78"),
)

# No general-purpose linker, shell, debugger or script interpreter.
PROGRAMS = {
    "ubuntu12_32/steam", "ubuntu12_32/steam_monitor", "ubuntu12_32/reaper",
    "ubuntu12_32/steam-launch-wrapper", "ubuntu12_64/steamwebhelper",
    "steamrt64/steam", "steamrt64/steamwebhelper", "steamrt64/steam_monitor",
    "steamrt64/steam-launch-wrapper", "steamrt64/reaper", "steamrt64/gamelauncher",
}
RUNTIME = "steamrt64/pv-runtime/steam-runtime-steamrt/"
PV = RUNTIME + "pressure-vessel/"
LIBEXEC = PV + "libexec/steam-runtime-tools-0/"
# Valve steam-runtime-tools bin/client-container.c starts the multiarch
# launcher service before entering the container. bin/steam-runtime-launcher-service
# and bin/srt-logger are relative symlinks. Pin the known ELF targets directly.
CONTAINER_ELFS = {
    LIBEXEC + "srt-client-container",
    LIBEXEC + "x86_64-linux-gnu-srt-launcher-service",
    # bin/launcher-service.c looks up helpers/exec.c by multiarch tuple.
    # This ELF adjusts RLIMIT_NOFILE and uses execvp; its target still
    # requires normal guest approval. No generic helper glob or symlink.
    LIBEXEC + "x86_64-linux-gnu-exec",
}
# pressure-vessel/runtime.c tests each architecture's graphics
# provider with this helper's --print-ld-so. Never approve a tuple by
# wildcard, or an unsupported, cross-labelled or missing optional helper.
DRIVER_QUERIES = {
    "ubuntu12_" + bits + "/" + command: abi
    for bits, abi in (("32", (1, 3)), ("64", (2, 62)))
    for command in ("gldriverquery", "vulkandriverquery")
}
CAPTURE_ELFS = {
    LIBEXEC + "x86_64-linux-gnu-capsule-capture-libs": (2, 62),
    LIBEXEC + "i386-linux-gnu-capsule-capture-libs": (1, 3),
    # pv-adverb queries the loader's actual expansion for each ABI. Only
    # accept the exact, architecture-matching executables from Valve.
    **{LIBEXEC + arch + "-linux-gnu-detect-" + token: abi
       for arch, abi in (("x86_64", (2, 62)), ("i386", (1, 3)))
       for token in ("lib", "platform")},
    "steamrt64/steamsysinfo": (2, 62),
    **DRIVER_QUERIES,
    LIBEXEC + "pv-locale-gen": (2, 62),
}
PROGRAMS.update(CAPTURE_ELFS)
PROGRAMS.update(CONTAINER_ELFS)
PROGRAMS.update(LIBEXEC + p for p in (
    "srt-logger", "pv-adverb", "srt-bwrap",
))
PROGRAMS.update(PV + "bin/" + p for p in (
    "pressure-vessel-wrap", "pv-verify",
    "steam-runtime-check-requirements", "steam-runtime-supervisor",
    "steam-runtime-launch-client",
))
SCRIPTS = {
    RUNTIME + "_v2-entry-point", RUNTIME + "run", PV + "bin/pressure-vessel-unruntime",
    "steamrt64/pv-run.sh", "steamrt64/steamwebhelper.sh",
    "steamrt64/pv-runtime/steam-runtime-steamrt.sh",
    "ubuntu12_64/steamwebhelper.sh", "ubuntu12_64/steamwebhelper_sniper_wrap.sh",
}
# Build-time diagnostic only. Report candidate command names, without
# executing the script, logging its contents or authorizing other tools.
TOOL_NAMES = frozenset("""
    awk basename bwrap cat chmod cmp cp cut date dbus-run-session dbus-send
    df diff dirname du env file find flock getconf getopt grep gzip head
    id ldconfig ldd ln ls lsblk mkdir mkfifo mktemp mount mv nice nproc
    paste perl readelf readlink realpath rm rmdir sed sha256sum sleep sort
    stat strings tail tar tee timeout touch tr uname unshare wc which xargs
    xdg-user-dir xz zenity zstd
""".split())
SHEBANG = tuple(b"#!" + path + b"\n" for path in (
    b"/bin/bash", b"/usr/bin/bash", b"/usr/bin/env bash",
    b"/bin/sh", b"/usr/bin/sh", b"/usr/bin/env sh",
))
# Harmless local fixture for tests/guest_script.c, including literal shell
# metacharacters and an empty argument. It never evaluates its inputs.
TEST_SCRIPT = b"""#!/bin/bash
[[ $EUID == 1000 && $# == 3 && $1 == "$0" && $2 == '$HOME; $(exit 9)' && -z $3 ]] || exit 4
exit 23
"""
ABI = {
    (1, 3): ("i386", "/lib/ld-linux.so.2"),
    (2, 62): ("amd64", "/lib64/ld-linux-x86-64.so.2"),
}
# Interpreter-only approvals. These whole (name, length, SHA-256) records
# must match the pinned runtime archives; a similarly named ZIP is not a
# substitute. The deployed root is from the steamrt3c stable release.
LD_ARCHIVES = frozenset(pin for pin in ARCHIVES if pin[0] in {
    "runtime_steamrt_ubuntu12.zip.e9edd7325258d74533681f158780da72e5c1c333",
    "runtime_steamrt_steamrt64.zip.6d3a9d5ab19741123efdda62ca54c9e2d75eacab",
})
LD_ROOTS = {
    pin: RUNTIME + "steamrt3c_platform_3c.0." +
    ("20260824.257593" if "_ubuntu12." in pin[0] else "20261110.268876") + "/files/"
    for pin in LD_ARCHIVES
}
LD_MEMBERS = {
    (pin, root + "lib/" + triplet + "/" + leaf): abi
    for pin, root in LD_ROOTS.items()
    for abi, triplet in [((2, 62), "x86_64-linux-gnu"), ((1, 3), "i386-linux-gnu")]
    for leaf in ("ld-2.31.so", ABI[abi][1].rsplit("/", 1)[1])
}
# These tools are only available under the matching SteamRT paths in
# the private mount namespace. Do not mix with the generic ELF policy.
RT_TOOLS = ("dash", "bash", "env", "dirname", "readlink", "steam-runtime-launch-client", "lsof")
RT_MEMBERS = {(pin, root + "bin/" + name): name
              for pin, root in LD_ROOTS.items() for name in RT_TOOLS}
# steamrt3c 20261110 moved the actual ELF to libexec. Keep this
# separate from the general /usr/bin tools and bound to that release.
RT_MEMBERS.update({(pin, root + "libexec/lsof"): "lsof"
                   for pin, root in LD_ROOTS.items() if "_steamrt64." in pin[0]})
LD_LIMIT = 2 << 20
SHARE = "/usr/share/usherb/"
MAX_APPROVED = 48  # Per ABI, including local fixtures. Matches packages.c.


def acquire(path, name, size, sha2):
    for cdn in ("fastly", "akamai"):
        url = f"https://client-update.{cdn}.steamstatic.com/{name}"
        rc = sp.run(["curl", "-q", "--proto", "=https", "--tlsv1.2", "-fsS",
                     "--retry", "1", "--connect-timeout", "10", "--max-time", "75",
                     "--max-filesize", str(size), "--output", path, url]).returncode
        if rc:
            continue
        with path.open("rb") as stream:
            if path.stat().st_size != size or hashlib.file_digest(stream, "sha256").hexdigest() != sha2:
                raise ValueError(f"Valve archive verification failed: {name}")
        print("Verified Valve archive", name, sha2, flush=True)
        return True
    # An expired archive must never result in an unverified replacement.
    print(f"::warning::Valve archive unavailable, its executables remain unapproved: {name}")
    return False


def valid_linker(work, abi, data):
    """ELF interpreter check for the separate, non-execve digest lists."""
    cls, machine = abi
    header = struct.Struct("<16sHHIQQQIHHHHHH" if cls == 2 else "<16sHHIIIIIHHHHHH")
    phdr = struct.Struct("<IIQQQQQQ" if cls == 2 else "<IIIIIIII")
    if not header.size <= len(data) <= LD_LIMIT:
        return False
    ident, kind, cpu, version, entry, off, _, _, size, stride, count, *_ = header.unpack_from(data)
    if (ident[:7] != b"\x7fELF" + bytes((cls, 1, 1)) or ident[7] not in (0, 3)
            or (kind, cpu, version) != (3, machine, 1) or not entry
            or size != header.size or stride != phdr.size or not 1 <= count <= 128
            or off < size or off + count * stride > len(data)):
        return False
    dynamic = 0
    executable = False
    for i in range(count):
        fields = phdr.unpack_from(data, off + i * stride)
        if cls == 2:
            tag, flags, start, addr, _, filesz, memsz, _ = fields
        else:
            tag, start, addr, _, filesz, memsz, flags, _ = fields
        if tag == 3 or start + filesz > len(data):  # PT_INTERP: never chain
            return False
        if tag == 2:  # PT_DYNAMIC
            dynamic += 1
        if tag == 1:  # PT_LOAD
            if filesz > memsz or (flags & 3) == 3:
                return False
            if flags & 1 and addr <= entry < addr + filesz:
                executable = True
    if dynamic != 1 or not executable:
        return False
    # Inspect as data. The build host never loads an interpreter from a ZIP.
    obj = work / "inspect-ld.elf"
    obj.write_bytes(data)
    info = sp.run(["readelf", "-Wd", obj], capture_output=True,
                  env=dict(os.environ, LC_ALL="C"))
    soname = ABI[abi][1].rsplit("/", 1)[1].encode("ascii")
    names = re.findall(rb"\(SONAME\)\s+Library soname: \[([^\]\n]+)\]", info.stdout)
    return not info.returncode and not info.stderr and names == [soname]


def inspect(work, name, data):
    if name in SCRIPTS:
        # A detached snapshot has $0 and positional arguments, but bash
        # cannot populate BASH_SOURCE with a trustworthy path to the script.
        if (len(data) > 65536 or not data.startswith(SHEBANG) or b"\0" in data
                or b"BASH_SOURCE" in data):
            print("Skipping unsupported shell helper", name, len(data),
                  "shebang accepted:", data.startswith(SHEBANG),
                  "uses BASH_SOURCE:", b"BASH_SOURCE" in data)
            return
        digest = hashlib.sha256(data).hexdigest()
        print("Steam update script", name, len(data), digest)
        tokens = re.findall(r"[a-zA-Z0-9_.-]+", data.decode("utf-8", "replace"))
        print("Steam script tool references", name, *sorted(TOOL_NAMES.intersection(tokens)))
        return "shell", name, len(data), digest
    if name in CAPTURE_ELFS:
        cls, machine = CAPTURE_ELFS[name]
        if (len(data) < (64 if cls == 2 else 52) or data[:4] != b"\x7fELF"
                or data[4:7] != bytes((cls, 1, 1))
                or int.from_bytes(data[16:18], "little") not in (2, 3)
                or int.from_bytes(data[18:20], "little") != machine):
            print("Skipping unsupported graphics helper", name, len(data))
            return
    if name.startswith(PV) and data[:4] != b"\x7fELF":
        # Some pressure-vessel entries are scripts or link placeholders,
        # not ELF executables. They are never approved under an ELF name.
        print("Skipping non-ELF runtime entry", name, len(data))
        return
    if data[:4] != b"\x7fELF" or data[5:7] != b"\x01\x01":
        raise ValueError(f"Expected a little-endian ELF program: {name}")
    if name in CONTAINER_ELFS:
        # ELF64, EM_X86_64, ET_EXEC or ET_DYN. Require the exact Linux
        # program interpreter below, as for every other pinned executable.
        if (len(data) < 64 or data[4] != 2 or int.from_bytes(data[18:20], "little") != 62
                or int.from_bytes(data[16:18], "little") not in (2, 3)):
            raise ValueError(f"Expected an amd64 container executable: {name}")
    arch, loader = ABI[data[4], int.from_bytes(data[18:20], "little")]
    obj = work / "inspect.elf"
    obj.write_bytes(data)
    # readelf only, never ldd or the guest dynamic loader on the builder.
    try:
        info = sp.check_output(["readelf", "-Whld", obj], text=True,
                               env=dict(os.environ, LC_ALL="C"))
    except sp.CalledProcessError:
        if name not in CAPTURE_ELFS:
            raise
        print("Skipping unreadable graphics helper", name)
        return
    if f"Requesting program interpreter: {loader}]" not in info:
        print("Skipping unsupported program interpreter", name)
        return
    digest = hashlib.sha256(data).hexdigest()
    print("Steam update ELF", arch, name, len(data), digest)
    if name in CONTAINER_ELFS or name in CAPTURE_ELFS or name.endswith((
            "/steam", "/steamwebhelper", "/srt-logger", "/pressure-vessel-wrap", "/srt-bwrap", "/pv-adverb")):
        for line in info.splitlines():
            if line.strip().startswith(("LOAD ", "Type:", "Entry point")) or "NEEDED" in line:
                print(line.strip())
    return arch, name, len(data), digest


def inspect_dependencies(work, archive, member, name, needed):
    """Report dependencies of libraries loaded at runtime, never execute them."""
    directory, _, soname = name.rpartition("/")
    if directory not in ("steamrt64", "ubuntu12_32", "ubuntu12_64"):
        return
    if soname not in ("steamui.so", "steamclient.so", "libcef.so", "friendsui.so",
                      "vgui2_s.so", "libaudio.so", "libvideo.so", "chromehtml.so"):
        return
    if not 52 <= member.file_size <= 512 << 20:
        return
    obj = work / "dependency.so"
    with archive.open(member) as src:
        head = src.read(32)
        # Some bridge payloads are symbolic links to the previous runtime.
        if head[:4] != b"\x7fELF" or head[5:7] != b"\x01\x01":
            return
        arch, _ = ABI[head[4], int.from_bytes(head[18:20], "little")]
        with obj.open("wb") as out:
            out.write(head)
            shutil.copyfileobj(src, out)
    info = sp.check_output(["readelf", "-Wd", obj], text=True,
                           env=dict(os.environ, LC_ALL="C"))
    needed[arch].update(line.split("[", 1)[1].split("]", 1)[0]
                        for line in info.splitlines() if "(NEEDED)" in line)
    obj.unlink()


# Only compare a client to its own release. In particular the 32-bit
# update channel also carries an intermediate amd64 installation. Never
# match one release's Steam UI to another release's entry point.
UI_FILES = ("steam", "steamclient.so", "steamui.so", "steamwebhelper",
            "steamwebhelper.sh", "libcef.so")
UI_REQUIRED = {"steam", "steamclient.so", "steamui.so", "steamwebhelper"}
UI_BRANCHES = {p: ("current" if "_steamrt64.zip." in p[0] else "bridge")
               for p in ARCHIVES if p[0].startswith(("steam_steamrt_", "bins_steamrt_", "webkit_steamrt_"))}


def component(index, pin, archive, member, name):
    """Fingerprint only bounded regular archive members, never links."""
    branch = UI_BRANCHES.get(pin)
    if not branch or not name.startswith("steamrt64/"):
        return
    filename = name[len("steamrt64/"):]
    if filename not in UI_FILES:
        return
    items = index.setdefault(branch, {})
    if filename in items:
        raise ValueError(f"Repeated Steam component in {branch}: {filename}")
    if ((member.external_attr >> 16) & 0o170000) not in (0, 0o100000):
        print("Ignoring linked UI member", branch, filename, flush=True)
        return
    if not 8 <= member.file_size <= 512 << 20:
        raise ValueError(f"Unexpected Steam component size: {filename}")
    with archive.open(member) as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    items[filename] = (member.file_size, digest)
    print("Steam component", branch, filename, member.file_size, flush=True)


def ui_manifest(index, records):
    result = []
    clients = {(n, digest) for kind, path, n, digest in records
               if kind == "amd64" and path == "steamrt64/steam"}
    for branch, members in sorted(index.items()):
        missing = UI_REQUIRED - members.keys()
        if missing or members["steam"] not in clients:
            print("Incomplete UI input", branch, sorted(missing), flush=True)
            continue
        client = members["steam"][1]
        for name, (size, digest) in sorted(members.items()):
            if name != "steam":
                result.append(f"{client} {name} {size} {digest}\n")
    return "".join(result).encode("ascii")


def collect(audit=None, ui=None):
    records = set()
    needed = {"i386": set(), "amd64": set()}
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        path = work / "archive.zip"
        for pin in ARCHIVES:
            if not acquire(path, *pin):
                continue
            # Keep the one large, verified container ZIP only on the
            # disposable runner. Both offline probes re-hash it on read.
            if (audit is not None and pin in LD_ARCHIVES and "_steamrt64." in pin[0]
                    and os.getenv("RUNNER_TEMP") and os.getenv("GITHUB_ACTIONS") == "true"):
                with (Path(os.environ["RUNNER_TEMP"]) / "usherb-srt.zip").open("xb") as out:
                    with path.open("rb") as src:
                        shutil.copyfileobj(src, out)
            with zipfile.ZipFile(path) as archive:
                seen = set()
                for member in archive.infolist():
                    name = member.filename.replace("\\", "/").removeprefix("./")
                    if pin == GRAPHICS_ARCHIVE and name not in DRIVER_QUERIES:
                        continue
                    if ui is not None:
                        component(ui, pin, archive, member, name)
                    tool = RT_MEMBERS.get((pin, name))
                    if pin in LD_ARCHIVES and name.endswith(("/steam-runtime-launch-client", "/pv-locale-gen", "/lsof")):
                        print("Runtime launcher inventory", name, member.file_size,
                              oct(member.external_attr >> 16))
                    linker = (pin, name) in LD_MEMBERS
                    if not linker and not tool and name not in PROGRAMS and name not in SCRIPTS:
                        if (pin in LD_ARCHIVES and name.startswith(RUNTIME)
                                and re.fullmatch(r"ld-(?:linux[^/]*|[0-9.]+)\.so(?:\.[0-9]+)?",
                                                 name.rsplit("/", 1)[-1])):
                            print("Unapproved runtime linker candidate", repr(name[:512]), member.file_size)
                        inspect_dependencies(work, archive, member, name, needed)
                        continue
                    if name in seen:
                        raise ValueError(f"Duplicate Valve ZIP member: {name}")
                    seen.add(name)
                    # Inspect regular files only. A ZIP symlink must never
                    # supply script text or redirect the pinning decision.
                    if ((member.external_attr >> 16) & 0o170000) not in (0, 0o100000):
                        print("Skipping non-regular Steam member", name)
                        continue
                    if linker:
                        abi = LD_MEMBERS[pin, name]
                        data = archive.read(member) if 52 <= member.file_size <= LD_LIMIT else b""
                        if not valid_linker(work, abi, data):
                            print("Skipping unsupported runtime linker", name, member.file_size)
                            continue
                        kind = "ld-" + ABI[abi][0]
                        digest = hashlib.sha256(data).hexdigest()
                        print("Steam interpreter only", kind, name, len(data), digest)
                        records.add((kind, name, len(data), digest))
                        continue
                    low, high = (8, 65536) if name in SCRIPTS else (52, 16 << 20)
                    # A pinned amd64 steamwebhelper can exceed a 16 MiB
                    # SHM window. Its larger snapshot is kernel-only.
                    if name == "steamrt64/steamwebhelper":
                        high = 24 << 20
                    if not low <= member.file_size <= high:
                        print("Skipping unsupported program size", name, member.file_size)
                        continue
                    data = archive.read(member)
                    if tool:
                        if (not member.external_attr >> 16 & 0o111 or
                                data[:7] != b"\x7fELF\x02\x01\x01" or
                                int.from_bytes(data[16:18], "little") not in (2, 3) or
                                int.from_bytes(data[18:20], "little") != 62):
                            if tool == "steam-runtime-launch-client":
                                print("Skipping non-executable runtime member", name)
                                continue
                            raise ValueError(f"Bad SteamRT utility: {name}")
                        inspected = inspect(work, name, data)
                        if not inspected or inspected[0] != "amd64":
                            raise ValueError(f"Unexpected SteamRT tool interpreter: {name}")
                        records.add(("rt-" + tool, *inspected[1:]))
                        continue
                    record = inspect(work, name, data)
                    if (audit is not None and record and record[0] == "amd64" and
                            name == LIBEXEC + "srt-bwrap" and pin[0].startswith("runtime_steamrt_")):
                        branch = "bridge" if "_ubuntu12." in pin[0] else "current"
                        audit["/opt/audit/srt-" + branch] = data
                    if (audit is not None and record and record[0] == "amd64" and
                            name == LIBEXEC + "pv-adverb" and pin in LD_ARCHIVES):
                        branch = "bridge" if "_ubuntu12." in pin[0] else "current"
                        audit["/opt/audit/adverb-" + branch] = data
                    if (audit is not None and record and record[0] == "amd64" and
                            name == LIBEXEC + "x86_64-linux-gnu-capsule-capture-libs" and
                            pin in LD_ARCHIVES and "_steamrt64." in pin[0]):
                        audit["/opt/audit/capture-amd64"] = data
                    if record:
                        if member.file_size > 16 << 20 and record[0] != "amd64":
                            raise ValueError(f"Oversized non-amd64 helper: {name}")
                        records.add(record)
    for name in sorted(CAPTURE_ELFS.keys() - {row[1] for row in records}):
        print("No approved graphics helper in verified Steam archives", name)
    for arch, _ in ABI.values():
        if not any(row[0] == "ld-" + arch for row in records):
            print("No approved Steam Runtime interpreter", arch)
    for arch, libs in needed.items():
        if libs:
            print("Steam library DT_NEEDED", arch, *sorted(libs))
    return sorted(records)


def add_client(volume):
    ui = {}
    if os.getenv("USHERB_SRT_AUDIT") == "1":
        if os.getenv("NATIVE_DIAGNOSTICS") != "1" or os.getenv("NATIVE_INSTALL_TARGET"):
            raise ValueError("Steam Runtime probes require disposable diagnostic disks")
        records = collect(volume.files, ui)
        volume.files["/opt/audit/runtime-ld.so.conf"] = b"/lib/x86_64-linux-gnu\n/lib32\n"
    else:
        records = collect(ui=ui)
    volume.files[SHARE + "steam.components"] = ui_manifest(ui, records)
    # The kernel checks these only for the matching ABI's PT_INTERP.
    # An interpreter digest must never grant a standalone executable pin.
    with tempfile.TemporaryDirectory() as temp:
        for abi, (arch, path) in ABI.items():
            kind = "ld-" + arch
            digests = {bytes.fromhex(row[3]) for row in records if row[0] == kind}
            if path in volume.files:
                data = volume.files[path]
                if not valid_linker(Path(temp), abi, data):
                    raise ValueError(f"Invalid packaged {arch} interpreter: {path}")
                digests.add(hashlib.sha256(data).digest())
            if len(digests) > MAX_APPROVED or any(len(d) != 32 for d in digests):
                raise ValueError(f"Invalid {kind} allowlist length")
            if digests:
                volume.files[SHARE + "approved-" + kind] = b"".join(sorted(digests))
    volume.files[SHARE + "test-script"] = TEST_SCRIPT
    volume.files[SHARE + "approved-shell"] = hashlib.sha256(TEST_SCRIPT).digest()
    for arch in ("i386", "amd64", "shell", *("rt-" + name for name in RT_TOOLS)):
        key = SHARE + "approved-" + arch
        original = volume.files.get(key, b"")
        digests = {bytes.fromhex(row[3]) for row in records if row[0] == arch}
        hashes = original + b"".join(sorted(digests))
        if len(hashes) > MAX_APPROVED * 32 or len(hashes) % 32:
            raise ValueError(f"Invalid {arch} allowlist length")
        if hashes:
            volume.files[key] = hashes
    clients = [f"{name} {size} {digest}\n" for _, name, size, digest in records
               if name in ("ubuntu12_32/steam", "steamrt64/steam")]
    if not clients:
        print("::warning::No matching Steam update available. Only the installer is approved.")
    volume.files[SHARE + "steam.clients"] = "".join(clients).encode("ascii")
    volume.files["/usr/bin/steam"] = volume.files["/usr/bin/steam-probe"]


if __name__ == "__main__":
    print("Steam pinned executables:", len(collect()))
