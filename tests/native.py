# SPDX-License-Identifier: GPL-2.0-only
"""Boot pristine flat extents. Only explicit network tests enable NAT."""
from contextlib import contextmanager
import os
from pathlib import Path
import sys
import select
import subprocess
import time
from qt import save_frame
from home_progress import HomeProgress, home_summary
from yde import key, READY
import tempfile
from boot import boot, ROOT, PROMPT

MACHINE = ROOT / "build/native"


@contextmanager
def session(home=None, video="vmware", expect_home=True, nat=False, prefer_kvm=False, vmport=False,
            system=None, credentials=None, first=True, as_user=False, negative=False, unplugged=False,
            home_snapshot=False, desktop=None):
    # An explicit disk, registration or negative-login test must still
    # exercise its own original state. Never write the enrolled base.
    seed = os.getenv("USHERB_TEST_SEED")
    reuse = seed and system is None and credentials is None and first and not negative
    if reuse:
        base = Path(seed)
        user, root = (base / "credentials").read_bytes().splitlines()
        credentials, first = (user, root), False
    args = (["-netdev", "user,id=nat0", "-device", "e1000,netdev=nat0,id=nic0"]
            if nat else ["-nic", "none"])
    if unplugged:
        if not nat:
            raise ValueError("A disconnected start requires a NIC")
        args += ["-S"]  # Keep the BIOS stopped until link-down is in effect.
    args += ["-debugcon", "file:trace.bin"]
    for i, name in enumerate(("Usherb", "Packages", "Home", "Desktop")):
        path = MACHINE / (name + "-flat.vmdk")
        if name == "Home" and not path.exists():
            continue
        mode = "snapshot=on"
        if reuse and name == "Usherb":
            path = base / "system.raw"
        if system and name == "Usherb":
            path, mode = system, "cache=writeback"
        if desktop and name == "Desktop":
            path = desktop
        if home and name == "Home":
            path, mode = home, "snapshot=on" if home_snapshot else "cache=writeback"
        args += ["-drive", f"file={path},format=raw,if=ide,index={i},{mode}"]
    with boot(None, video=video, iso=None, network=args, prefer_kvm=prefer_kvm, vmport=vmport,
              memory=(MACHINE / "RAM").read_text() + "M") as vm:
        import accounts
        if unplugged:
            vm.qmp("set_link", name="nic0", up=False)
            vm.qmp("cont")
        credentials = credentials or (accounts.password(), accounts.password())
        # A QMP reset keeps the disposable disk overlay, including its
        # account database. Re-authenticate with the same test-only pair.
        vm.after_reset = lambda: accounts.start(vm, credentials, first=False, as_user=as_user)
        banner = accounts.start(vm, credentials, first=first, as_user=as_user, negative=negative)
        if "recovery console" in banner or "Package archive is invalid" in banner:
            raise AssertionError("Guest could not start runit and Bash")
        if "Native desktop disk mounted." not in banner:
            raise AssertionError("Native application volume unavailable")
        mounted = "Home disk mounted" in banner
        if mounted and "Home PIIX3 DMA read verified." in banner:
            print("QEMU Home read path verified against PIO", flush=True)
        if mounted != expect_home:
            raise AssertionError(f"Unexpected Home disk mount status {mounted}")
        try:
            if nat:
                # The guest boots independently of the DHCP exchange.
                from internet import await_interface
                if unplugged:
                    await_interface(vm, "# Interface offline", as_user=as_user)
                    vm.qmp("set_link", name="nic0", up=True)
                # No privileged network command before this point. It would
                # explicitly retry device initialization and hide the bug.
                await_interface(vm, "nameserver ", as_user=as_user)
                if unplugged:
                    print("Cold E1000 link-up acquired DHCP without net status")
            yield vm
        finally:
            trace = Path("trace.bin").read_bytes()
            if trace:
                import struct
                events = list(struct.iter_unpack("<HHhH", trace[:len(trace)//8*8]))
                if len(events) > 300000:
                    later = events[300000:]
                    print("Late forks and execs", [ev for ev in later
                          if ev[1] in (56, 59, 322, 435)][-30:])
                    print("Late resource failures", [ev for ev in later if ev[2] < 0][-30:])
                from collections import Counter
                filter_summary(events)
                if hasattr(vm, "fault_pid"):
                    print("Faulting thread tail", [e[1:] for e in events if e[0] == vm.fault_pid][-60:])
                print("mmap ENOMEM (pid, requested MiB, low 16 bits)",
                      [(p, opt) for p, nr, status, opt in events if nr == 0x7ff9][-20:])
                if len(sys.argv) == 2 and sys.argv[1].startswith("wine-"):
                    # Numeric statuses of our disposable offline fixtures.
                    # Never copy process output or game paths from Steam Play.
                    print("Wine processes (pid, exit, signal)",
                          [(pid, opt >> 8, opt & 127) for pid, nr, _, opt in events if nr == 0x7ff6][-32:])
                    print("Wine signal faults (pid, vector, errno, category)",
                          [(pid, -rc-1, opt & 31, opt >> 5 & 7) for pid, nr, rc, opt in events
                           if nr == 0x7f04][-16:])
                if sys.argv[1:] in (["wine-pe"], ["wine-game"]):
                    # Only the diagnostic guest records syscalls. The release
                    # still exercises real console output, exit and controls.
                    missed = sum(nr == 9 and rc == -12 and option == 0x4022
                                 for _, nr, rc, option in events)
                    print("Wine low reservation ENOMEM count", missed)
                    if missed > 1024 and sys.exc_info()[0] is None:
                        raise AssertionError("Wine scanned unavailable low address ranges")
                print("Syscall counts", Counter(events).most_common(10))
                print("tgkill", [e for e in events if e[1] == 234][-8:])
                print("Syscall tail (pid, nr, status, option)", [ev for ev in events if ev[0] > 4][-38:])
                print("Mapping and IPC", [e for e in events if e[1] in (25,42,49,50,53,54,55,77,288,319) and e[2] != -4096][-35:])
                print("mremap", [e for e in events if e[1] == 25][-30:])
                print("File changes", [e for e in events if e[1] in (74,75,76,77,82,83,84,86,87,258,263,264,316) and e[0] > 4][-40:])
                print("Process setup", [e for e in events if e[1] in (56,57,59,80,293,290) and e[2] != -4096][-60:])
                print("Failed calls", sorted({e[1:] for e in events if -4096 < e[2] < 0 and
                      e[2] != -2})[:50], flush=True)


def prepare_seed():
    """Enroll one disposable system disk using the real guest installer."""
    import accounts
    env = Path(os.environ["GITHUB_ENV"])
    directory = Path(tempfile.mkdtemp(prefix="usherb-seed-", dir=os.environ["RUNNER_TEMP"]))
    system = directory / "system.raw"
    subprocess.run(["cp", "--sparse=always", MACHINE / "Usherb-flat.vmdk", system], check=True)
    creds = accounts.password(), accounts.password()
    with session(system=system, credentials=creds) as vm:
        accounts.send(vm, b"halt")
        vm.expect(b"Usherb halted.\r\n", timeout=40)
    system.chmod(0o400)
    # The private directory is under the job's runner temp, outside every
    # upload path. Only its path, never a password, goes into GITHUB_ENV.
    with (directory / "credentials").open("xb") as stream:
        os.fchmod(stream.fileno(), 0o400)
        stream.write(b"\n".join(creds))
    with env.open("a") as out:
        print("USHERB_TEST_SEED=" + str(directory), file=out)
    print("Enrolled test disk ready for independent read-only snapshots")


def home_integrity():
    disk = Path.cwd() / "data.raw"
    subprocess.run(["cp", "--sparse=always", MACHINE / "Home-flat.vmdk", disk], check=True)
    legacy = Path.cwd() / "legacy.raw"
    subprocess.run([sys.executable, ROOT / "host/home_disk.py", "--gib", "2", legacy], check=True)
    legacy8 = Path.cwd() / "legacy8.raw"
    subprocess.run([sys.executable, ROOT / "host/home_disk.py", "--legacy", legacy8], check=True)
    previous = Path.cwd() / "previous-m3.raw"
    subprocess.run([sys.executable, ROOT / "host/home_disk.py", "--m3", previous], check=True)
    for path, gib in ((disk, 8), (legacy, 2), (legacy8, 8), (previous, 8)):
        if path.stat().st_size != gib << 30:
            raise AssertionError(f"Incorrect size for {path.name}")
        for task in ("write", "read"):
            with session(path) as vm:
                report = vm.run("hometest " + task, "hometest " + task + " OK", timeout=70)
                entries = 61440 if path == disk else 36864 if path == previous else 9216
                if f"Home names {entries}" not in report.splitlines():
                    raise AssertionError(f"Unexpected Home format for {path.name}")
    # Never accept a V1 disk merely padded to V2 capacity.
    with legacy.open("r+b") as image:
        before = image.read(8 << 20)
        image.truncate(8 << 30)
    with session(legacy, expect_home=False):
        pass
    with legacy.open("rb") as image:
        if image.read(len(before)) != before:
            raise AssertionError("Mismatched volume was modified")


def resources():
    home_integrity()
    with session() as vm:
        fb = vm.run("fbtest 3d; echo fb-rc=$?", "fb-rc=1", timeout=35)
        if not any(line.startswith("SVGA3D unavailable caps=") for line in fb.splitlines()):
            raise AssertionError("Unexpected SVGA3D status on QEMU")
        gl = vm.run("svga-gl; echo gl-rc=$?", "gl-rc=77", timeout=35)
        if "svga-gl unavailable" not in gl:
            raise AssertionError("Unexpected SVGA3D client status on QEMU")
        vm.run("svga-guest", "svga-guest isolation OK", timeout=60)
        vm.run("fbtest info", "800x600 32bpp BGRX stride=3200")
        vm.run("elf32test", "elf32test OK", timeout=35)
        vm.run("elf32check", "elf32check OK", timeout=45)
        vm.run("echo bash64-restored", "bash64-restored")
        vm.run("stackattrstest", "stackattrs OK", timeout=40)
        vm.run("shmwindow", "shmwindow OK", timeout=60)
        from subsurface import run_subsurface
        run_subsurface(vm)
        vm.run("memopstest", "memopstest OK", timeout=50)
        vm.run("spawntest", "spawntest OK", timeout=50)
        vm.run("sigstack", "sigstack OK", timeout=40)
        vm.run("threadscale", "threadscale OK", timeout=90)
        vm.run("sockscale", "sockscale OK", timeout=60)
        vm.run("desktopuser --test", "desktopuser OK", timeout=60)
        vm.run("desktopuser --exec-test", "desktopuser exec OK", timeout=135)
        vm.run("sigchldtest", "sigchldtest OK", timeout=40)
        vm.run("read u < /proc/sys/kernel/overflowuid && read g < /proc/sys/kernel/overflowgid"
               " && echo $u/$g", "65534/65534")
        vm.run("if (echo 0 > /proc/sys/kernel/overflowuid) 2>/dev/null; then echo rw; "
               "else echo readonly; fi", "readonly")
        vm.run("fdcookietest", "fdcookietest OK", timeout=40)
        vm.run("urandomtest", "urandomtest OK", timeout=40)
        vm.run("pairtest", "pairtest OK", timeout=40)
        vm.run("waketest", "waketest OK", timeout=40)
        vm.run("memfdtest", "memfdtest OK", timeout=40)
        vm.run("locktest", "locktest OK", timeout=40)
        vm.run(f"resourcestest {(MACHINE / 'RAM').read_text().strip()}",
               "High RAM readback and sparse 6 GiB mapping passed.", timeout=150)


def vulkan():
    """Submit render passes on both Mesa CPU ICDs and check all RGBA bytes."""
    failed = []
    for bits, flags, name in ((64, "", "vkcheck"), (32, "--lib32 ", "vkcheck32")):
        try:
            with session() as vm:
                result = vm.run(f"desktopuser {flags}/usr/bin/{name}; echo vk-rc=$?",
                                f"Vulkan {bits}-bit CPU render pass and 1024 pixels OK",
                                timeout=120)
                if ("vk-rc=0" not in result.splitlines() or
                        f"Vulkan {bits}-bit device: llvmpipe" not in result):
                    raise AssertionError("Unexpected Vulkan driver or program exit")
                (MACHINE.parent / f"vk{bits}-ok").touch()
        except (RuntimeError, TimeoutError, AssertionError) as error:
            print(f"Vulkan {bits}-bit failure", repr(error), flush=True)
            failed.append(bits)
    if failed:
        raise AssertionError(f"Vulkan CPU readback not confirmed on {failed}")
    with session() as vm:
        out = vm.run("xsession --vkinfo; echo wsi-rc=$?", "wsi-rc=0", timeout=180)
        for bits in (64, 32):
            if f"Vulkan {bits}-bit X11 swapchain and 1024 window pixels OK" not in out.splitlines():
                raise AssertionError(f"Vulkan {bits}-bit presentation not confirmed in X11")
        (MACHINE.parent / "vk-x11-ok").touch()


def multilib():
    """Run real dynamic i386 binaries with Valve's bootstrap dependencies."""
    errors = []
    for name in ("elf32pie", "elf32exec"):
        try:
            with session() as vm:
                output = vm.run(f"LC_ALL=C LD_LIBRARY_PATH=/lib32 {name}; echo rc=$?",
                                "elf32dynamic OK", timeout=60)
                if "i386 Home capacity 8064 MiB" not in output.splitlines():
                    raise AssertionError("i386 Home statfs capacity mismatch")
                if "rc=0" not in output.splitlines():
                    raise AssertionError("Unexpected i386 process exit")
                vm.run("LC_ALL=C LD_LIBRARY_PATH=/lib32 stackattrs32", "stackattrs OK", timeout=45)
                vm.run("echo bash64-restored", "bash64-restored")
        except (RuntimeError, TimeoutError, AssertionError) as exc:
            print(repr(exc), flush=True)
            errors.append(name)
    if errors:
        raise AssertionError("i386 glibc probe failed: " + ", ".join(errors))
    with session() as vm:
        out = vm.run("LC_ALL=C LD_LIBRARY_PATH=/lib32 clock32; echo rc=$?", "clock32 OK", timeout=60)
        if "rc=0" not in out.splitlines():
            raise AssertionError("i386 clock check exited with an error")
        (MACHINE.parent / "glibc32-ok").touch()
        vm.run("LC_ALL=C LD_LIBRARY_PATH=/lib32 socket32", "socket32 OK", timeout=40)
        (MACHINE.parent / "socket32-ok").touch()
        vm.run("crossmsg", "crossmsg OK", timeout=60)
        vm.run("desktopuser /usr/bin/signalfdtest", "signalfd OK", timeout=60)
        vm.run("desktopuser --lib32 /usr/bin/signalfd32", "signalfd OK", timeout=60)
        (MACHINE.parent / "signalfd-ok").touch()
        vm.run("LC_ALL=C LD_LIBRARY_PATH=/lib32 signals32", "signals32 OK", timeout=70)
        vm.run("desktopuser --lib32 /usr/bin/valve32", "valve32 OK", timeout=70)
        vm.run("desktopuser --lib32 /usr/bin/inet32 --offline", "inet32 offline OK", timeout=60)
        vm.run("epollet", "epollet64 OK", timeout=60)
        vm.run("desktopuser --lib32 /usr/bin/epollet32", "epollet32 OK", timeout=60)
        vm.run("desktopuser /usr/bin/caps64", "guest capabilities 64 OK", timeout=60)
        vm.run("desktopuser --lib32 /usr/bin/caps32", "guest capabilities 32 OK", timeout=60)
        vm.run("sockopts", "sockopts OK", timeout=45)
        vm.run("desktopuser --lib32 /usr/bin/sockopts32", "sockopts OK", timeout=45)
        vm.run("desktopuser /usr/bin/guest_scripttest", "guest script exec OK", timeout=60)
        vm.run("desktopuser /usr/bin/realpath --no-symlinks /home/guest/./../guest",
               "/home/guest", timeout=45)
        vm.run("desktopuser /usr/bin/getopt -o '' --long runtime: -- --runtime steamrt",
               " --runtime 'steamrt' --", timeout=45)
        vm.run("pthreadcancel", "pthreadcancel OK", timeout=45)
        (MACHINE.parent / "pthreadcancel-ok").touch()
        (MACHINE.parent / "ipc32-ok").touch()
    (MACHINE.parent / "crossmsg-ok").touch()


def steam_start_count(data):
    import re
    return len(re.findall(rb"Steam Client launched with:[^\r\n]*/steamrt64/steam(?:['\"\s]|$)", data))


def filter_summary(events):
    from collections import Counter
    installs = [(pid, opt & 1023, rc, opt >> 10) for pid, nr, rc, opt in events if nr == 0x7f24]
    if installs:
        print("Guest filter setup (pid, operation, status, depth)", installs[-36:])
        print("Guest filter results (syscall, action class)", Counter(
            (opt, rc & 0xffff) for _, nr, rc, opt in events if nr == 0x7f23).most_common(20))


def runtime_abi(events):

    """Only numeric kernel ABI fields. Do not print paths, pointers or argv."""
    from collections import Counter
    filter_summary(events)
    print("SteamRT sandbox (pid, syscall, user/pid/net/fs/vfork bits or option, errno, child)",
          [(p, opt & 1023, opt >> 10, -rc,
            events[i+1][3] if i+1 < len(events) and events[i+1][:2] == (p, 0x7f09) else 0)
           for i, (p, nr, rc, opt) in enumerate(events) if nr == 0x7f08][-36:])
    print("SteamRT seqpacket (receiver, bytes, sender, truncated/rights/missing bits)",
          [(p, 12 if nr == 0x7f0c else 11 if nr == 0x7f10 else 10, opt, -rc)
           for p, nr, rc, opt in events if nr in (0x7f0c, 0x7f0d, 0x7f10)][:24])
    print("SteamRT inherited file pages (child, KiB retained without copy)",
          [(p, opt * 64) for p, nr, _, opt in events if nr == 0x7f0e and opt >= 16][-32:])
    print("SteamRT masked ppoll (pid, errno, blocked)",
          [(p, -rc, opt) for p, nr, rc, opt in events if nr == 0x7f0a][-20:])
    print("SteamRT large reservations (pid, GiB rounded up, errno)",
          [(p, opt, -rc) for p, nr, rc, opt in events if nr == 0x7f0b][-24:])
    # Decoder for vfs_diag_library(). A class is the last executable
    # file seen here by mmap, not a symbol or a stack trace.
    names = ["unknown", "libc.", "libc-", "ld-linux", "ld-2.",
             "libpthread", "libstdc++", "libgcc_s", "libX11", "libxcb",
             "libXrandr", "libGL", "libEGL", "libvulkan", "libSDL",
             "libpulse", "libaudio", "libpipewire", "libasound", "libdbus-",
             "libglib-", "steamui.so", "steamclient.so", "libtier0_s.", "libcef.so",
             "libvstdlib_s.", "libgtk", "crashhandler", "libavcodec", "libnss",
             "libfontconfig", "libfreetype", "libpango", "libcairo", "libgobject-",
             "libgio-", "libsystemd", "libcurl", "libm.", "libm-",
             "libdl.", "librt.", "libffi", "libudev", "libtcmalloc",
             "libopenal", "libXext", "libXrender", "libXfixes"]
    print("SteamRT first traps (pid, vector, error, address category, mapped object)",
          [(p, -rc-1, opt & 31, (opt >> 5) & 7, names[opt >> 8] if opt >> 8 < len(names)
            else "other-mapped") for p, nr, rc, opt in events if nr == 0x7f04][:20])
    details = Counter()
    for i, (pid, event, rc, low) in enumerate(events):
        if not (0x7c01 <= event <= 0x7c04) or i + 2 >= len(events):
            continue
        mid, end = events[i+1:i+3]
        if mid[:3] != (pid, event + 256, rc) or end[:3] != (pid, event + 512, rc):
            continue
        nr = (9, 56, 285, 293)[event - 0x7c01]
        details[pid, nr, -rc, hex(low | mid[3] << 16), end[3]] += 1
    print("SteamRT ABI flags (pid, syscall, errno, flags, detail)", list(details.items())[-40:])
    print("SteamRT library mappings (pid, object, prot, shared, fixed, large, errno)",
          [(p, names[opt >> 8], opt & 7, int(bool(opt & 8)), int(bool(opt & 16)),
            int(bool(opt & 32)), -rc) for p, nr, rc, opt in events
           if nr == 0x7f06 and 21 <= opt >> 8 <= 25][-48:])
    print("SteamRT IPv4 (pid, nr, type, target, errno)", list(Counter(
        (p, opt & 1023, opt >> 10 & 3, ("-", "local", "any", "other")[opt >> 12 & 3], -rc)
        for p, nr, rc, opt in events if nr == 0x7f07).items())[-40:])
    scopes = ("?", "steam", "home", "tmp", "session", "shm", "dev", "vartmp", "host", "run",
              "usr", "proc", "sys", "etc", "var", "opt", "abs", "rel")
    print("SteamRT filesystem (nr, scope, destination, errno)", Counter(
        ((0, 257, 21, 90, 86, 254)[opt >> 10], scopes[(opt >> 5) & 31],
         scopes[opt & 31] if opt & 31 else "-", -rc)
        for _, nr, rc, opt in events if nr == 0x7f15 and opt >> 10 < 6
        and ((opt >> 5) & 31) < len(scopes) and (opt & 31) < len(scopes)).most_common(36))
    for base, reason in ((0x7f19, "shutdown"), (0x7f1f, "IPC retry")):
        stopping = {}
        recent = {}
        for tid, event, rc, opt in events:
            if event == base:
                stopping[tid] = (opt, -rc // 16, -rc % 16)
                recent[tid] = []
            elif event == base + 1 and tid in recent:
                recent[tid].append((opt & 1023, opt >> 10, -rc))
        if stopping:
            print(f"SteamRT {reason} task summary (tgid, class, state, last syscall)", Counter(
                (*info, recent[tid][-1][0] if recent[tid] else None)
                for tid, info in stopping.items()).most_common(36))
            for tid, (tgid, cls, state) in list(stopping.items()):
                if tid == tgid:
                    print(f"SteamRT live leader at {reason}", tgid, cls, state, recent[tid])
    reused = Counter()
    for pid, event, _, units in events:
        if event == 0x7f18:
            reused[pid] += units * 64
    print("SteamRT private mmap reads avoided (pid, KiB)", reused.most_common(16))
    print("Guest idle retries skipped, minimum per wait type", {
        name: max((1 << bit for _, event, status, bit in events
                   if event == 0x7f21 and status == -kind and bit < 32), default=0)
        for kind, name in enumerate(("poll", "epoll", "read", "child"))})
    print("SteamRT large shared views (pid, object, 2 MiB chunks, write)",
          [(p, opt, -rc & 127, int(bool(-rc & 128))) for p, nr, rc, opt in events
           if nr == 0x7f1b][-32:])
    # Compare creation and initial use by another process without logging
    # paths, contents or raw identifiers. One timestamp tick is 100 ms.
    views = [(events[i-1][3], pid, obj, -rc & 127)
             for i, (pid, nr, rc, obj) in enumerate(events)
             if nr == 0x7f1b and i and events[i-1][:2] == (pid, 0x7f13)]
    print("SteamRT shared startup (deciseconds, pid, ordinal, 2 MiB chunks)", views[:28])
    # Keep launch timings even if later network events fill the startup tail.
    stamps = [(events[i-1][3], pid, nr, value)
              for i, (pid, nr, _, value) in enumerate(events)
              if nr in (0x7ff7, 0x7f22) and i and events[i-1][:2] == (pid, 0x7f13)]
    executables = [(at, pid, kind) for at, pid, event, kind in stamps if event == 0x7ff7]
    print("SteamRT launch (deciseconds, pid, class)", executables[-54:])
    first_pair = next((stamp for stamp, _, _, chunks in views if chunks == 13), 65536)
    helpers = [at for at, _, kind in executables if kind == 5 and at <= first_pair]
    if helpers:
        helper = helpers[0]
        client = max((at for at, _, kind in executables if kind == 1 and at <= helper), default=0)
        # Each sample is a crossing of one process CPU second, so short
        # operations can fall between samples. PID 0 is the dispatch loop.
        for stage, start, end in (("prepare", client, helper), ("CEF", helper, first_pair)):
            samples = Counter(pid for at, pid, event, _ in stamps
                              if event == 0x7f22 and start <= at < end)
            print("SteamRT CPU samples", stage, "(pid, whole seconds)", samples.most_common(16))
    stores = ("missing", "posix", "memfd", "mount-tmpfs", "home", "other")
    print("SteamRT ftruncate limits (pid, storage, errno, MiB rounded)", Counter(
        (p, stores[opt >> 12], -rc, opt & 4095) for p, nr, rc, opt in events
        if nr == 0x7f1d).most_common(20))
    allocations = ("?", "shmget", "shmat", "semget", "truncate", "allocate",
                   "memfd", "remap", "shared")
    requests = [(p, allocations[opt >> 12], -rc, (opt >> 6) & 63, (opt & 63)*8)
                for p, nr, rc, opt in events if nr == 0x7f1c]
    print("SteamRT IPC allocation errors (pid, operation, errno, MiB, pool MiB)",
          Counter(item for item in requests if item[2]).most_common(24))
    print("SteamRT IPC pool peak MiB rounded", max((e[-1] for e in requests), default=0),
          "large operations", [item for item in requests if item[3] >= 16][-16:])
    kinds = ("?", "wide", "shared", "partial", "range", "absent", "anon", "file",
             "home-rw", "home-ro", "sysv", "shm-open", "shm-pinned")
    print("SteamRT remap failures (backing, same/shrink/grow, flags, errno)", Counter(
        (kinds[opt & 15], (opt >> 8) & 3, (opt >> 10) & 7, -rc)
        for _, nr, rc, opt in events if nr == 0x7f16).most_common(24))
    print("SteamRT socket options (set, level, option, errno)", Counter(
        (opt >> 15, opt >> 8 & 127, opt & 255, -rc)
        for _, nr, rc, opt in events if nr == 0x7f17).most_common(24))
    print("SteamRT local TCP (pid, nr, endpoint ID, errno)", [
        (p, opt & 1023, opt >> 10, -rc) for p, nr, rc, opt in events if nr == 0x7f14][-32:])
    print("SteamRT startup (deciseconds, pid, event, detail)", [
        (stamp, p, {0x7ff7: "exec", 0x7ff6: "exit", 0x7f07: "inet", 0x7f10: "ping",
                    0x7f0b: "reserve", 0x7f04: "trap", 0x7f1b: "shared"}.get(nr, "?"),
         opt & 1023 if nr == 0x7f07 else opt)
        for i, (p, event, _, stamp) in enumerate(events[:-1]) if event == 0x7f13
        for pid, nr, _, opt in (events[i+1],) if p == pid][-56:])
    for tid, pid, status in [(p, opt, -rc) for p, nr, rc, opt in events if nr == 0x7f11][-12:]:
        print("SteamRT calls before exit (tid, pid, code, nr/detail/errno)", tid, pid, status,
              [(opt & 1023, opt >> 10, -rc) for p, nr, rc, opt in events
               if nr == 0x7f12 and p == tid][-32:])
    for pid in sorted({p for p, nr, _, _ in events if nr == 0x7f04})[:4]:
        order = []
        for p, nr, rc, opt in events:
            if p != pid:
                continue
            if nr == 0x7ff5:
                order.append((opt, rc))
            elif nr == 0x7f04:
                order.append(("trap", -rc-1))
            elif nr == 0x7f01:
                order.append(("signal", -rc))
            elif nr == 0x7f02:
                order.append(("tgkill", opt))
            elif nr == 0x7f06 and opt & 4 and not rc:
                order.append(("loaded", opt >> 8))
            elif nr == 0x7f07:
                order.append(("ip", opt & 1023, opt >> 12 & 3, rc))
        print("SteamRT trap sequence", pid, order[-48:])
        print("SteamRT calls before trap (nr, detail, errno)", pid,
              [(opt & 1023, opt >> 10, -rc) for p, nr, rc, opt in events
               if nr == 0x7f0f and p == pid][:32])
    print("SteamRT SysV controls (pid, nr, cmd, errno)", list(Counter(
        (p, 66 if opt & 512 else 31, opt & 511, -rc)
        for p, nr, rc, opt in events if nr == 0x7f05).items())[-36:])
    print("SteamRT helper exec failures (pid, class, errno)", list(Counter(
        (p, opt & 255, -rc) for p, nr, rc, opt in events if nr == 0x7f03 and opt >> 8 == 1
    ).items())[-24:])
    print("SteamRT component checks (pid, op, class, errno)", list(Counter(
        (p, opt >> 8, opt & 255, -rc) for p, nr, rc, opt in events if nr == 0x7f03
    ).items())[-36:])
    print("SteamRT traps and tgkill (pid, event, signal, vector)", [
        (p, nr - 0x7f00, -rc or opt, opt if rc else 0)
        for p, nr, rc, opt in events if nr in (0x7f01, 0x7f02)][-32:])


def browser_shutdown_issue(line):
    """Classify a few CEF/Chromium sites. Never return free-form details."""
    import re
    # Chromium writes both base/file.cc(123) and base/file.cc:123.
    site = re.search(r"\[(?:[^\[\]\r\n]{0,80}:)?(FATAL|ERROR):(?:[A-Za-z0-9_./-]{0,160}/)?"
                     r"([a-z0-9_]{1,48})\.cc(?:\(([0-9]{1,6})\)|:([0-9]{1,6}))\]", line)
    if not site:
        return None
    severity, source = site[1], site[2]
    for level, file, phrase, reason in (
            ("FATAL", "bus", "D-Bus connection was disconnected. Aborting.", "D-Bus disconnected"),
            ("FATAL", "shutdown_checker", "!IsCefShutdown()", "late CEF reference"),
            ("FATAL", "frame_impl", "connection retry failed", "renderer connection"),
            ("ERROR", "connection", "X connection error received.", "X connection lost")):
        if level == severity and source == file and phrase in line[site.end():]:
            return f"Chromium {level} {reason} at {file}.cc line {int(site[3] or site[4])}"
    return None


def steam_issue(line):
    """Emit bounded diagnostics from the empty account test only.
    Reject arbitrary URLs, command lines and possible credential material."""
    import re
    line = re.sub(r"^\[[0-9+:\- ]+\]\s*", "", line)
    if issue := browser_shutdown_issue(line):
        return issue
    # Distinguish Chromium's system bus probe from failures of the app's
    # private session bus. Do not copy its endpoint, GUID or error details.
    if "Failed to connect to the bus" in line:
        if "/run/dbus/system_bus_socket" in line:
            return "Failed to connect to the bus (system)"
        if "unix:abstract=usherb-" in line:
            return "Failed to connect to the bus (desktop session)"
        return "Failed to connect to the bus (unknown)"
    for phrase in ("Steam is already running", "command line was forwarded",
                   "No more messages are expected", "CProcessEnvironmentManager is ready",
                   "Steam needs to be online to update", "ProcessNextMessage: socket disconnected",
                   "Using update UI: sdl", "Using update UI: xwin", "Create window",
                   "Startup - Steam Client launched with", "Unable to read and verify install manifest",
                   "Steam Client launched with:", "Failed to write", "Failed to create symlinks",
                   "Failed to create socket directory", "Failed to bind()", "Failed to create a thread",
                   "listen failed", "Creating shared memory in", "Unable to access(W_OK|X_OK)",
                   "Writable and read-only inodes don't match", "X connection error received",
                   "Failed to create shared memory", "Failed to create a ProcessSingleton",
                   "SingletonCookie", "SingletonSocket", "SingletonLock",
                   "GetIPCConnectionDetails: /usr/libexec/lsof",
                   "GetIPCConnectionDetails: /usr/bin/lsof", "GetIPCConnectionDetails: /usr/sbin/lsof",
                   "GetIPCConnectionDetails", "Connection rejected", "Connection accepted",
                   "lsof: WARNING: unsupported format", "lsof: no process ID specified",
                   "XInput", "WebUITransportController", "Assertion Failed",
                   "WaitingForCredentials - OK", "Waiting for network", "WaitingForCredentials",
                   "Failed to get IPC connection details", "GetIPCConnectionDetails failed", "Steam Controller",
                   "Steam logging initialized", "XOpenIM() failed", "XRRGetOutputInfo Workaround",
                   "XRRGetCrtcInfo Workaround", "Running query: 1 - GpuTopology",
                   "Response: gpu_topology", "Saving response to:", "browser_subprocess_path",
                   "appid(steamsysinfo)", "appid(cefwebhelper)", "CefCrashReportingEnabled()",
                   "Failed to initialize CEF", "Missing X server", "The display server is missing",
                   "Failed to initialize Steam", "Failed to start Steam", "CEF initialized",
                   "Failed to initialize browser",
                   "Steamwebhelper is not responding", "steamwebhelper is not responding",
                   "Started webhelper process", "Timed out waiting for webhelper init",
                   "Failed creating offscreen shared JS context", "Failed to connect to master html process",
                   "a critical Steam component, is not responding", "SteamUI thread frame stalled for:",
                   "CWebSocketConnection (steamUI): failed to reach open state",
                   "CWebSocketConnection (clientdll): failed to reach open state",
                   "Websocket connection from:", "Failed to connect to websocket", "FirstPaint",
                   "RunSteamPlatform appears to have stalled", "ReapProcess: waitid failed:",
                   "Waiting for Steam web helper", "Not connected to Steam",
                   "SteamWebHelper", "SteamClientWebHelper", "WebHelper", "CefInitialize", "SteamShutdown",
                   "Failed to connect to Steam", "Failed to connect to localhost", "Connection refused",
                   "ERR_CONNECTION_REFUSED", "ERR_CONNECTION_RESET", "ERR_NAME_NOT_RESOLVED",
                   "ERR_INTERNET_DISCONNECTED", "ERR_TIMED_OUT", "ERR_CERT_AUTHORITY_INVALID",
                   "Failed to initialize graphics", "GPU process isn't usable", "GPU process launch failed",
                   "Failed to create GL context", "No matching fbConfigs", "GLXBadFBConfig",
                   "Timed out waiting", "timed out waiting", "Watchdog", "Received shutdown",
                   "Exiting due to", "Shutting down", "Browser process", "SSL handshake",
                   "WebSocket", "websocket", "Fatal Error", "Unhandled Exception",
                   "GPU process exited unexpectedly", "Failed to move to new namespace",
                   "Failed to unshare", "No usable sandbox", "Sending zygote magic failed",
                   "rc >= 0 || errno == EINTR", "process.IsValid()", "boot_pid",
                   "Failed to synchronise with parent zygote process", "Invalid pid from parent zygote",
                   "clock_gettime(clk_id, &ts)", "sys_sigaction", "Unable to set OOM score",
                   "Failed to adjust OOM score", "Check failed: GetCurrentProcId",
                   "SendZygoteChildPing", "ReceiveFixedMessage", "zygote_pid",
                   "ThreadHelpers::IsSingleThreaded", "DropAllCapabilities",
                   "Credentials::MoveToNewUserNS", "ChrootToSafeEmptyDir",
                   "Failed to initialize the V8 sandbox", "Failed to reserve",
                   "Check failed:",
                   "Failed global descriptor lookup", "state_ == State::kValue", "global_allocator",
                   "Invald memory region passed on command line", "SharedMemoryError::kNoError",
                   "Failed to launch zygote process", "Failed to receive boot message from zygote",
                   "Received invalid process ID for zygote", "Failed to receive hello message from zygote",
                   "Zygote process exited prematurely", "Zygote could not fork",
                   "limited_as", "Did not receive ping from zygote child",
                   "Kernel refuses to enable no-new-privs", "Kernel refuses to turn on BPF filters",
                   "Failed to initialize sandbox", "Failed to initialize Vulkan",
                   "Failed to connect to the socket", "Failed to load the native module",
                   "Failed to create a socket", "Failed to create pipe", "Failed to initialize GTK",
                   "Failed to create",
                   "InitializeSandbox() called with multiple threads", "Out of memory",
                   "re-launching steam in SteamRT runtime", "ReexecToLauncher",
                   "Failed to load steamui.so", "Failed to load steamui", "Failed to launch", "Fatal Assertion Failed", "assertion failed",
                   "X Error of failed request", "undefined symbol", "cannot open shared object file",
                   "error while loading shared libraries", "child terminated by signal",
                   "Failed to load module"):
        if phrase in line:
            return phrase
    if re.fullmatch(r"X11 launcher wait status [0-9]+", line):
        return line
    if re.search(r"(?i)token|cookie|login|password|credential|sessionid|authorization|://|[?=&]|[A-Za-z0-9_-]{40}", line):
        return None
    if not re.match(r"^(?:bwrap:|pv-adverb\[|pressure-vessel-|srt-|steamwebhelper\[|ReexecSteamLinux:|"
                    r"/[\w./+-]+: |[\w.+-]+: error while loading shared libraries:)", line):
        return None
    return "".join(c for c in line if " " <= c <= "~")[:300]


def steam_socket_counts(lines):
    """Count complete lsof reports without printing any field values."""
    import re
    requests = matched = 0
    peers = {}
    selected = None
    proc = parent = uid = None
    addr = r"(?:localhost|127\.0\.0\.1):([0-9]{1,5})"
    for line in lines:
        if "GetIPCConnectionDetails: " not in line:
            continue
        entry = line.partition("GetIPCConnectionDetails: ")[2].strip()
        if m := re.fullmatch(r"/usr/(?:s?bin|libexec)/lsof -P -F upnR -i TCP@127\.0\.0\.1:([0-9]{1,5})", entry):
            requests += 1
            peers.clear()
            proc = parent = uid = None
            selected = m[1]
        elif not selected:
            continue
        elif m := re.fullmatch(r"p([0-9]{1,10})", entry):
            proc, parent, uid = m[1], None, None
        elif m := re.fullmatch(r"R([0-9]{1,10})", entry):
            parent = m[1]
        elif m := re.fullmatch(r"u([0-9]{1,10})", entry):
            uid = m[1]
        elif m := re.fullmatch(r"n" + addr + "->" + addr + r"(?: \(ESTABLISHED\))?", entry):
            if selected not in m.groups() or not (proc and parent and uid):
                continue
            other = peers.get((m[2], m[1]))
            if other and other[0] != proc and other[1] == uid and m[1] != m[2]:
                matched += 1
                selected = None
            peers[m.groups()] = proc, uid
    return requests, matched


class SteamCM:
    """Observe Valve's connection manager, separately from local UI sockets.

    Only the disposable installer disk is inspected. Remember a prefix length
    and digest, not lines, endpoints, ticket material or account identifiers.
    Never attribute a previous boot's events to a reconnect or an offline VM.
    """
    def __init__(self):
        self.prefix = None

    def observe(self, lines):
        from collections import Counter
        from hashlib import sha256
        if not lines or any("cannot open" in line for line in lines):
            return None
        raw = "\n".join(lines).encode()
        old = self.prefix
        self.prefix = len(raw), sha256(raw).digest()
        if old is not None:
            size, digest = old
            if len(raw) < size or sha256(raw[:size]).digest() != digest:
                return None  # log rotated or its retained tail moved
            raw = raw[size:]
        events = Counter()
        for line in raw.splitlines():
            if b"GetCMListForConnect -- got" in line and b"WebSocket CMs" in line:
                events["directory"] += 1
            elif b"GetCMListForConnect -- web API call failed" in line:
                events["directory-failed"] += 1
            elif b"PingWebSocketCM()" in line:
                events["probe"] += 1
            elif b"ConnectionDisconnected(" in line:
                events["disconnected"] += 1
            elif b"ConnectFailed(" in line:
                events["failed"] += 1
            elif b"ConnectionCompleted()" in line and b" WebSocket)" in line:
                events["completed"] += 1
        return dict(events)


def steam_disk_logs(disk, cm=None):
    """Inspect only the private, freshly generated test Home, using its guest VFS.
    SteamRT may move all output to its own files after starting srt-logger.
    Do not include an old startup record in the evidence for the next boot.
    """
    from contextlib import redirect_stdout
    import io
    records = {}
    with session(disk, prefer_kvm=True) as vm:
        import re
        # Discover missing resources in the installer's own tree. Use only
        # exact filenames, report size (never file contents) and batch the
        # guest queries to stay below the interactive command line limit.
        prefix = "/home/steam/.local/share/Steam/"
        paths = ("package/steam_client_steamrt64.installed", "package/steam_client_steamrt64.manifest",
                 "ubuntu12_32/vulkandriverquery", "ubuntu12_64/vulkandriverquery",
                 "steamrt64/steam", "steamrt64/steamsysinfo", "steamrt64/steamwebhelper.sh",
                 "steamrt64/steamwebhelper", "steamrt64/steamui.so", "steamrt64/steamclient.so",
                 "steamrt64/libcef.so", "steamrt64/libtier0_s.so", "clientui/steamui.html",
                 "steamui/index.html", "steamui/ui.js", "steamui/css/ui.css",
                 "steamrt64/icudtl.dat", "steamrt64/resources.pak", "steamrt64/v8_context_snapshot.bin",
                 "steamrt64/locales/en-US.pak", "steamrt64/chrome_100_percent.pak",
                 "steamrt64/chrome_200_percent.pak", "steamrt64/libEGL.so", "steamrt64/libGLESv2.so")
        sizes = {}
        for start in range(0, len(paths), 3):
            batch = paths[start:start + 3]
            with redirect_stdout(io.StringIO()):
                command = "desktopuser --steam /usr/bin/stat -Lc 'probe %n %s' " + " ".join(
                    prefix + path for path in batch)
                vm.process.stdin.write((command + "\n").encode("ascii"))
                vm.process.stdin.flush()
                out = vm.expect(timeout=60, sensitive=True)
            for path in batch:
                m = re.search(r"^probe " + re.escape(prefix + path) + r" ([0-9]{1,12})\r?$", out, re.M)
                if m:
                    sizes[path] = int(m.group(1))
        print("Steam installed resources (bytes)", sizes)
        for name in ("bootstrap_log.txt", "console-linux.txt", "console_log.txt",
                     "webhelper-linux.txt", "cef_log.txt", "webhelper.txt", "steamwebhelper.log",
                     "steamui_system.txt", "steamui_html.txt", "connection_log.txt", "browser_log.txt",
                     "steamui_login.txt", "steamui_log.txt", "webhelper_js.txt", "steamui.txt", "transport_client.txt",
                     "transport_steamui.txt"):
            path = "/home/steam/.local/share/Steam/logs/" + name
            # This disposable VM never accepts input from a real Steam user.
            # Only print a few startup diagnostics, never the entire logs.
            with redirect_stdout(io.StringIO()):
                command = f"desktopuser --steam /usr/bin/tail -c 65536 {path}\n"
                vm.process.stdin.write(command.encode("ascii"))
                vm.process.stdin.flush()
                out = vm.expect(timeout=60, sensitive=True)
            lines = out.splitlines()[1:-1]
            if cm is not None and name == "connection_log.txt":
                events = cm.observe(lines)
                print("Steam CM events this boot", events if events is not None else "unavailable")
                if events and "completed" in events:
                    print("Steam CM WebSocket completed during this boot. Account login untested.")
            records[name] = steam_start_count("\n".join(lines).encode())
            print("Steam log", name, "amd64 launches", records[name], "lines", len(lines))
            # Only fixed subsystem names and a source line number may
            # leave the diagnostic VM. Never publish raw browser logs.
            origins = ("zygote_host_impl_linux", "zygote_linux", "zygote_main_linux", "sandbox_linux",
                       "sandbox_bpf", "credentials", "namespace_sandbox", "thread_helpers",
                       "gpu_process_host", "ozone_platform_x11", "browser_main_loop",
                       "process_singleton_posix", "process_linux", "partition_root", "v8_initializer",
                       "shared_memory_region_posix", "platform_shared_memory_region_posix",
                       "network_service_instance_impl", "browser_main_runner_impl", "cef_main_runner",
                       "zygote_communication_linux", "zygote_communication_linux_internal", "unix_domain_socket",
                       "proc_util", "sandbox", "page_allocator", "partition_address_space",
                       "platform-posix", "sandbox_seccomp_bpf_linux", "init_process_reaper",
                       "platform_shared_memory_mapper_posix", "message_pump_epoll", "socket_utils_posix",
                       "channel_posix", "channel_linux", "node_link_memory", "x11_shm_image_pool",
                       "x11_connection", "render_process_host_impl", "zygote_main", "child_thread_impl",
                       "time_now_posix", "process_util_linux", "process_metrics_linux", "platform_thread_linux",
                       "platform_thread_posix", "platform_thread", "process_posix", "rand_util_posix",
                       "thread_pool_impl", "message_pump_glib", "simple_watch", "scoped_file",
                       "thread", "thread_local_storage", "content_main_runner_impl", "utility_main",
                       "zygote_utils", "global_descriptors", "histogram_shared_memory", "field_trial",
                       "shared_buffer", "node_link", "shared_memory_mapper", "field_trial_params",
                       "file_util_posix", "path_service", "base_shared_memory", "content_main")
            site = re.compile(r"(?:FATAL|ERROR):[^\r\n\]]{0,180}?\b(" + "|".join(origins)
                              + r")\.cc(?:\(|:)([0-9]{1,6})")
            sites = sorted(set(site.findall(out)))
            if sites:
                print("Steam browser source locations", sites[:20])
            requests, matches = steam_socket_counts(lines)
            if requests:
                print("Steam socket inspections in log tail and matched owner pairs", requests, matches)
            hits = [msg for line in lines if (msg := steam_issue(line))]
            # Keep first-seen startup milestones even if a repeated
            # browser warning would push them out of the last 24 lines.
            for line in list(dict.fromkeys(hits))[:64]:
                print("Steam runtime", line)
    return records


def presented_steam_form(log):
    """Match the same completed frame in the X11 server and the desktop."""
    import re
    if (b"X11 Steam sign-in title" not in log or b"X11 launcher wait status" in log or
            b"native exit /usr/bin/steam " in log):
        return False
    shown = set(re.findall(rb"^YDE Steam frame ([0-9]+)\r?$", log, re.M))
    form = rb"^X11 Steam sign-in title and painted window [0-9]+x[0-9]+ frame ([0-9]+)\r?$"
    # X11 emits a new marker only after another sampling interval. A
    # single stale or repeated frame is insufficient to confirm login UI.
    frames = {int(s) for s in re.findall(form, log, re.M) if s in shown}
    return len({seq for seq in frames if seq > 0 and not seq % 2}) >= 2


def steam_outcome(stages, statuses, log):
    """Report each stage separately. No inferred success from a green job."""
    order = iter(kind for pid, kind in stages)
    container = all(k in order for k in (10, 4, 2, 3, 1))
    helper = container and 5 in order
    live = iter(kind for pid, kind in stages if kind not in (1, 5) or pid not in statuses)
    form = all(k in live for k in (10, 4, 2, 3, 1, 5)) and presented_steam_form(log)
    return container, helper, form


def steam_table(phase, result, responses=None):
    path = os.getenv("GITHUB_STEP_SUMMARY")
    if not path:
        return
    with open(path, "a", encoding="utf-8") as output:
        if phase == "install":
            print("### Steam on Usherb\n", file=output)
            print("Installation and a second online boot must display the sign-in form."
                  " The mouse probe moves over the two empty inputs without clicking,"
                  " using PS/2 at 1280×720 and VMMouse at 2560×1440."
                  " Account access and library games are untested.\n", file=output)
            print("| Guest boot | Client under Bubblewrap | Webhelper executed |"
                  " Stable sign-in form displayed | Pointer responses |", file=output)
            print("|---|---|---|---|---|", file=output)
        cells = ["Confirmed" if passed else "Unconfirmed" for passed in result]
        cells.append(f"{responses}/5" if responses is not None else "Not measured")
        print("|", phase, "|", " | ".join(cells), "|", file=output)


def exhausted_webhelper(events):
    """Repeated large POSIX shm ENOSPC in one running CEF process."""
    helpers = {}
    for pid, event, status, arg in events:
        if event == 0x7ff6 or event == 0x7ff7:
            helpers.pop(pid, None)
            if event == 0x7ff7 and arg == 5:
                helpers[pid] = 0
        elif (pid in helpers and event == 0x7f1c and arg >> 12 == 4 and
              ((arg >> 6) & 63) >= 24):
            helpers[pid] = helpers[pid] + 1 if status == -28 else 0
    return any(count >= 8 for count in helpers.values())


def observe_steam(vm, download=False, reuse=False, reconnect=False, observed=None):
    """No personal profile, account or stored client files in this VM."""
    import struct
    import re
    if download or reuse:
        # Both boots need a live X server and the same desktop environment.
        # No account data or simulated keyboard input inside the client.
        from xdesktop import launch
        width, height = (2560, 1440) if reconnect else (1280, 720)
        log, _, _ = launch(vm, 4, width, height)
    else:
        cmd = "desktopuser --lib32 /opt/audit/steam"
        vm.process.stdin.write((cmd + "; echo bootstrap-rc=$?\n").encode())
        vm.process.stdin.flush()
        log = bytearray()
    offset = 0
    captured = False
    deadline = time.monotonic() + (300 if download or reconnect else (160 if reuse else 45))
    watching = False
    client_started = False
    monitor = HomeProgress(Path("data.raw"), vm) if download else None
    hover = None
    layout_deadline = None
    next_ipc_check = 0
    while time.monotonic() < deadline:
        if monitor is not None:
            monitor.sample(log)
            # Do not spend the updater's 20-minute download budget on a
            # stalled CEF after installation. Keep two minutes for recovery
            # and the full form check. A missing form still fails the job.
            if (client_started and hover is None and layout_deadline is None and
                    time.monotonic() >= next_ipc_check):
                next_ipc_check = time.monotonic() + 15
                raw = Path("trace.bin").read_bytes()
                if exhausted_webhelper(struct.iter_unpack("<HHhH", raw[:len(raw)//8*8])):
                    print("Steam webhelper repeated shared memory ENOSPC, observing recovery",
                          flush=True)
                    layout_deadline = time.monotonic() + 120
                    deadline = min(deadline, layout_deadline)
        if (download or reuse) and b"X11 mapped window" in log:
            captured = True
        if presented_steam_form(log):
            if not (download or reconnect):
                break
            if hover is None:
                from steam_hover import SteamHover
                hover = SteamHover(qhd=reconnect)
                deadline = max(deadline, time.monotonic() + 55)
            if hover.observe(vm, log):
                break
        if not select.select([vm.process.stdout], [], [], .25)[0]:
            continue
        data = os.read(vm.process.stdout.fileno(), 8192)
        if not data:
            raise RuntimeError("VM stopped during bootstrap")
        log.extend(data)
        if b"CPU fault" in log or b"Halted." in log or len(log) > 1024 * 1024:
            raise RuntimeError("Kernel failure or excessive output during bootstrap")
        if download and not watching and b"Starting Valve bootstrap on Usherb" in log:
            watching = True
            # The signed updater fetches about 500 MiB, then unpacks it.
            deadline = time.monotonic() + 1200
        if download and not client_started and b"Starting Valve client on Usherb" in log:
            # Valve currently migrates from ubuntu12 (i386) to steamrt64.
            # The latter can download a second update before starting CEF.
            client_started = True
            deadline = max(deadline, time.monotonic() + 1200)
        # The installer can legitimately need 20 minutes for a second
        # download. Once the actual webhelper owns the visible sign-in
        # window, stop waiting on the updater timer. Allow three minutes
        # for rendering instead. A missing form still fails verification.
        if (download or reconnect) and layout_deadline is None and b"X11 Steam bands" in log:
            layout_deadline = time.monotonic() + 180
            deadline = min(deadline, layout_deadline)
        # A guest fault is already a hard failure below. Preserve
        # diagnostics and allow 20 s for cleanup instead of spending
        # the entire update timeout on a terminated helper.
        if (download or reuse) and b"User fault vector=" in log:
            deadline = min(deadline, time.monotonic() + 20)
        if log.endswith((PROMPT, b"tester@usherb:~$ ")) or (
                (download or reuse) and b"native exit /usr/bin/steam status=" in log):
            break
    if download:
        import re
        monitor.measure("finish")
        progress = re.findall(rb"Downloading update \(([0-9,]+) of ([0-9,]+) KB\)", log)
        if progress:
            print("Steam update progress in KiB", *[n.decode() for n in progress[-1]])
        print("Steam updater observed unpack:", b"Extracting" in log)
        print("Steam updater observed install:", b"Installing update" in log)
        print("Steam updater reported completion:", b"Update complete" in log)
        print("Steam desktop wait status:", re.findall(rb"native exit /usr/bin/steam status=([0-9]+)", log))
        print("Steam X11 surface observed:", captured)
        if not captured:
            raise AssertionError("No Steam updater window with nonuniform pixels")
        for code in re.findall(rb"native exit /usr/bin/steam status=([0-9]+)", log):
            if int(code):
                print("::warning::Steam exited with wait status", int(code),
                      "after updater launch. No login or gameplay verified.")
        print("Steam update restart requested:", b"Steam requested restart (42)" in log)
        print("Steam updated ELF selected:", b"Starting Valve client on Usherb" in log)
        print("Observer ended at timeout:", time.monotonic() >= deadline)
        print("Valve update manifest received:", b"Downloaded new manifest:" in log)
    if download or reuse:
        import re
        # The installer's message has the same prefix. Require a message
        # from the real amd64 executable itself, not just our exec attempt.
        launches = steam_start_count(log)
        print("Valve amd64 terminal startup count", launches, flush=True)
        for line in log.splitlines():
            if re.fullmatch(rb"(?:X11 Steam candidate [0-9]+x[0-9]+ title [01] geometry [01]|"
                            rb"X11 Steam bands(?: [1-5]@[0-9]{1,3}-[0-9]{1,3}){0,14}|"
                            rb"X11 Steam window [0-9]{1,2} [0-9]+x[0-9]+ class [0-3]|"
                            rb"X11 Steam metadata [0-9]+x[0-9]+ type [0-6] flags [0-9]{1,3} owner [0-9]{1,5}|"
                            rb"X11 mapped window [0-9]+x[0-9]+|"
                            rb"X11 launcher wait status [0-9]{1,5}|"
                            rb"X11 enumeration error [0-9]{1,3} request [0-9]{1,3}|"
                            rb"X11 Steam sign-in title and painted window [0-9]+x[0-9]+ frame [0-9]+)", line):
                print("Steam stage", line.decode())
            elif line.startswith(b"User fault vector"):
                print("Steam guest fault", shutdown_faults(line))
            elif line in (b"X11 anonymous setup refused", b"X11 local peer verified", b"X11 pathname peer verified",
                          b"X11 server and pixel readback OK"):
                print("Steam stage", line.decode())
            elif m := re.match(rb"^ +Major opcode of failed request: +([0-9]{1,3})\b", line):
                print("Steam stage X11 failed request opcode", int(m[1]))
            elif msg := steam_issue(line.decode("ascii", "replace")):
                print("Steam stage", msg)
        if b"Steam unprivileged dual-ABI filter active" not in log:
            raise AssertionError("Steam launched without confirming its syscall policy")
        print("Steam no-new-privileges and dual-ABI seccomp policy confirmed")
        if os.environ.get("USHERB_WINE_TEST") == "1":
            if b"Steam PE64 descriptor verified" not in log:
                raise AssertionError("Steam did not verify the installed compatibility tool")
            print("Steam system compatibility tool descriptor verified")
            print("Steam compatibility access observed (watch, VDF, manifest)",
                  b"Steam PE64 diagnostic watching two tool files" in log,
                  b"Steam PE64 diagnostic compatibility VDF read" in log,
                  b"Steam PE64 diagnostic toolmanifest read" in log)
        if (b"X11 anonymous setup refused" not in log or
                b"X11 local peer verified" not in log or b"X11 pathname peer verified" not in log or
                b"X11 server and pixel readback OK" not in log):
            raise AssertionError("Steam requires an authenticated local X11 display on both boots")
    # Only the probe fetches the installer. The updater itself always checks
    # for updates, so 'Downloading manifest' is expected even with no NIC.
    if reuse:
        old = (b"Steam bootstrap reused from Home, SHA256 OK" in log and
               b"Starting Valve bootstrap on Usherb" in log)
        updated = (b"Steam updated client reused from Home, SHA256 OK" in log and
                   b"Starting Valve client on Usherb" in log)
        if b"Valve package SHA256 OK" in log or not (old or updated):
            raise AssertionError("Restart did not reuse the verified Steam executable")
        if reconnect and not updated:
            raise AssertionError("Network restart did not select the installed x86-64 client")
    if download and b"Downloaded new manifest:" not in log:
        raise AssertionError("Valve's updater did not receive its release manifest")
    if download and b"Steam sealed i386 ELF SHA256 OK" not in log:
        raise AssertionError("Guest could not fetch and seal the Valve bootstrap")
    # Only this one executable in the fresh VM uses int 0x80 here.
    trace = Path("trace.bin").read_bytes()[offset:]
    seen = [(p, nr-32768, status) for p, nr, status, _ in
            struct.iter_unpack("<HHhH", trace[:len(trace)//8*8]) if 32768 <= nr < 33280]
    if download or reuse:
        tail = trace[300000 * 8:]
        if tail:
            print("Late process and allocation events (pid, nr, status, MiB)",
                  list(struct.iter_unpack("<HHhH", tail[:len(tail)//8*8]))[-40:])
    if not (reuse and updated) and len(seen) < 10:
        raise AssertionError("No sustained i386 execution from the Valve package")
    print("Steam i386 bootstrap entered the kernel", len(seen), "times")
    print("Steam i386 last calls", seen[-20:])
    from collections import Counter
    print("Steam i386 calls by count", Counter(n for _, n, _ in seen).most_common(20))
    print("Steam i386 failures", Counter((n, s) for _, n, s in seen if -4096 < s < 0).most_common(32))
    print("Steam i386 file operation failures", [(n, s) for _, n, s in seen
          if n in (4, 38, 39, 83, 93, 118, 148, 181, 194, 296, 301, 302, 304, 353)
          and -4096 < s < 0][-20:])
    print("Steam failed socket options (level, option, status)", sorted({
        (opt >> 8, opt & 255, status) for _, nr, status, opt in
        struct.iter_unpack("<HHhH", trace[:len(trace)//8*8])
        if nr-32768 in (102, 365, 366) and opt and status < 0}))
    print("i386 mmap allocation failure sizes (MiB)", [opt for _, nr, _, opt in
          struct.iter_unpack("<HHhH", trace[:len(trace)//8*8]) if nr == 0x7ff8][-16:])
    if time.monotonic() >= deadline:
        scheduler_snapshot(vm)
    events = list(struct.iter_unpack("<HHhH", trace[:len(trace)//8*8]))
    stages = [(p, kind) for p, nr, status, kind in events if nr == 0x7ff7]
    print("Steam exec classes (pid, class)", stages[-48:])
    probes = {p for p, k in stages if k == 21}
    print("SteamRT lsof executions", len(probes), "wait statuses", Counter(
        code for p, nr, _, code in events if nr == 0x7ff6 and p in probes))
    starts = {p: events[i-1][3] for i, (p, nr, _, k) in enumerate(events)
              if i and nr == 0x7ff7 and k == 21 and events[i-1][1] == 0x7f13}
    elapsed = [(events[i-1][3] - starts[p]) % 65536 for i, (p, nr, _, _) in enumerate(events)
               if i and nr == 0x7ff6 and p in starts and events[i-1][1] == 0x7f13]
    if starts:
        print("SteamRT lsof deciseconds min/max", min(elapsed, default=None), max(elapsed, default=None),
              "write counts (fd, bytes, errno)", Counter((1 + (k >> 15), k & 32767, -rc)
                  for p, nr, rc, k in events if p in probes and nr == 0x7f1e).most_common(10))
    statuses = {p: opt for p, nr, _, opt in events if nr == 0x7ff6}
    print("Steam Vulkan driver queries (ABI, wait status)",
          [(32 if kind == 22 else 64, statuses.get(pid)) for pid, kind in stages
           if kind in (22, 23)][-8:])
    print("Steam process exits (pid, wait status)", [(p, opt) for p, opt in statuses.items()
          if opt or any(pid == p for pid, _ in stages)][-48:])
    runtime_abi(events)
    for pid in dict.fromkeys([p for p, k in stages if k in (1, 5)][-7:]):
        print("Valve command failures", pid,
              [(opt, rc) for p, nr, rc, opt in events if nr == 0x7ff5 and p == pid][-28:])
    print("Steam private runtime failures (pid, syscall, errno)", Counter(
          (p, opt, -rc) for p, nr, rc, opt in events if nr == 0x7ff5).most_common(48))
    print("Runtime setup failures", [(p, nr, status, opt) for p, nr, status, opt in events
          if nr in (157, 317, 272, 308, 155, 165, 442, 166) and -4096 < status < 0][-24:])
    result = steam_outcome(stages, statuses, log)
    if observed is not None:
        # Keep the stage evidence even if the process is found to have
        # faulted below. A fault always fails the job and invalidates login.
        observed[:] = (result[0], result[1], False)
    signin = result[2]
    print("Steam sign-in frame presented by desktop:", presented_steam_form(log))
    print("Steam webhelper executed and painted sign-in window observed:", signin)
    if signin and (download or reconnect):
        # Record only counts and kernel decisions. A launcher policy by
        # itself does not establish that the client installed its own.
        stacked = {pid for pid, nr, status, option in events
                   if nr == 0x7f24 and status == 0 and option & 1023 in (22, 317)
                   and option >> 10 >= 2}
        print("Steam processes adding a second syscall filter", len(stacked))
        if not stacked:
            raise AssertionError("Missing application filter above the launcher policy")
    if (download or reconnect) and not signin:
        print("::warning::Steam sign-in window not confirmed by the live guest.")
    if hover is not None:
        hover.summary()
    print("Steam account login and library games: UNTESTED")
    if download or reuse:
        if b"FATAL: Steam cannot run." in log or b"Fatal Assertion Failed" in log:
            raise AssertionError("Steam reported a fatal initialization failure")
    if b"User fault" in log:
        raise AssertionError("A Valve process faulted in the test VM")
    if download or reuse:
        if b"Steam Client launched with:" not in log and b"Steam updated client reused" not in log:
            raise AssertionError("Steam bootstrap did not reach its startup message")
        if b"The futex facility returned an unexpected error code" in log:
            raise AssertionError("i386 glibc aborted a futex wait")
        return launches, result, hover.responses.bit_count() if hover else None


def shutdown_faults(data):
    """Do not disclose paths, instruction pointers, arguments or client logs."""
    import re
    known = set(b"steam steamwebhelper steam-probe Xvfb xsession dbus-daemon srt-logger "
                b"steam-runtime-launch-client steam-runtime-supervisor srt-client-container "
                b"pressure-vessel-wrap pv-adverb srt-bwrap steam-runtime-launcher-service "
                b"x86_64-linux-gnu-srt-launcher-service steam-launch-wrapper steam_monitor bash dash".split())
    pattern = (rb"(User|CPU) fault vector=0x([0-9a-f]{16})"
               rb"(?: pid=0x([0-9a-f]{16}) program=([^\r\n]{1,512}?))?"
               rb" error=0x([0-9a-f]{16})")
    faults = []
    for m in re.finditer(pattern, data):
        app = (m[4] or b"").rsplit(b"/", 1)[-1]
        name = app.decode("ascii") if app in known else "other"
        faults.append((m[1].decode("ascii"), int(m[2], 16), int(m[3] or b"0", 16),
                       name, int(m[5], 16)))
        if len(faults) == 12:
            break
    return faults


def close_steam(vm):
    """Use the desktop shortcut after collecting evidence. Never type
    text or click on the sign-in form. Do not copy the screen or logs."""
    import re
    import struct
    offset = Path("trace.bin").stat().st_size
    start = time.monotonic()
    key(vm, "f4", "alt")
    tail = bytearray()
    status = None
    while time.monotonic() - start < 110 and len(tail) <= 1024 * 1024:
        if not select.select([vm.process.stdout], [], [], .25)[0]:
            continue
        chunk = os.read(vm.process.stdout.fileno(), 8192)
        if not chunk:
            break
        tail.extend(chunk)
        status = re.search(rb"^native exit /usr/bin/steam status=([0-9]{1,5})\r?\n", tail, re.M)
        if status or (b"CPU fault" in tail and b" cs=" in tail):
            break
    print("Steam shutdown seconds", round(time.monotonic() - start, 1))
    markers = (b"X11 close delivered", b"X11 no close protocol", b"X11 graceful close timed out",
               b"Steam control FIFO available", b"Steam session shutdown queued",
               b"desktopbus: session lost", b"D-Bus session stopped", b"Stopping X11 display",
               b"X11 application tree stopped", b"X11 descendants still active")
    # The order matters: a CEF trap before launcher exit differs from a
    # disconnect after X or D-Bus teardown. Never copy untrusted log lines.
    stages = (*markers, b"User fault vector=", b"CPU fault vector=", b"native exit /usr/bin/steam ",
              b"Steam launcher stopped", b"Steam helper tree stopped", b"Steam helper timeout")
    print("Steam close markers", [name.decode() for name in sorted(
        (tag for tag in stages if tag in tail), key=tail.index)])
    issues = {browser_shutdown_issue(line) for line in tail.decode(errors="replace").splitlines()}
    print("Steam shutdown browser markers", sorted(issues - {None})[:6])
    with Path("trace.bin").open("rb") as stream:
        stream.seek(offset - offset % 8)
        trace = stream.read()
    events = list(struct.iter_unpack("<HHhH", trace[:len(trace)//8*8]))
    print("Steam shutdown exits (pid, wait status)",
          [(p, opt) for p, nr, _, opt in events if nr == 0x7ff6][-48:])
    if b"CPU fault" in tail or b"User fault" in tail:
        print("Steam shutdown faults (level, vector, pid, program, error)", shutdown_faults(tail))
        print("Steam shutdown traps (tid, vector, error, category, library)",
              [(p, -rc-1, opt & 31, (opt >> 5) & 7, opt >> 8)
               for p, nr, rc, opt in events if nr == 0x7f04][:12])
        raise AssertionError("Guest fault during Steam shutdown")
    if not status:
        raise AssertionError("No desktop acknowledgement of Steam close")
    before = tail[:status.start()]
    stopped = b"X11 application tree stopped" in before
    print("Steam supervisor exit", int(status[1]), "descendants gone", stopped)
    if int(status[1]) or not stopped or b"D-Bus session stopped" not in before:
        raise AssertionError("Steam shutdown did not finish normally")


def play_after_steam(vm):
    """Reuse the running uShell desktop only after confirmed shutdown.
    Do not request QMP screendumps from a VM that has run Steam."""
    print("After Steam: testing F3 on the same QHD desktop", flush=True)
    data = bytearray()

    def expect(marker, seconds):
        limit = time.monotonic() + seconds
        while time.monotonic() < limit and len(data) < 1024 * 1024:
            if not select.select([vm.process.stdout], [], [], .25)[0]:
                continue
            more = os.read(vm.process.stdout.fileno(), 8192)
            if not more:
                break
            data.extend(more)
            if b"CPU fault" in data or b"User fault" in data:
                raise AssertionError(f"Fault after Steam shutdown {shutdown_faults(data)}")
            if marker in data:
                print("After Steam:", marker.decode(), flush=True)
                return
            if b"native exit /usr/bin/shift-lane-rt status=" in data and not marker.startswith(b"native exit"):
                break
        raise AssertionError("Missing game milestone: " + marker.decode())

    key(vm, "f3")
    for _ in range(7):
        key(vm, "down")
    expect(b"YDE installed Runtime game selected", 30)
    key(vm, "ret")
    expect(b"YDE Runtime game start panel", 210)
    if (b"Shift Lane inside pressure-vessel as UID 1000" not in data or
            b"D-Bus session OK" not in data):
        raise AssertionError("Game outside the installed Steam Runtime")
    key(vm, "spc")
    key(vm, "left")
    expect(b"YDE Runtime game steering", 55)
    key(vm, "spc")
    expect(b"YDE Runtime game paused", 40)
    key(vm, "esc")
    expect(b"native exit /usr/bin/shift-lane-rt status=0", 65)
    if b"X11 application tree stopped" not in data or b"D-Bus session stopped" not in data:
        raise AssertionError("Unclean game shutdown on the shared desktop")
    print("Shift Lane through SteamRT after Steam exit, without reboot OK", flush=True)


def check_valve_libraries():
    """Trace dependencies first. Run the signed bootstrap as UID 1000 only
    on a throwaway VM without network, user files, or account details."""
    with session() as vm:
        vm.run("test -x /opt/audit/steam && echo isolated-object", "isolated-object")
        out = vm.run("LC_ALL=C LD_LIBRARY_PATH=/lib32 /lib/ld-linux.so.2 "
                     "--list /opt/audit/steam; echo trace-rc=$?", "trace-rc=0", timeout=90)
        for soname in ("libc.so.6", "libm.so.6", "libpthread.so.0", "libdl.so.2", "librt.so.1"):
            if not any(line.strip().startswith(soname + " => /") for line in out.splitlines()):
                raise AssertionError("Unresolved Valve bootstrap dependency " + soname)
        if "not found" in out:
            raise AssertionError("Some libraries were not resolved")
        print("Valve bootstrap dependencies resolved in Usherb.")
        vm.run("desktopuser --test", "desktopuser OK", timeout=60)
        vm.run("desktopuser --exec-test", "24 MiB amd64 snapshot integrity OK", timeout=135)
        vm.run("desktopuser --lib32 /usr/bin/elf32pie && echo guest32-ok", "guest32-ok", timeout=40)
        observe_steam(vm)


def scheduler_snapshot(vm):
    """Read the emulated scheduler on a test timeout. No guest files are saved."""
    import struct
    # Match the desktop x86-64 task table in process.c. Only report wait
    # states and syscall numbers, never saved user buffers, paths or keys.
    path = Path("state.tmp")
    slots = 384
    try:
        vm.qmp("pmemsave", val=504 << 20, size=slots * 1280, filename=str(path))
        data = path.read_bytes()
    finally:
        path.unlink(missing_ok=True)
    names = ("free", "run", "retry", "sleep", "futex", "vfork", "linger", "exited", "zombie")
    rows = []
    joins = []
    for offset in range(0, len(data), 1280):
        pid, group, status, execed, stopped, changed, fatal, parent, held, leader, state = \
            struct.unpack_from("<11i", data, offset + 1184)
        if not state:
            continue
        if not (0 < state < len(names) and 0 < pid < 32768 and 0 <= leader < slots):
            print("Scheduler layout changed, skipping diagnostic")
            return
        nr, arg, op = struct.unpack_from("<3Q", data, offset)
        if state == 4 and nr == 202 and op == 265:
            joins.append((pid, leader, struct.unpack_from("<Q", data, offset + 24)[0]))
        rows.append((pid, leader, names[state], nr if state in (2, 4) else None,
                     op if state == 4 else None))
    from collections import Counter
    print("Guest tasks by leader", len(rows), Counter(t[1] for t in rows))
    print("Guest tasks (pid, leader slot, state, syscall, futex op)", rows[:100])
    living = {(pid, leader) for pid, leader, state, *_ in rows if state not in ("exited", "zombie")}
    print("Possible thread joins (waiting TID, live TID in group)",
          [(pid, tid if (tid, leader) in living else None) for pid, leader, tid in joins][:100])


def client_pixels(w, h, frame):
    if (w, h) != (1280, 720):
        raise AssertionError(f"Native window replaced the desktop: {w}x{h}")
    return b"".join(frame[(y*w+240)*3:(y*w+1040)*3] for y in range(96, 696))


def example_body(frame):
    # Exclude browser chrome, the centered icon, progress text and cursor.
    # Require ink on multiple lines, not simply the page's background colour.
    lines = 0
    for y in range(210, 490):
        row = frame[(800*y+160)*3:(800*y+640)*3:3]
        if sum(x < 120 for x in row) >= 24:
            lines += 1
    return lines > 16


def check_website(vm, log, direct):
    """Use a fresh profile and a public HTTPS origin. No proxy or custom CA."""
    start = time.monotonic()
    deadline = start + 310
    success = False
    filename = "native-firefox-web" if direct else "native-firefox-browse"
    try:
        while time.monotonic() < deadline:
            if b"Wayland saw the Example Domain title" in log:
                # The title, status icon and empty background appear long
                # before the body under TCG. Wait for several actual lines.
                time.sleep(1)
                w, h, rgb = vm.screenshot()
                if not direct:
                    rgb = client_pixels(w, h, rgb)
                    w, h = 800, 600
                if (w, h) == (800, 600) and example_body(rgb):
                    print("Firefox public HTTPS title and page content detected after first frame, seconds",
                          round(time.monotonic() - start, 1))
                    (MACHINE.parent / ("firefox.web-ok" if direct else "firefox.browse-ok")).touch()
                    success = True
                    return
            if b"User fault" in log or b"native exit" in log:
                break
            if select.select([vm.process.stdout], [], [], .5)[0]:
                data = os.read(vm.process.stdout.fileno(), 8192)
                if not data:
                    break
                log.extend(data)
                del log[:-96000]
        raise AssertionError("Firefox did not display the public HTTPS page")
    finally:
        save_frame(vm, filename)
        if not success:
            print(log[-2000:].decode(errors="replace"))
            scheduler_snapshot(vm)


def enter_location(vm, scheme, path, label, retry=True):
    """Give PS/2 focus and the address text time to appear before sending Enter."""
    # Let the previous key-up reach the guest even if TCG is behind.
    # A missing character may otherwise launch a search instead of a URL.
    def type_text(vm, value):
        for char in value:
            key(vm, {"/": "slash", ".": "dot"}.get(char, char))
            time.sleep(.14)
    def pump():
        # The first address has a separate reader thread. During the second
        # navigation drain startup messages while waiting for focus and paint.
        if label == "second" and select.select([vm.process.stdout], [], [], 0)[0]:
            data = os.read(vm.process.stdout.fileno(), 8192)
            if not data or any(m in data for m in (b"native exit", b"User fault", b"Halted.")):
                raise AssertionError("Browser stopped before second navigation")
    key(vm, "l", "ctrl")
    # The focus outline is blue in the fresh test profile. Never type
    # into the page body while Firefox is still switching content processes.
    deadline = time.monotonic() + 55
    while time.monotonic() < deadline:
        pump()
        frame = client_pixels(*vm.screenshot())
        edge = frame[800*32*3:800*48*3]
        if sum(b > 205 and b-r > 48 and g-r > 15
               for r, g, b in zip(edge[::3], edge[1::3], edge[2::3])) > 150:
            break
        time.sleep(.5)
    else:
        save_frame(vm, "native-unfocused-" + label)
        raise AssertionError("Firefox address bar did not receive focus")
    time.sleep(1)
    if not retry:
        key(vm, "a", "ctrl")
        time.sleep(.5)
    type_text(vm, scheme)
    key(vm, "semicolon", "shift")
    time.sleep(.2)
    type_text(vm, path)
    # Firefox scrolls its selected location horizontally. Wait for the text
    # to be painted instead of assuming that a fixed sleep is enough.
    deadline = time.monotonic() + 65
    while time.monotonic() < deadline:
        time.sleep(.8)
        pump()
        client = client_pixels(*vm.screenshot())
        ink = sum(x < 120 for y in range(44, 64)
                  for x in client[(800*y+222)*3:(800*y+580)*3:3])
        if ink > 160:
            break
    else:
        save_frame(vm, "native-unpainted-" + label)
        # A startup notification can steal focus after the chrome appears.
        # No Enter was sent. Re-focus and select the whole address once,
        # without navigating to a partially typed location.
        if retry:
            return enter_location(vm, scheme, path, label, retry=False)
        raise AssertionError("Firefox did not paint the entered location")
    time.sleep(1)
    print("Firefox location input", label, "painted text pixels", ink)
    save_frame(vm, "native-firefox-address" if label == "local" else "native-address-" + label)
    vm.qmp("send-key", keys=[{"type": "qcode", "data": "ret"}], **{"hold-time": 80})
    time.sleep(.15)


def archive_links(frame):
    """The release table contains multiple rows of blue links, unlike
    Example Domain. Ignore the chrome, spinner and bottom status line."""
    rows = 0
    for y in range(150, 550, 20):
        band = frame[y*800*3:(y+20)*800*3]
        if sum(b > 170 and b-r > 70 and b-g > 45
               for r, g, b in zip(band[::3], band[1::3], band[2::3])) >= 60:
            rows += 1
            if rows >= 3:
                return True
    return False


def check_navigation(vm):
    """Reuse the same tab for a second, independent HTTPS origin and Back."""
    def transition(marker, name, reference, timeout):
        start = time.monotonic()
        tail = bytearray()
        titled = False
        painted = False
        try:
            while time.monotonic() - start < timeout:
                if select.select([vm.process.stdout], [], [], .4)[0]:
                    data = os.read(vm.process.stdout.fileno(), 8192)
                    if not data:
                        break
                    tail.extend(data)
                    del tail[:-96000]
                if any(m in tail for m in (b"native exit", b"User fault", b"Halted.")):
                    break
                titled |= marker in tail
                if not titled:
                    continue
                # Firefox can keep painting the previous document under the
                # new title. Even a late font/layout change in the old page
                # can exceed the pixel delta. Check two consecutive paints
                # and return the actual validated sample as the reference.
                frame = client_pixels(*vm.screenshot())
                pixels = frame[800*150*3:800*500*3:15]
                links = archive_links(frame)
                body = links if name == "firefox-second" else not links and example_body(frame)
                ready = (body and sum(x < 100 for x in pixels) > 120 and
                         sum(abs(x-y) > 30 for x, y in zip(pixels, reference)) > 2500)
                if ready and painted:
                    print(name, "page transition after", round(time.monotonic()-start, 1), "seconds")
                    return pixels
                painted = ready
                time.sleep(.5)
            print("Cross-site change, expected title observed:", titled)
            errors = [line[:220] for line in tail.splitlines() if
                      any(t in line.lower() for t in (b"abort", b"fault", b"crash",
                          b"exhaust", b"fatal", b"assert", b"allocation failed",
                          b"out of memory", b"channel error", b"segmentation"))]
            print("Navigation failure context", errors[-20:])
            print("Last navigation messages", tail[-2500:].decode(errors="replace"))
            scheduler_snapshot(vm)
            raise AssertionError("Browser did not finish " + name)
        finally:
            save_frame(vm, "native-" + name)

    initial = client_pixels(*vm.screenshot())[800*150*3:800*500*3:15]
    enter_location(vm, "https", "//www.kernel.org/", "second")
    second = transition(b"Wayland saw the Kernel Archives title", "firefox-second", initial, 310)
    key(vm, "left", "alt")
    transition(b"Wayland saw the Example Domain title", "firefox-back", second, 190)
    print("Firefox cross-site navigation and history OK")
    (MACHINE.parent / "firefox.history-ok").touch()


def check_firefox_page(vm, direct, online=False):
    """Distinguish a URL passed on launch from navigation by keyboard."""
    import threading
    name = "firefox-url" if direct else "firefox-input"
    # QEMU writes to a bounded serial pipe. After first frame continue to
    # consume the guest's Wayland diagnostics even while sending keys.
    done = threading.Event()
    tail = bytearray()

    def drain():
        while not done.is_set():
            if select.select([vm.process.stdout], [], [], .1)[0]:
                data = os.read(vm.process.stdout.fileno(), 8192)
                if not data:
                    return
                tail.extend(data)
                del tail[:-256000]

    worker = threading.Thread(target=drain, daemon=True)
    worker.start()
    try:
        if not direct:
            # The first surface may still be a splash. Wait for chrome
            # (text and icons in the top rows), then let GTK focus the tab.
            ready = time.monotonic() + 100
            while time.monotonic() < ready:
                w, h, frame = vm.screenshot()
                strip = client_pixels(w, h, frame)[:800 * 80 * 3]
                if len(set(strip[i:i+3] for i in range(0, len(strip), 9))) >= 24:
                    print("Firefox toolbar visible")
                    break
                time.sleep(1)
            else:
                raise AssertionError("Firefox did not draw the tab bar")
            # The toolbar is painted before the content processes finish
            # starting on TCG. Allow startup notifications to take focus.
            ready_at = time.monotonic() + 30
            if online:
                from internet import desktop_lease
                desktop_lease(vm, tail)
            time.sleep(max(.5, ready_at - time.monotonic()))
            if not online:
                save_frame(vm, "native-firefox-before")
            enter_location(vm, "https" if online else "file",
                           "//example.com/" if online else "///usr/share/usherb/check.html",
                           "first" if online else "local")
            if online:
                done.set()
                worker.join()
                check_website(vm, tail, False)
                return check_navigation(vm)
        deadline = time.monotonic() + (210 if direct else 330)
        while time.monotonic() < deadline:
            time.sleep(.5)
            if any(mark in tail for mark in (b"Halted.", b"native exit")):
                break
            width, height, rgb = vm.screenshot()
            # The HTML document paints two large swatches. A blank window,
            # browser error page or the uShell wallpaper cannot pass.
            if not direct:
                rgb = client_pixels(width, height, rgb)
            if len(rgb) == 800 * 600 * 3 and all(
                    rgb.count(bytes.fromhex(color) * 32) > 300
                    for color in ("1bba98", "aa3d6c")):
                if not direct:
                    (MACHINE.parent / "firefox.frame-ok").touch()
                print("Firefox rendered both CSS colours", "via URL" if direct else "via Ctrl+L")
                (MACHINE.parent / ("firefox.url-ok" if direct else "firefox.input-ok")).touch()
                return
        raise AssertionError("Firefox did not render the test document")
    finally:
        done.set()
        worker.join(timeout=2)
        if not online:
            save_frame(vm, "native-" + name)
        lines = tail.decode(errors="replace").splitlines()
        if os.environ.get("WAYLAND_TEST_TRACE"):
            keys = [msg for msg in lines if "wl_keyboard@" in msg and ".key(" in msg]
            print("Keyboard events delivered", len(keys), "last four", keys[-4:])
            events = [msg for msg in lines if any(x in msg for x in
                      ("wl_surface@", "wl_callback@", "wl_buffer@"))]
            print("Post-frame attaches:", sum(".attach(" in msg for msg in events))
            first_key = next((i for i, msg in enumerate(lines) if
                              "wl_keyboard@" in msg and ".key(" in msg and ", 38, 1)" in msg), None)
            if first_key is not None:
                from collections import Counter
                print("Buffer attaches per surface after first Ctrl+L",
                      Counter(msg.split("wl_surface@", 1)[1].split(".", 1)[0]
                              for msg in lines[first_key:] if "wl_surface@" in msg and ".attach(" in msg))
            last = max((i for i, msg in enumerate(lines) if "wl_keyboard@" in msg and
                        ".key(" in msg and ", 28, 1)" in msg), default=None)
            if last is not None:
                after = lines[last:]
                print("After Enter", {event: sum(event in msg for msg in after)
                                      for event in (".attach(", ".done(", ".enter(", ".leave(")})
            for line in events[:10] + events[-10:]:
                print(line[:200])
        for line in [line for line in lines if any(word in line.lower() for word in
                     ("error", "warning", "assert", "fault", "failed", "halting",
                      "childprocesslifecycle", "forkservice", "sandbox", "i/process",
                      "d/process", "native exit", "halted.", "rip="))][-70:]:
            print(line[:380])
        print("Guest after first frame", tail[-1400:].decode(errors="replace"))
        if not online and not (MACHINE.parent / ("firefox.url-ok" if direct else "firefox.input-ok")).exists():
            scheduler_snapshot(vm)


def application(name, direct=False, online=False):
    registered = name == "firefox" and online and not direct
    with session(nat=online, as_user=registered) as vm:
        run = vm.run
        if registered:
            from functools import partial
            from internet import user_command
            run = partial(user_command, vm)
            run("id -u", "1000")
        print("Opening", name, "via URL" if direct else "from YDE", flush=True)
        if name != "firefox":
            from kde import prepare, exercise
            prepare(vm, name)
        else:
            if online:
                run("export USHERB_WEB_TEST=1")
                run("cat /etc/resolv.conf")
            elif direct:
                run("cat /usr/share/usherb/check.html > /home/desktop/colour.html && echo seeded",
                       "seeded")
            # Mozilla testing/profiles/common/user.js and Firefox 162's
            # remote/shared/RecommendedPreferences.sys.mjs (422-430).
            # Only on temporary test snapshots. No consent state is set.
            # Do not change sandbox prefs or the distributed user profile.
            home = "/home/guest/" if registered else "/home/desktop/"
            profile = home + ("test-profile" if direct else ".mozilla-usherb")
            run(f"mkdir {profile} && echo created", "created")
            # Keep the offline keyboard probe independent of Mozilla's
            # first-run background HTTPS tab. Only touch this disposable
            # profile. Hosted navigation and the shipped defaults are unchanged.
            local_prefs = ('"datareporting.policy.firstRunURL", ""',) if not online and not direct else ()
            for pref in (*local_prefs,
                         '"browser.preonboarding.enabled", false',
                         '"datareporting.healthreport.uploadEnabled", false',
                         '"telemetry.fog.test.localhost_port", -1',
                         '"termsofuse.bypassNotification", true',
                         '"startup.homepage_welcome_url", "about:blank"',
                         '"startup.homepage_welcome_url.additional", ""',
                         '"browser.startup.page", 0'):
                run(f"echo 'user_pref({pref});' >> {profile}/user.js && echo configured",
                       "configured")
            if os.environ.get("WAYLAND_TEST_TRACE"):
                run("export MOZ_LOG=sync,ChildProcessLifecycle:5,ForkService:5,Process:5,SharedMemory:2")
                run("export MOZ_SANDBOX_LOGGING=1")
                if not direct and not online:
                    run("export WAYLAND_DEBUG=server")
        if direct:
            launched = time.monotonic()
            target = b"https://example.com/" if online else b"file:///home/desktop/colour.html"
            vm.process.stdin.write(b"firefox --no-remote --profile /home/desktop/test-profile "
                                   + target + b"\n")
            vm.process.stdin.flush()
        else:
            vm.process.stdin.write(b"USHERB_QPA_TRACE=1 ushell2 1280x720\n")
            vm.process.stdin.flush()
            vm.expect(READY, timeout=40)
            time.sleep(.8)
            desktop = vm.screenshot()[2]
            key(vm, "f3")
            for _ in range(("dolphin", "kate", "konsole", "firefox").index(name)):
                key(vm, "down")
            launched = time.monotonic()
            key(vm, "ret")
        log = bytearray()
        end = time.monotonic() + (120 if name == "firefox" else 80)
        while time.monotonic() < end:
            if select.select([vm.process.stdout], [], [], .25)[0]:
                data = os.read(vm.process.stdout.fileno(), 4096)
                if not data:
                    raise RuntimeError("VM exited")
                log.extend(data)
                if len(log) > 160000:
                    raise RuntimeError("Too many application diagnostics")
                # The guest writes one byte at a time. Drain the diagnostic
                # line before taking a screenshot or interrupting the VM.
                if any(marker in log and b"\n" in log[log.index(marker):]
                       for marker in (b"first frame", b"User fault", b"native exit", b"Halted.")):
                    break
        if b"CPU fault" in log:
            import re
            where = re.search(rb"rip=(0x[0-9a-fA-F]+)", log)
            if where:
                subprocess.run(["addr2line", "-f", "-i", "-e", ROOT / "build/kernel.elf",
                                where.group(1).decode()], check=False)
        if b"User fault" in log:
            import re
            match = re.search(rb"User fault [^\n]*? pid=(0x[0-9a-fA-F]+)", log)
            if match:
                vm.fault_pid = int(match.group(1), 16)
        for line in log[:-5200].decode(errors="replace").splitlines():
            if any(k in line.lower() for k in ("childprocesslifecycle", "forkservice",
                    "sandbox", "i/process", "d/process", "failed", "error", "warning")):
                print(line[:380])
        print(log[-5200:].decode(errors="replace"), flush=True)
        if b"first frame" not in log:
            scheduler_snapshot(vm)
        else:
            print(name, "cold launch to first frame, seconds", round(time.monotonic()-launched, 2))
        time.sleep(2)
        w, h, frame = vm.screenshot()
        if not online:
            save_frame(vm, "native-" + ("firefox-cli" if direct else name))
        client = frame if direct else client_pixels(w, h, frame)
        if not direct:
            # Both margins must still show the desktop, even for opaque clients.
            for x in (100, 1160):
                same = sum(frame[i:i+3] == desktop[i:i+3]
                           for i in ((y*w+x)*3 for y in range(120, 600)))
                if same < 450:
                    raise AssertionError(f"{name} covered desktop margin {x} ({same})")
        colors = len(set(client[i:i+3] for i in range(0, len(client), 45)))
        print(name, "frame size", w, h, "sample colors", colors)
        marker = b"Usherb Wayland: first frame" if name == "firefox" else b"Usherb QPA: first frame"
        if marker not in log or (direct and (w, h) != (800, 600)) or (colors < 8 and name != "firefox"):
            raise AssertionError(name + " failed to present its own window")
        if not direct and not online and colors >= 8:
            (MACHINE.parent / (name + ".frame-ok")).touch()
        if name != "firefox":
            exercise(vm, name, frame)
        elif online and direct:
            check_website(vm, log, True)
        else:
            check_firefox_page(vm, direct, online)
            key(vm, "f4", "alt")


def versions():
    failed = []
    try:
        with session() as vm:
            vm.run("pacman -Q", timeout=30)
            vm.run("pacman -S kate dolphin konsole firefox", "Already installed: firefox")
            vm.run("ptytest", "PTY guest ABI passed", timeout=30)
    except (TimeoutError, RuntimeError, AssertionError) as error:
        print(repr(error), flush=True)
        failed.append("ptytest")
    for name in ("kate", "dolphin", "konsole", "firefox"):
        print("Checking native", name, flush=True)
        try:
            with session() as vm:
                vm.process.stdin.write((name + " --version; echo rc=$?\n").encode())
                vm.process.stdin.flush()
                output = vm.expect(PROMPT, timeout=90)
                if "rc=0" not in output.splitlines() or name not in output.lower().split("\n",1)[1]:
                    failed.append(name)
                else:
                    (MACHINE.parent / (name + ".version-ok")).touch()
        except (TimeoutError, RuntimeError) as error:
            print(repr(error), flush=True)
            failed.append(name)
    if failed:
        raise AssertionError("Guest executable tests failed: " + ", ".join(failed))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        if sys.argv[1:] == ["prepare-seed"]:
            prepare_seed()
        elif sys.argv[1:] == ["accounts"]:
            import accounts
            accounts.test(session, MACHINE)
            (MACHINE.parent / "accounts-ok").touch()
        elif sys.argv[1:] == ["lowvm"]:
            with session() as vm:
                vm.run("desktopuser /usr/bin/lowvm", "guest lowvm OK", timeout=70)
                vm.run("desktopuser /usr/bin/traps", "guest traps OK", timeout=70)
                (MACHINE.parent / "lowvm-ok").touch()
                vm.run("desktopuser /usr/bin/devshm", "guest devshm OK", timeout=70)
                (MACHINE.parent / "devshm-ok").touch()
        elif sys.argv[1:] == ["valve-wine"]:
            with session() as vm:
                out = vm.run("desktopuser /usr/bin/wineservertest",
                             "Valve Wine server OK (UID 1000, socket, exit)", timeout=75)
                if "Wine 11.0" not in out or "Valve Wine protocol " not in out:
                    raise AssertionError("Missing version or protocol report from the Valve Wine server")
                if "Valve Wine event create/set/reset/close OK" not in out:
                    raise AssertionError("Missing server event round trip")
                vm.run("desktopuser /usr/lib/wine/x86_64-unix/wine --version", "wine-11.0", timeout=60)
                vm.run("desktopuser /usr/bin/desktopbus -- /usr/bin/proton-check --wine",
                       "Valve Proton Session.run_proc loaded wine-11.0 OK", timeout=100)
                (MACHINE.parent / "valve-wine-ok").touch()
        elif sys.argv[1:] == ["wine-pe"]:
            with session() as vm:
                out = vm.run("desktopuser /usr/bin/winepetest --trace; echo pe-rc=$?",
                             "Valve Wine PE console OK", timeout=120)
                if "pe-rc=0" not in out.splitlines():
                    raise AssertionError("Wine did not finish PE console teardown")
                (MACHINE.parent / "valve-pe-ok").touch()
        elif sys.argv[1:] in (["wine-preloader"], ["wine-prefix"], ["wine-helper"], ["wine-beacon"]):
            mode = sys.argv[1].removeprefix("wine-")
            marker = ("Valve Wine preloader PE64 OK" if mode == "preloader" else
                      "Valve Proton Session.run steam.exe PE64 child OK" if mode == "helper" else
                      "Valve Proton Session.run Beacon Run five moves exit 74 OK" if mode == "beacon" else
                      "Valve Wine minimal wineboot prefix OK")
            with session() as vm:
                out = vm.run(f"desktopuser --steam /usr/bin/wineboottest --{mode}; echo boot-rc=$?",
                             marker, timeout=360)
                if "boot-rc=0" not in out.splitlines():
                    raise AssertionError("Windows bootstrap did not finish")
        elif sys.argv[1:] == ["wine-steamrt"]:
            import steam_runtime
            disk = steam_runtime.prepare_disk()
            with session(disk) as vm:
                out = vm.run("desktopuser --steam /usr/bin/steamrt-pe64test; echo SRT-PE-RC=$?",
                             "SRT-PE-RC=0", timeout=430)
                for marker in ("SteamRT PE64 descriptor installation OK",
                               "SteamRT PE64 pressure-vessel pivot OK",
                               "SteamRT PE64 compatibilitytools.d and toolmanifest OK",
                               "SteamRT PE64 instance launch service selected",
                               "SteamRT PE64 waitforexitandrun Unicode argv exit 78 OK",
                               "D-Bus session stopped"):
                    if marker not in out.splitlines():
                        raise AssertionError(f"Missing Valve container result {marker}")
        elif sys.argv[1:] in (["wine-folder"], ["wine-play"], ["wine-session-folder"],
                              ["wine-session-play"], ["wine-runtime-folder"], ["wine-runtime-single"]):
            from xdesktop import run_folder, run_play, run_single
            mode = sys.argv[1]
            with session(as_user=True) as vm:
                method = ("runtime" if mode.startswith("wine-runtime-") else
                          "session" if mode.startswith("wine-session-") else "runinprefix")
                # AppID 0 keeps the built-in helper and the only optional
                # graphics pipes. External games use the installed runtime.
                game = not mode.endswith("-play")
                vm.process.stdin.write(
                    b"if test -s /usr/lib/usherb/wineboot/session-play.sha256; then "
                    b"echo path=session; " +
                    (b"elif test -s /usr/lib/usherb/steam-pe64/runtime.sha256 && "
                     b"test -s /usr/lib/usherb/steam-pe64/runtime/manifest.sha256; then "
                     b"echo path=runtime; " if game else b"") +
                    b"else echo path=runinprefix; fi\n")
                vm.process.stdin.flush()
                if "path=" + method not in vm.expect(b"tester@usherb:~$ ", timeout=60).splitlines():
                    raise AssertionError("Unexpected Proton launcher selection")
                probe = run_folder if mode.endswith("-folder") else run_single if mode.endswith("-single") else run_play
                probe(vm)
            (MACHINE.parent / (mode + "-ok")).touch()
            print("Wine visual input and exit verified", mode, method)
        elif sys.argv[1:] == ["wine-approval"]:
            with session(as_user=True) as vm:
                vm.process.stdin.write(b"desktopuser --play-test; echo approval-rc=$?\n")
                vm.process.stdin.flush()
                out = vm.expect(b"tester@usherb:~$ ", timeout=190).splitlines()
                if not {"Steam volatile IPC reset after exit and SIGKILL, Home preserved OK",
                        "Approved payload survives sender exit, Steam restarts after last close OK",
                        "Game IPC reset, live profile and retained rights OK",
                        "Approved runtime transfer, one-way pipe, offline AppID check OK",
                        "AppID network consent, loopback and offline child TCP UDP OK",
                        "Distinct AppID Home and temporary storage OK",
                        "Play approval, transfer, sender exit and revoke OK", "approval-rc=0"}.issubset(out):
                    raise AssertionError("Play approval check failed")
                (MACHINE.parent / "wine-approval-ok").touch()
        elif sys.argv[1:] == ["wine-desktop"]:
            from xdesktop import run_beacon
            with session(as_user=True) as vm:
                run_beacon(vm)
            (MACHINE.parent / "wine-desktop-ok").touch()
        elif sys.argv[1:] in (["wine-memory"], ["wine-window"], ["wine-wgl"], ["wine-d3d9"]):
            mode = sys.argv[1].removeprefix("wine-")
            driver = mode.upper() if mode in ("d3d9", "wgl") else "GDI"
            target = "memory" if mode == "memory" else "X11 window"
            marker = f"Valve Wine {driver} {target} OK"
            with session() as vm:
                out = vm.run(f"desktopuser --steam /usr/bin/winegditest --{mode}; echo gdi-rc=$?",
                             marker, timeout=390)
                if "gdi-rc=0" not in out.splitlines():
                    raise AssertionError("Windows GDI process did not finish cleanly")
        elif sys.argv[1:] == ["wine-game"]:
            with session() as vm:
                out = vm.run("desktopuser /usr/bin/winepetest --game-test; echo game-rc=$?",
                             "Valve Wine PE game OK", timeout=140)
                if "game-rc=0" not in out.splitlines():
                    raise AssertionError("Wine did not finish PE game teardown")
            with session() as vm:
                out = vm.run("desktopuser --steam /usr/bin/proton-check --steam; echo compat-rc=$?",
                             "Usherb Steam tool PE64 OK", timeout=210)
                for marker in ("Steam folder snapshot, preserved save and cleanup OK",
                               "Wine MSVCRT Unicode argv OK", "BEACON RUN WIN 3/3", "compat-rc=0"):
                    if marker not in out.splitlines():
                        raise AssertionError(f"Missing compatibility tool result {marker}")
            for option, marker in (("--play", "valve-game-ok"), ("--proton", "proton-game-ok")):
                with session(as_user=True) as vm:
                    cmd = f"/usr/bin/winepetest {option}; echo play-rc=$?\n"
                    vm.process.stdin.write(cmd.encode())
                    vm.process.stdin.flush()
                    for turn, key in enumerate("LSRRS", 1):
                        frame = vm.expect(b"Move > ", timeout=100)
                        if f"Gate {turn}/5" not in frame:
                            raise AssertionError(f"Missing PE game turn {turn} via {option}")
                        vm.process.stdin.write((key + "\n").encode())
                        vm.process.stdin.flush()
                    result = vm.expect(b"tester@usherb:~$ ", timeout=90).splitlines()
                    if "BEACON RUN WIN 3/3" not in result or "play-rc=0" not in result:
                        raise AssertionError(f"Windows game did not complete via {option}")
                    if option == "--proton" and not any(
                            "Valve Proton 11 Session.run_proc Beacon Run exit 74" in line for line in result):
                        raise AssertionError("Missing completion from the Proton session")
                    (MACHINE.parent / marker).touch()
        elif sys.argv[1:] == ["hardlinks"]:
            disk = Path.cwd() / "data.raw"
            subprocess.run([sys.executable, ROOT / "host/home_disk.py", disk], check=True)
            for phase in ("stage", "verify"):
                with session(disk) as vm:
                    vm.run("desktopuser /usr/bin/guest_hardlinks " + phase,
                           "guest hardlinks " + phase + " OK", timeout=90)
            (MACHINE.parent / "hardlinks-ok").touch()
        elif sys.argv[1:] == ["mountns"]:
            with session() as vm:
                inventory = vm.run("desktopuser /usr/bin/lspci -Dn; echo pci-rc=$?", "pci-rc=0")
                if not any("0300: 15ad:0405" in line for line in inventory.splitlines()):
                    raise AssertionError("lspci did not identify the VMware SVGA II adapter")
                print("Guest lspci identified VMware SVGA II from sysfs")
                vm.run("desktopuser /usr/bin/mountns --tcp-owners",
                       "lsof identified both TCP owners and respected dumpability OK", timeout=40)
                vm.run("desktopuser /usr/bin/grep -x 0 /sys/devices/system/cpu/online", "0")
                vm.run("if (echo 1 > /sys/devices/system/cpu/online) 2>/dev/null; then echo rw; "
                       "else echo readonly; fi", "readonly")
                report = vm.run("desktopuser /usr/bin/mountns", "guest mountns OK", timeout=70)
                if "guest file mremap, closed descriptor, offset and sparse growth OK" not in report:
                    raise AssertionError("Guest shared file growth probe did not complete")
                if "guest private image overlay, sparse disk tail and short page OK" not in report:
                    raise AssertionError("Guest private image overlay check did not run")
                if "guest nested mount views, shared tmpfs and inherited restrictions OK" not in report:
                    raise AssertionError("Guest nested mount probe did not complete")
                (MACHINE.parent / "mountns-ok").touch()
        elif sys.argv[1:] == ["capture"]:
            with session() as vm:
                vm.run("desktopuser /usr/bin/guest_hardlinks capture",
                       "guest Valve capture provider OK", timeout=100)
        elif sys.argv[1:] == ["interp"]:
            with session() as vm:
                vm.run("desktopuser /usr/bin/guest_interp", "guest private PT_INTERP OK", timeout=140)
                (MACHINE.parent / "private-interp-ok").touch()
        elif sys.argv[1:] == ["bwrap"]:
            with session() as vm:
                vm.run("desktopuser /usr/bin/bwrap --ro-bind /usr /usr --ro-bind /lib /lib "
                       "--ro-bind /lib64 /lib64 --bind /proc /proc -- /usr/bin/true "
                       "&& echo BWRAP-TRUE-PASSED", "BWRAP-TRUE-PASSED", timeout=70)
                vm.run("desktopuser /usr/bin/bwrap --ro-bind /usr /usr --ro-bind /lib /lib "
                       "--ro-bind /lib64 /lib64 --bind /proc /proc "
                       "-- /usr/bin/test ! -e /proc/self/root/etc/passwd "
                       "&& echo BWRAP-HIDDEN-PASSED", "BWRAP-HIDDEN-PASSED", timeout=70)
                vm.run("desktopuser /usr/bin/bwrap --ro-bind /usr /usr --ro-bind /lib /lib "
                       "--ro-bind /lib64 /lib64 --proc /proc --dev-bind /dev /dev "
                       "--ro-bind /sys /sys --tmpfs /tmp --dir /run/pressure-vessel --symlink usr/bin /bin "
                       "-- /bin/test -d /run/pressure-vessel && echo BWRAP-BIND-PASSED",
                       "BWRAP-BIND-PASSED", timeout=70)
                vm.run("desktopuser /usr/bin/mountns --steam-tmp /usr/bin/bwrap",
                       "guest private X11 socket bind OK", timeout=95)
                (MACHINE.parent / "bwrap-ok").touch()
        elif sys.argv[1:] in (["srt-current"], ["srt-bridge"]):
            # Exercise each pinned steam-runtime-tools helper with its
            # test_bwrap_executable() arguments on a disposable disk.
            with session() as vm:
                dirs = "/bin /lib /lib32 /lib64 /sbin".split()
                args = " ".join("--ro-bind-try " + x + " " + x for x in dirs)
                vm.run("desktopuser /opt/audit/" + sys.argv[1] + " --ro-bind /etc /etc " + args +
                       " --ro-bind /usr /usr --ro-bind-try /gnu/store /gnu/store"
                       " --ro-bind-try /nix/store /nix/store --bind /proc /proc"
                       " --dev-bind /dev /dev true && echo VALVE-BWRAP-PASSED",
                       "VALVE-BWRAP-PASSED", timeout=80)
                vm.run("desktopuser /opt/audit/" + sys.argv[1] + " " + args +
                       " --ro-bind /usr /usr --bind /proc /proc "
                       "--bind /home /home --bind /home/guest /home/guest "
                       "-- /usr/bin/test -d /home/guest && echo VALVE-HOME-PASSED",
                       "VALVE-HOME-PASSED", timeout=80)
                vm.run("desktopuser /usr/bin/mountns --steam-tmp /opt/audit/" + sys.argv[1],
                       "guest private Steam tmp OK", timeout=80)
                helper = "/opt/audit/adverb-" + sys.argv[1].removeprefix("srt-")
                vm.run("desktopuser " + helper + " -- /usr/bin/test -d /proc/self "
                       "&& echo PV-ADVERB-OK", "PV-ADVERB-OK", timeout=90)
                runtime = " /opt/audit/" + sys.argv[1] + " " + helper
                vm.run("desktopuser /usr/bin/mountns --pv-cache" + runtime,
                       "guest pv-adverb linker cache OK", timeout=160)
                result = vm.run("desktopuser /usr/bin/mountns --pv-supervise" + runtime +
                                "; echo PV-CHILD=$?", "PV-CHILD=42", timeout=90)
                import re
                background = re.findall(r"^guest pv-adverb background pid ([0-9]+)$", result, re.M)
                if len(background) != 1:
                    raise AssertionError("Expected one pv-adverb descendant")
                vm.run("/usr/bin/test ! -d /proc/" + background[0] + " && echo PV-REAPED",
                       "PV-REAPED", timeout=20)
                vm.run("desktopuser /opt/audit/" + sys.argv[1] + " " + args +
                       " --ro-bind /usr /usr --proc /proc --dev-bind /dev /dev --ro-bind /sys /sys"
                       " /usr/bin/grep -x 0 /sys/devices/system/cpu/online", "0", timeout=80)
        elif sys.argv[1:] == ["namespaces"]:
            with session() as vm:
                security = vm.run("desktopuser --profile-test", "Steam profile isolation OK", timeout=90)
                if "Private bootstrap retry and no replacement OK" not in security.splitlines():
                    raise AssertionError("Steam bootstrap recovery was not exercised")
                vm.run("desktopuser /usr/bin/ptytest", "PTY guest ABI passed", timeout=40)
                vm.run("desktopuser /usr/bin/kptytest --no-utmp", "kptytest OK", timeout=75)
                probe = vm.run("desktopuser /usr/bin/filter64", "guest seccomp 64 fork exec args TSYNC SIGSYS OK", timeout=60)
                if "guest seccomp Linux libseccomp and SIGSYS context OK" not in probe.splitlines():
                    raise AssertionError("Missing signal and libseccomp checks")
                vm.run("desktopuser --lib32 /usr/bin/filter32", "guest seccomp 32 fork exec args TSYNC SIGSYS OK", timeout=60)
                (MACHINE.parent / "filters-ok").touch()
                vm.run("desktopuser /usr/bin/userns64", "guest userns 64 OK", timeout=70)
                vm.run("desktopuser --lib32 /usr/bin/userns32", "guest userns 32 OK", timeout=70)
                vm.run("desktopuser /usr/bin/unshare --user --map-root-user /usr/bin/userns64 --mapped",
                       "guest userns mapped OK", timeout=40)
                (MACHINE.parent / "userns-ok").touch()
        elif sys.argv[1:] == ["bus"]:
            with session() as vm:
                out = vm.run("desktopuser /usr/bin/desktopbus --check",
                             "D-Bus session OK (UID 1000, ListNames)", timeout=50)
                if "D-Bus session stopped" not in out.splitlines():
                    raise AssertionError("D-Bus did not shut down")
                (MACHINE.parent / "dbus-ok").touch()
                vm.run("desktopuser /usr/bin/desktopbus -- /usr/bin/proton-check",
                       "Valve Proton 11 launcher, prefix lock and Wine environment OK", timeout=100)
                (MACHINE.parent / "proton-launcher-ok").touch()
                vm.run("desktopuser /usr/bin/inotifytest", "inotify OK", timeout=60)
                vm.run("desktopuser --lib32 /usr/bin/inotify32", "inotify OK", timeout=60)
                (MACHINE.parent / "inotify-ok").touch()
        elif sys.argv[1:] == ["home-integrity"]:
            home_integrity()
        elif sys.argv[1:] == ["resources"]:
            resources()
            (MACHINE.parent / "native-ram-ok").touch()
        elif sys.argv[1:] == ["multilib"]:
            multilib()
        elif sys.argv[1:] == ["windows"]:
            from windows import run_windows
            with session() as vm:
                try:
                    run_windows(vm)
                except (AssertionError, TimeoutError):
                    scheduler_snapshot(vm)
                    raise
            (MACHINE.parent / "windows-ok").touch()
        elif sys.argv[1:] == ["window-exit"]:
            from window_exit import run_window_exit
            with session() as vm:
                try:
                    run_window_exit(vm)
                except (AssertionError, TimeoutError, RuntimeError):
                    save_frame(vm, "native-exit-failed")
                    raise
            (MACHINE.parent / "window-exit-ok").touch()
        elif sys.argv[1:] == ["qt-window"]:
            from qtwindows import run_qt_windows
            with session() as vm:
                try:
                    run_qt_windows(vm)
                except (AssertionError, TimeoutError, RuntimeError):
                    save_frame(vm, "native-qt-failed")
                    raise
            with session(video="std", vmport=True) as vm:
                try:
                    run_qt_windows(vm, absolute=True)
                except (AssertionError, TimeoutError, RuntimeError):
                    save_frame(vm, "native-qt-qhd-failed")
                    raise
            (MACHINE.parent / "qt-window-ok").touch()
        elif sys.argv[1:] == ["network"]:
            from internet import test_network
            test_network(session, MACHINE.parent)
        elif sys.argv[1:] == ["firefox-web"]:
            application("firefox", direct=True, online=True)
        elif sys.argv[1:] == ["firefox-browse"]:
            application("firefox", online=True)
        elif sys.argv[1:] == ["firefox-url"]:
            application("firefox", direct=True)
        elif sys.argv[1:] in (["xinput"], ["xinput-small"]):
            from xdesktop import run_input
            size = (800, 600) if sys.argv[1] == "xinput-small" else (1280, 720)
            with session() as vm:
                run_input(vm, *size)
            if sys.argv[1] == "xinput":
                # QEMU's emulated SVGA II width is capped below QHD.
                # Exercise the actual VMware pointer protocol on std VGA.
                with session(video="std", vmport=True, as_user=True) as vm:
                    run_input(vm, 2560, 1440, absolute=True)
        elif sys.argv[1:] == ["xwindow"]:
            from xdesktop import run_xclock, run_shift_lane
            with session() as vm:
                run_xclock(vm)
            (MACHINE.parent / "xwindow-ok").touch()
            with session(as_user=True) as vm:
                run_shift_lane(vm)
            (MACHINE.parent / "shift-lane-ok").touch()
        elif sys.argv[1:] == ["glinfo"]:
            with session() as vm:
                out = vm.run("xsession --glinfo; echo glx-rc=$?", "glx-rc=0", timeout=175)
                if "OpenGL renderer string:" not in out:
                    raise AssertionError("GLX could not create an OpenGL context")
                (MACHINE.parent / "glx-ok").touch()
            vulkan()
        elif sys.argv[1:] == ["vulkan"]:
            vulkan()
        elif sys.argv[1:] == ["x11"]:
            with session() as vm:
                try:
                    out = vm.run("xsession; echo x11-rc=$?", "X11 server and pixel readback OK", timeout=120)
                except (AssertionError, RuntimeError, TimeoutError):
                    scheduler_snapshot(vm)
                    raise
                if "x11-rc=0" not in out.splitlines():
                    raise AssertionError("X11 server cleanup failed")
        elif sys.argv[1:] == ["steam-runtime"]:
            import steam_runtime
            steam_runtime.test(session, runtime_abi)
        elif sys.argv[1:] == ["steam-client"]:
            import steam_runtime
            steam_runtime.offline_client(session, runtime_abi, steam_issue, steam_disk_logs)
        elif sys.argv[1:] == ["steam-start"]:
            # Private, disposable Home. Never put proprietary files in the release.
            disk = Path.cwd() / "data.raw"
            subprocess.run([sys.executable, ROOT / "host/home_disk.py", disk], check=True)
            print("Steam observer KVM available:", os.access("/dev/kvm", os.R_OK | os.W_OK))
            print("Steam test accelerator policy:", os.getenv("USHERB_TEST_ACCEL", "auto"))
            failures = []
            baseline = {}
            cm = SteamCM()
            retry = False
            for phase in ("install", "offline restart", "online restart"):
                reconnect = phase == "online restart"
                if reconnect and not retry:
                    break
                print("Steam guest phase", phase, flush=True)
                started = 0
                result = [False, False, False]
                responses = None
                try:
                    # Match the published instructions: log in to the local
                    # test account before opening the desktop, even offline.
                    # QEMU's emulated SVGA II cannot display QHD. Keep the
                    # actual VMware pointer protocol on the high-res boot.
                    with session(disk, nat=phase != "offline restart",
                                 video="std" if reconnect else "vmware", vmport=reconnect,
                                 prefer_kvm=True, as_user=True) as vm:
                        started, result, responses = observe_steam(
                            vm, download=phase == "install", reuse=phase != "install",
                            reconnect=reconnect, observed=result)
                        if reconnect and result[2]:
                            # Exercise closing the live client after the last
                            # boot, not during installation or the update.
                            close_steam(vm)
                            play_after_steam(vm)
                except AssertionError as error:
                    print("Steam", phase, "assertion", error)
                    failures.append(error)
                # Also recheck the installed client online after a successful
                # first handoff. Login must survive a cold boot of Home.
                # Any failures remain in the final exception group.
                if phase == "install":
                    retry = result[0]
                steam_table(phase, result, responses)
                if phase != "offline restart" and not result[2]:
                    failures.append(AssertionError(f"Sign-in form not displayed on {phase}"))
                elif phase != "offline restart" and responses != 5:
                    failures.append(AssertionError(f"Missing field response on {phase}: {responses}/5"))
                home_summary(disk)
                current = steam_disk_logs(disk, cm)
                if not started and not any(count > baseline.get(name, 0)
                                           for name, count in current.items()):
                    failures.append(AssertionError(f"No new amd64 startup record on {phase}"))
                baseline = current
            # Keep all failures, but don't lose the independent game result
            # when a client with an installed Runtime has a shutdown fault.
            if retry:
                from xdesktop import run_shift_lane
                print("Checking Shift Lane on the actual updater's Home", flush=True)
                try:
                    with session(disk, as_user=True, prefer_kvm=True) as vm:
                        run_shift_lane(vm, runtime=True)
                except AssertionError as error:
                    failures.append(error)
                else:
                    if path := os.getenv("GITHUB_STEP_SUMMARY"):
                        with open(path, "a", encoding="utf-8") as output:
                            print("\nShift Lane ran offline in the installed SteamRT 3c through"
                                  " the desktop launcher. Steering, pause and exit passed."
                                  " No Steam library title or account was used.", file=output)
            if retry and result[2]:
                import steam_release
                try:
                    steam_release.check(session, disk, presented_steam_form, close_steam)
                except AssertionError as error:
                    print("Release kernel assertion", error)
                    failures.append(error)
            if failures:
                raise ExceptionGroup("Valve guest checks", failures)
            print("Steam offline executable reuse OK")
        elif sys.argv[1:] == ["steam-fetch"]:
            with session() as vm:
                audit = vm.run("steam-probe --verify; echo verify-rc=$?", "verify-rc=204", timeout=45)
                if ("Steam amd64 client is not installed." not in audit.splitlines() or
                        "Downloading " in audit or "Starting Valve " in audit):
                    raise AssertionError("Unexpected empty Steam preflight")
                out = vm.run("steam-probe --check; echo offline-rc=$?", "offline-rc=201", timeout=45)
                if "Network offline." not in out or "Valve package SHA256 OK" in out:
                    raise AssertionError("Steam offline diagnostic was not delivered")
            with session(nat=True) as vm:
                vm.run("steam-probe --check", "Steam sealed i386 ELF SHA256 OK", timeout=270)
            (MACHINE.parent / "steam-fetch-ok").touch()
        elif sys.argv[1:] == ["valve"]:
            check_valve_libraries()
        elif sys.argv[1:] == ["kpty"]:
            with session() as vm:
                from subsurface import run_subsurface
                run_subsurface(vm)
                vm.run("shmwindow", "shmwindow OK", timeout=60)
                vm.run("sigstack", "sigstack OK", timeout=40)
                vm.run("stackattrstest", "stackattrs OK", timeout=40)
                vm.run("threadscale", "threadscale OK", timeout=90)
                vm.run("sockscale", "sockscale OK", timeout=60)
                vm.run("kptytest --no-utmp", "kptytest OK", timeout=50)
                vm.run("kptytest", "kptytest OK", timeout=55)
        elif sys.argv[1:] == ["theme"]:
            from ushell2 import run_absolute, run_ushell2
            with session() as vm:
                run_ushell2(vm, svga=True)
            # Exercise QHD on the very same disks with a device that reports
            # enough horizontal pixels. QEMU SVGA II caps width at 2368.
            with session(video="std") as vm:
                run_ushell2(vm)
            with session(video="std", vmport=True) as vm:
                run_absolute(vm, [(2560, 1440), (1280, 720)])
            with session(video="vmware", vmport=True) as vm:
                run_absolute(vm, [(1920, 1080)])
            (MACHINE.parent / "mouse-ok").touch()
        elif sys.argv[1:] == ["counter"]:
            from qt6 import run_counter
            with session() as vm:
                run_counter(vm)
        elif len(sys.argv) > 1:
            application(sys.argv[1])
        else:
            versions()
