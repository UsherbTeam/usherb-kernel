# SPDX-License-Identifier: GPL-2.0-only
"""Run the official game runtime in a fresh Usherb VM without networking.

Use --graphics for the private Xvfb, Vulkan swapchains and Shift Lane.
Use --both to boot both modes from independent QEMU snapshots of the same
read-only M4 fixture. With USHERB_SLR4_PE=1 this also tests the installed
compatibility tool in a third snapshot. --launcher selects only this check.
Add USHERB_SRT_AUDIT=1 for a fourth snapshot using the real client-side
launch service. --client selects that check alone. After all runtime
snapshots, a separate read-only boot inspects the actual local library
path. --inventory selects that read-only inspection. --local selects a
sixth snapshot which verifies and streams the local runtime into GAME.
USHERB_SLR4_GDI=1 and USHERB_WINE_GDI=1 enable the seventh --window
snapshot. This uses the same local transfer for a Win32 X11 game.
--prepare selects the eighth snapshot, which only exercises the local
owner's preparation and verification commands. No game is launched.
The VM has no network device. The disk is removed after the final run.
"""
import argparse
from contextlib import chdir
import json
import os
from pathlib import Path
import re
import resource
import stat
import struct
import subprocess as sp
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tests"), str(ROOT / "host")]
import native
import slr4_metadata as metadata
import steam_game_runtime as runtime


def check_handoff(output):
    markers = (
        "SLR4 invoking the installed PE64 compatibility tool",
        "SteamRT4 approved PE64 handoff OK",
        "SLR4 approved game mediator in private GAME profile OK",
        "SLR4 private game profile OK",
        "SLR4 private headless X11 mountpoint OK",
        "Steam Linux Runtime 4 amd64 ABI OK",
        "SLR4 approved PE64 after pivot SHA256 OK",
        "SLR4 isolated Proton 11 runinprefix starting",
        "SLR4 private C drive only OK",
        "SLR4 Proton 11 runinprefix Beacon Run five moves exit 74 OK",
        "SLR4-RC=74",
    )
    lines = output.splitlines()[1:]
    if (any(lines.count(m) != 1 for m in markers)
            or [line for line in lines if line in markers] != list(markers)
            or not any(line.startswith("SLR4 amd64 pivot OK, glibc ") for line in lines)):
        raise AssertionError("Incomplete SLR4 approved compatibility tool handoff")
    print("Steam compatibility command, GAME transition, SLR4 and Beacon Run exit 74 OK")


def check_client(output):
    markers = (
        "SteamRT PE64 separate client runtime without Steam executable OK",
        "SteamRT PE64 private headless X11 mountpoint OK",
        "SteamRT PE64 descriptor installation OK",
        "SteamRT PE64 pressure-vessel pivot OK",
        "SteamRT PE64 compatibilitytools.d and toolmanifest OK",
        "SteamRT PE64 instance launch service selected",
        "SteamRT4 approved PE64 handoff OK",
        "SLR4 approved game mediator in private GAME profile OK",
        "SLR4 private game profile OK",
        "SLR4 private headless X11 mountpoint OK",
        "SLR4 amd64 pivot OK, glibc 2.41",
        "SLR4 amd64 X11 EGL GLX Vulkan symbols OK",
        "Steam Linux Runtime 4 amd64 ABI OK",
        "SLR4 approved PE64 after pivot SHA256 OK",
        "SLR4 isolated Proton 11 runinprefix starting",
        "SLR4 private C drive only OK",
        "SLR4 Proton 11 runinprefix Beacon Run five moves exit 74 OK",
        "SteamRT PE64 launch service returned Beacon Run status 74 OK",
        "D-Bus session stopped",
        "SLR4-RC=0",
    )
    lines = output.splitlines()[1:]
    if (any(lines.count(m) != 1 for m in markers)
            or [line for line in lines if line in markers] != list(markers)):
        raise AssertionError("Incomplete paired client and game runtime handoff")
    print("SteamRT client launch service, two pivots and SLR4 PE64 exit 74 OK")


def run_one(disk, mode):
    graphics = mode == "graphics"
    launcher = mode == "launcher"
    client = mode == "client"
    with native.session(disk, nat=False, prefer_kvm=True, home_snapshot=True) as vm:
        command = "desktopuser --steam /usr/bin/slr4-test"
        if graphics:
            command += " --graphics"
        if launcher:
            command += " --launcher"
        if client:
            command = "desktopuser --steam /usr/bin/steamrt-pe64test --game-runtime"
        result = "SLR4-RC=74" if launcher else "SLR4-RC=0"
        try:
            output = vm.run(command + "; echo SLR4-RC=$?", result, timeout=660 if client else 420)
        finally:
            raw = Path("trace.bin").read_bytes()
            events = list(struct.iter_unpack("<HHhH", raw[:len(raw) // 8 * 8]))
            native.runtime_abi(events)
            stages = [kind for _, nr, _, kind in events if nr == 0x7ff7]
            print("SLR4 numeric guest exec classes", stages[-64:])
            print("SLR4 private syscall errors", [(p, kind, rc)
                  for p, nr, rc, kind in events if nr == 0x7ff5][-36:])
        sequence = iter(stages)
        for _ in range(2 if client else 1):
            if not all(want in sequence for want in (4, 2, 3)):
                raise AssertionError("Expected pressure-vessel-wrap, srt-bwrap, pv-adverb")
        if client:
            check_client(output)
            # Its first pivot creates the client runtime's private tree
            # before the game starts, so free space has a different baseline.
            return None
        if launcher:
            check_handoff(output)
            return storage_sample(output, "source")
        lines = set(output.splitlines()[1:-1])
        expected = {"SLR4 private game profile OK", "SLR4 slr4-abi32 spawn 0 wait 0"}
        for arch in ("amd64", "i386"):
            expected.update((f"SLR4 {arch} X11 EGL GLX Vulkan symbols OK",
                             f"Steam Linux Runtime 4 {arch} ABI OK"))
            if not any(s.startswith(f"SLR4 {arch} pivot OK, glibc ") for s in lines):
                raise AssertionError("Missing SLR4 pivot for " + arch)
        for bits in (32, 64):
            expected.add(f"Vulkan {bits}-bit CPU render pass and 1024 pixels OK")
            if graphics:
                expected.add(f"Vulkan {bits}-bit X11 swapchain and 1024 window pixels OK")
        if graphics:
            expected.update(("SLR4 private X11 peer and anonymous setup refusal OK",
                             "Shift Lane GLES2 X11 title, gate and pause pixels OK",
                             "SLR4 shift-lane spawn 0 wait 0",
                             "SLR4 Vulkan X11 and Shift Lane OK",
                             "SLR4 graphical runtime wait 0"))
        else:
            expected.update(("SLR4 private headless X11 mountpoint OK", "SLR4 Vulkan offscreen OK"))
        if os.getenv("USHERB_SLR4_PE") == "1":
            expected.update(("SLR4 approved PE64 after pivot SHA256 OK",
                             "SLR4 isolated Proton 11 runinprefix starting",
                             "SLR4 private C drive only OK",
                             "SLR4 Proton 11 runinprefix Beacon Run five moves exit 74 OK",
                             "SLR4 wine spawn 0 wait 0"))
        if expected - lines:
            raise AssertionError(f"Missing SLR4 guest checks {sorted(expected - lines)}")
        samples = {phase: storage_sample(output, phase) for phase in ("source", "pivot", "done")}
        blocks, inodes = samples["source"]
        for phase in ("pivot", "done"):
            left, available = samples[phase]
            print("SLR4 M4 delta at", phase, (blocks - left) * 131072, "bytes,",
                  inodes - available, "inodes")
        print("Official SLR4 isolated amd64 and i386 guest checks passed")
        return samples["source"]


def storage_sample(output, phase):
    numbers = re.findall(rf"^SLR4 M4 {phase} free blocks (\d+) inodes (\d+)\r?$", output, re.M)
    if len(numbers) != 1:
        raise AssertionError(f"Missing unique SLR4 storage sample {phase}")
    return tuple(map(int, numbers[0]))


def identity(path):
    info = path.lstat()
    return (info.st_dev, info.st_ino, info.st_mode, info.st_nlink, info.st_size,
            info.st_blocks, info.st_mtime_ns, info.st_ctime_ns)


def local_game(disk, prepared, *, window=False):
    """The sender sees only a pinned local installation, with no Steam client."""
    label = "window" if window else "local"
    status = 89 if window else 74
    markers = [
        "SLR4 local Steam inventory and transfer plan OK",
        "SteamRT4 approved PE64 handoff OK",
        "SLR4 approved game mediator in private GAME profile OK",
        "SLR4 private game profile OK",
        ("SLR4 private X11 peer and anonymous setup refusal OK" if window
         else "SLR4 private headless X11 mountpoint OK"),
        "SLR4 local receiver in isolated GAME with one-way input OK",
        "SLR4 local manifest verified before unpacking OK",
        "SLR4 private copy reverified and transfer input closed OK",
        "Steam Linux Runtime 4 amd64 ABI OK",
    ]
    if window:
        markers.append("SLR4 private X11 RAM authorization after pivot OK")
    markers.append("SLR4 approved PE64 after pivot SHA256 OK")
    if window:
        markers.append("SLR4 verified Wine desktop service and private X11 OK")
    markers += ["SLR4 isolated Proton 11 runinprefix starting", "SLR4 private C drive only OK"]
    if window:
        markers += [
            "SLR4 Proton 11 runinprefix Beacon Lights three clicks exit 89 OK",
            "SLR4 private X11 three frames, exit 89 and teardown OK",
            "SLR4 verified local runtime returned Beacon Lights status 89 OK",
        ]
    else:
        markers += [
            "SLR4 Proton 11 runinprefix Beacon Run five moves exit 74 OK",
            "SLR4 verified local runtime returned Beacon Run status 74 OK",
        ]
    markers.append(f"SLR4-LOCAL={status}")
    option = "--send-window" if window else "--send"
    command = ("desktopuser --steam /usr/bin/python3.12 -I -B -S "
               f"/usr/share/usherb/slr4_local.py {option}; echo SLR4-LOCAL=$?")
    print("SLR4 fresh read-only snapshot", label, flush=True)
    start = time.monotonic()
    with tempfile.TemporaryDirectory() as work, chdir(work):
        with native.session(disk, nat=False, prefer_kvm=True, home_snapshot=True) as vm:
            output = vm.run(command, markers[-1], timeout=840)
            # Multiple inventory passes can generate a large syscall trace.
            # Retain only the three required pressure-vessel exec classes.
            wanted = [4, 2, 3]
            with Path("trace.bin").open("rb") as trace:
                while wanted and (block := trace.read(1 << 20)):
                    for _, nr, _, kind in struct.iter_unpack("<HHhH", block[:len(block) // 8 * 8]):
                        if nr == 0x7ff7 and kind == wanted[0]:
                            wanted.pop(0)
                            if not wanted:
                                break
            if wanted:
                raise AssertionError("Missing local pressure-vessel execution")
    if identity(disk) != prepared:
        raise AssertionError("The local transfer VM changed its input disk")
    lines = output.splitlines()[1:]
    if (any(lines.count(m) != 1 for m in markers)
            or [line for line in lines if line in markers] != list(markers)):
        raise AssertionError("Incomplete SLR4 isolated local transfer")
    if window:
        # The observer and importer run concurrently. Require an independent
        # sequence of actual XGetImage samples on the private X server.
        frames = ["SLR4 X11 private GAME window observer OK"]
        frames += [f"SLR4 X11 Beacon Lights frame {n} pixels and click OK" for n in (1, 2, 3)]
        frames.append("SLR4 private X11 three frames, exit 89 and teardown OK")
        if [line for line in lines if line in frames] != frames:
            raise AssertionError("SLR4 Win32 X11 window did not present all three boards")
    source = storage_sample(output, "source")
    pivot = storage_sample(output, "pivot")
    blocks, inodes = (a - b for a, b in zip(source, pivot))
    if not (11531 <= blocks <= 13501 and 8028 <= inodes <= 17124):
        raise AssertionError(f"Unexpected local M4 footprint {blocks=} {inodes=}")
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    print("SLR4", label, "transfer plus pivot delta", blocks * 131072, "bytes,", inodes, "inodes")
    print("SLR4", label, "wall seconds", round(time.monotonic() - start, 1),
          "peak child KiB across modes", usage.ru_maxrss)
    if window:
        print("SLR4 local Steam-to-GAME Win32 GDI three X11 frames and exit 89 OK", flush=True)
    else:
        print("SLR4 verified local Steam-to-GAME transfer and PE64 exit 74 OK", flush=True)


def prepare_snapshot(disk, prepared):
    """Exercise the actual console importer in a fresh offline snapshot.

    No game, account or client needs to exist. The two synthetic approvals
    and the prepared tree live only in this VM's temporary overlay.
    """
    primary, other = 4294967294, 4294967293
    absent = "SLR4 has not been prepared"
    denied = "Runtime setup unavailable. Approve this AppID and close Steam and games first."
    sent = "SLR4 verified source sent"
    published = "SLR4 verified private copy published"
    checked = "SLR4 verified prepared copy"
    unchanged = "SLR4 existing verified copy left untouched"
    receipt = f"Steam Linux Runtime 4 verified for AppID {primary} in offline game storage."

    def command(args, code, *markers, timeout=540):
        result = f"SLR4-PREPARE={code}"
        output = vm.run(f"steam-game {args}; echo SLR4-PREPARE=$?", result, timeout=timeout)
        lines = output.splitlines()[1:-1]
        if (lines[-1:] != [result] or sum(line.startswith("SLR4-PREPARE=") for line in lines) != 1
                or any(lines.count(message) != 1 for message in markers)
                or any(line not in markers for line in lines
                       if line.startswith("SLR4 ") or line == denied)):
            raise AssertionError(f"Unexpected SLR4 console response to {args.split()[0]}")

    print("SLR4 fresh read-only snapshot prepare", flush=True)
    start = time.monotonic()
    with tempfile.TemporaryDirectory() as work, chdir(work):
        with native.session(disk, nat=False, prefer_kvm=True, home_snapshot=True) as vm:
            command(f"allow {primary} " + "c" * 64, 0)
            command(f"check-runtime {primary}", 3, absent)
            command(f"prepare-runtime {primary}", 0, sent, published, receipt, timeout=840)
            command(f"check-runtime {primary}", 0, checked)
            command(f"prepare-runtime {primary}", 4, unchanged)
            command(f"allow {other} " + "d" * 64, 0)
            command(f"check-runtime {other}", 3, absent)
            command(f"revoke {primary}", 0)
            command(f"check-runtime {primary}", 126, denied)
            command(f"revoke {other}", 0)
        # Preparation must not enter the Valve runtime. Scan in blocks as
        # several complete inventories can produce a large guest trace.
        with Path("trace.bin").open("rb") as trace:
            if os.fstat(trace.fileno()).st_size < 8:
                raise AssertionError("Missing SLR4 preparation trace")
            while block := trace.read(1 << 20):
                for _, nr, _, kind in struct.iter_unpack("<HHhH", block[:len(block) // 8 * 8]):
                    if nr == 0x7ff7 and kind in (4, 2, 3):
                        raise AssertionError("Unexpected pressure-vessel execution during setup")
    if identity(disk) != prepared:
        raise AssertionError("The preparation VM changed its input disk")
    print("SLR4 prepare wall seconds", round(time.monotonic() - start, 1))
    print("SLR4 offline preparation, repeat refusal, AppID isolation and revocation OK", flush=True)


def inspect_library(disk, original, inventory, local, window, prepare):
    """Use the verified, unchanged fixture after every runtime VM has exited."""
    reference = json.loads(metadata.REFERENCE.read_bytes())
    metadata.verify(reference)
    digest = reference["tree_sha256"]
    if identity(disk) != original:
        raise AssertionError("Changed SLR4 input before offline inventory setup")
    # This one-way move uses two directory entries and no new payload
    # sectors. Only the test writer has access to this temporary CI disk.
    disk.chmod(0o600)
    fd = os.open(disk, os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
    try:
        info = os.fstat(fd)
        if ((info.st_dev, info.st_ino) != original[:2] or info.st_uid != os.getuid()
                or info.st_nlink != 1 or info.st_size != 8 << 30 or not stat.S_ISREG(info.st_mode)):
            raise ValueError("Invalid SLR4 inventory fixture")
        sp.run([ROOT / "build/slr4-home", str(fd), "--inventory"], pass_fds=(fd,),
               input=bytes.fromhex(digest), timeout=120, check=True)
        os.fchmod(fd, 0o400)
    finally:
        os.close(fd)
    prepared = identity(disk)
    # Keep launch and setup failures independent. A failed X11 probe must
    # not skip the console setup test, or allow the job to pass.
    failures = []
    for enabled, label, check in (
        (inventory, "inventory", lambda: inspect_snapshot(disk, prepared, reference, digest)),
        (local, "local", lambda: local_game(disk, prepared)),
        (window, "window", lambda: local_game(disk, prepared, window=True)),
        (prepare, "prepare", lambda: prepare_snapshot(disk, prepared)),
    ):
        if not enabled:
            continue
        try:
            check()
        except Exception as error:
            error.add_note("SLR4 mode " + label)
            failures.append(error)
        if identity(disk) != prepared:
            raise AssertionError("The SLR4 library input changed during " + label)
    if failures:
        raise ExceptionGroup("Isolated SLR4 library checks failed", failures)


def inspect_snapshot(disk, prepared, reference, digest):
    command = ("desktopuser --steam /usr/bin/python3.12 -I -B -S "
               "/usr/share/usherb/slr4_inventory.py; echo SLR4-INVENTORY=$?")
    print("SLR4 fresh read-only snapshot inventory", flush=True)
    with tempfile.TemporaryDirectory() as work, chdir(work):
        with native.session(disk, nat=False, prefer_kvm=True, home_snapshot=True) as vm:
            output = vm.run(command, "SLR4-INVENTORY=0", timeout=540)
    if identity(disk) != prepared:
        raise AssertionError("The inventory VM changed its input disk")
    expected = f"Steam Linux Runtime 4 inventory matches {reference['release']} {digest}"
    if (output.splitlines().count(expected) != 1 or
            "Inventory checked without granting execution permission." not in output.splitlines()):
        raise AssertionError("Incomplete SLR4 library inventory")
    print("SLR4 guest verified the exact local Steam library tree without execution")


def test(modes, inventory=False, local=False, window=False, prepare=False):
    disk = runtime.disk_path()
    folder = disk.parent.lstat()
    if (not stat.S_ISDIR(folder.st_mode) or folder.st_uid != os.getuid()
            or stat.S_IMODE(folder.st_mode) != 0o700):
        raise ValueError("SLR4 test directory is not private")
    info = disk.lstat()
    if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_nlink != 1
            or info.st_size != 8 << 30 or stat.S_IMODE(info.st_mode) != 0o600):
        raise ValueError("Unexpected SLR4 diagnostic volume")
    try:
        disk.chmod(0o400)
        original = identity(disk)
        baseline = None
        failures = []
        for label in modes:
            print("SLR4 fresh read-only snapshot", label, flush=True)
            start = time.monotonic()
            try:
                with tempfile.TemporaryDirectory() as work, chdir(work):
                    source = run_one(disk, label)
                if source is not None:
                    if baseline is not None and source != baseline:
                        raise AssertionError("Different initial M4 free space across clean boots")
                    baseline = source
            except Exception as error:
                error.add_note("SLR4 mode " + label)
                failures.append(error)
            finally:
                usage = resource.getrusage(resource.RUSAGE_CHILDREN)
                print("SLR4", label, "wall seconds", round(time.monotonic() - start, 1),
                      "peak child KiB across modes", usage.ru_maxrss, flush=True)
            if identity(disk) != original:
                raise AssertionError("QEMU altered the shared SLR4 input volume")
        if failures:
            raise ExceptionGroup("Isolated SLR4 probe failures", failures)
        if modes:
            print("SLR4 private snapshots left the input disk unchanged")
        if inventory or local or window or prepare:
            inspect_library(disk, original, inventory, local, window, prepare)
    finally:
        disk.unlink()
        disk.parent.rmdir()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--graphics", action="store_true")
    mode.add_argument("--both", action="store_true")
    mode.add_argument("--launcher", action="store_true")
    mode.add_argument("--client", action="store_true")
    mode.add_argument("--inventory", action="store_true")
    mode.add_argument("--local", action="store_true")
    mode.add_argument("--window", action="store_true")
    mode.add_argument("--prepare", action="store_true")
    args = parser.parse_args()
    pe = os.getenv("USHERB_SLR4_PE") == "1"
    if args.launcher and not pe:
        parser.error("--launcher requires USHERB_SLR4_PE=1")
    gdi = os.getenv("USHERB_SLR4_GDI") == "1"
    if args.window and not gdi:
        parser.error("--window requires USHERB_SLR4_GDI=1")
    if gdi and (not runtime.paired() or os.getenv("USHERB_WINE_GDI") != "1"):
        parser.error("Window mode requires the paired private runtime and USHERB_WINE_GDI=1")
    if (args.client or args.inventory or args.local or args.prepare) and not runtime.paired():
        parser.error("Client fixtures require USHERB_SLR4_PE=1 and USHERB_SRT_AUDIT=1")
    if args.both:
        modes = ["graphics", "headless"]
        if pe:
            modes.append("launcher")
        if runtime.paired():
            modes.append("client")
        test(modes, inventory=runtime.paired(), local=runtime.paired(), window=gdi,
             prepare=runtime.paired())
    elif args.prepare:
        test([], prepare=True)
    elif args.window:
        test([], window=True)
    elif args.local:
        test([], local=True)
    elif args.inventory:
        test([], inventory=True)
    elif args.client:
        test(["client"])
    else:
        test(["launcher" if args.launcher else "graphics" if args.graphics else "headless"])
