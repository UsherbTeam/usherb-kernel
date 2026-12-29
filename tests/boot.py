# SPDX-License-Identifier: GPL-2.0-only
"""Boot a disposable data disk twice under QEMU. No KVM or host mounts needed."""
from contextlib import contextmanager
import json
import os
import re
from pathlib import Path
import select
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
RELEASE = (ROOT / "VERSION").read_text(encoding="ascii").strip()
BANNER = f"Usherb Kernel {RELEASE} (x86_64)"
ISO = ROOT / "build/usherb.iso"
PROMPT = b"root@usherb:/# "


class Console:
    def __init__(self, process, monitor):
        self.process = process
        self.monitor = monitor
        self.resets = 0

    def greet(self):
        # A boot-time asynchronous device/reset event can win the race
        # with the monitor greeting on busy hosts. Accept events only,
        # never consume an unexpected command response as a greeting.
        for _ in range(32):
            reply = json.loads(self.monitor.readline())
            if isinstance(reply, dict):
                if isinstance(reply.get("QMP"), dict):
                    return
                if isinstance(reply.get("event"), str):
                    if reply["event"] == "RESET":
                        self.resets += 1
                    continue
            raise RuntimeError("Unexpected response before QEMU monitor greeting")
        raise RuntimeError("No QEMU monitor greeting after 32 events")

    def qmp(self, command, **arguments):
        msg = {"execute": command, "arguments": arguments}
        self.monitor.write(json.dumps(msg).encode() + b"\n")
        while True:
            response = json.loads(self.monitor.readline())
            if "event" in response:
                if response["event"] == "RESET":
                    self.resets += 1
                continue
            if "error" in response:
                raise RuntimeError(response)
            return response["return"]

    def expect(self, end=PROMPT, timeout=15, *, sensitive=False):
        data = bytearray()
        deadline = time.monotonic() + timeout
        stream = self.process.stdout
        while not data.endswith(end):
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([stream], [], [], remaining)[0]:
                if sensitive:
                    raise TimeoutError(f"waiting for {end!r} during hidden input")
                raise TimeoutError(f"waiting for {end!r}, received {data[-1024:]!r}")
            chunk = os.read(stream.fileno(), 4096)
            if not chunk:
                if sensitive:
                    raise RuntimeError("VM terminated during hidden input")
                raise RuntimeError(f"VM terminated: {data[-1024:]!r}")
            data.extend(chunk)
        output = data.decode("ascii", "replace").replace("\r", "")
        if not sensitive:
            print(output, end="", flush=True)
        return output

    def run(self, cmd, result="", cwd="/", timeout=15):
        self.process.stdin.write(cmd.encode("ascii") + b"\n")
        self.process.stdin.flush()
        output = self.expect(f"root@usherb:{cwd}# ".encode(), timeout=timeout)
        # Check complete output lines, so echoed input cannot pass as a result.
        if "recovery console" in output or "CPU fault vector=" in output:
            raise AssertionError("Bash left user mode unexpectedly")
        if "Function not implemented" in output or "pgrp pipe" in output:
            raise AssertionError(f"unhandled shell operation: {output!r}")
        if result and result not in output.splitlines()[1:-1]:
            raise AssertionError(f"{cmd!r}: missing line {result!r} in {output!r}")
        return output

    def calculator(self, left, right, op, expected):
        self.process.stdin.write(b"calc\n")
        self.process.stdin.flush()
        for prompt, answer in ((b"1 chifra: ", left), (b"2 chifra: ", right), (b"znak: ", op)):
            self.expect(prompt, timeout=35)
            self.process.stdin.write(f"{answer}\n".encode())
            self.process.stdin.flush()
        result = self.expect(timeout=35)
        if str(expected) not in result.splitlines()[1:-1]:
            raise AssertionError(f"Incorrect calculator output: {result!r}")

    def screenshot(self):
        target = Path("screen.ppm")
        self.qmp("screendump", filename=str(target))
        kind, dims, maxval, rgb = target.read_bytes().split(b"\n", 3)
        w, h = map(int, dims.split())
        if kind != b"P6" or maxval != b"255" or len(rgb) != w*h*3:
            raise AssertionError("Invalid QEMU screendump")
        return w, h, rgb

    def check_graphics(self):
        self.run("ls /dev", "fb0")
        self.run("clear")
        self.run("echo Text-mode", "Text-mode")
        width, height, text = self.screenshot()
        top = width * (height // 25) * 2 * 3
        if not any(text[:top]):
            raise AssertionError("No glyphs on initial VGA screen")
        self.run("fbtest info", "800x600 32bpp BGRX stride=3200")
        expected = [(5, 5, 16, 24, 36), (64, 96, 255, 255, 255),
                    (160, 96, 255, 255, 0), (256, 96, 0, 255, 255),
                    (352, 96, 0, 255, 0), (448, 96, 255, 0, 255),
                    (544, 96, 255, 0, 0), (640, 96, 0, 0, 255),
                    (736, 96, 0, 0, 0), (400, 350, 128, 128, 128),
                    (400, 390, 128, 0, 0), (400, 410, 0, 128, 0),
                    (400, 435, 0, 0, 128), (368, 520, 16, 16, 16),
                    (432, 520, 235, 235, 235)]
        first = None
        for cmd in ("fbtest", "fbtest write", "fbtest kernel"):
            self.process.stdin.write((cmd + "\n").encode())
            self.process.stdin.flush()
            self.expect(b"Framebuffer ready. Press Enter to return.\r\n", timeout=30)
            w, h, frame = self.screenshot()
            if (w, h) != (800, 600):
                raise AssertionError(f"{cmd}: unexpected display size {w}x{h}")
            for x, y, *color in expected:
                p = (y * w + x) * 3
                if list(frame[p:p+3]) != color:
                    raise AssertionError(f"{cmd} pixel {x},{y}: {frame[p:p+3]!r} expected {color}")
            if first is not None and frame != first:
                raise AssertionError(f"{cmd} differs from the reference mapping")
            if first is None:
                # A reference capture for developers using the release ZIP.
                try:
                    self.qmp("screendump", filename=str(ROOT / "build/fbtest.png"), format="png")
                except RuntimeError:  # Older QEMU builds only support PPM.
                    (ROOT / "build/fbtest.ppm").write_bytes(Path("screen.ppm").read_bytes())
            first = frame
            self.qmp("send-key", keys=[{"type": "qcode", "data": "ret"}],
                     **{"hold-time": 30})
            self.expect()
            self.run("clear")
            self.run("echo Text-mode", "Text-mode")
            w, h, screen = self.screenshot()
            if (w, h) != (width, height) or screen[:top] != text[:top]:
                raise AssertionError(f"{cmd}: VGA font or text mode not restored")
            print(f"\n{cmd}: 800x600 pixels, keyboard and text restoration passed")

    def check_workspace(self):
        """Drive a foreground fbdev + evdev client via the *virtual* PS/2 ports."""
        self.run("ls /dev/input", "event0")
        self.run("ls /dev/input", "event1")
        old_mode = self.screenshot()[:2]
        ready = b"wmtest ready. Esc in QEMU or Enter on serial to exit.\r\n"

        def launch():
            self.process.stdin.write(b"wmtest\n")
            self.process.stdin.flush()
            self.expect(ready, timeout=30)

        def key(code):
            self.qmp("send-key", keys=[{"type": "qcode", "data": code}],
                     **{"hold-time": 30})
            time.sleep(0.08)

        def button(down):
            event = {"type": "btn", "data": {"button": "left", "down": down}}
            self.qmp("input-send-event", events=[event])

        def motion(dx, dy):
            self.qmp("input-send-event", events=[
                {"type": "rel", "data": {"axis": "x", "value": dx}},
                {"type": "rel", "data": {"axis": "y", "value": dy}},
            ])

        def pixel(rgb, x, y):
            offset = 3 * (y*800 + x)
            return int.from_bytes(rgb[offset:offset+3], "big")

        def wait_for(message, condition):
            deadline = time.monotonic() + 6
            while time.monotonic() < deadline:
                w, h, frame = self.screenshot()
                if (w, h) == (800, 600) and condition(frame):
                    return frame
                time.sleep(0.05)
            raise AssertionError(f"wmtest did not show {message}")

        mint, amber, quiet, paper = 0x59e5bd, 0xffae72, 0x394b66, 0xe9f1fc
        launch()
        wait_for("initial focus", lambda f: pixel(f, 345, 266) == amber and
                 pixel(f, 90, 112) == quiet)
        try:
            self.qmp("screendump", filename=str(ROOT / "build/wmtest.png"), format="png")
        except RuntimeError:
            (ROOT / "build/wmtest.ppm").write_bytes(Path("screen.ppm").read_bytes())

        key("tab")
        wait_for("focus change", lambda f: pixel(f, 90, 112) == mint)
        # One physical key should produce two distinct, nonempty glyphs.
        def glyph(frame, x):
            return [sum(16 >> col for col in range(5)
                        if pixel(frame, x+col*3+1, 233+row*3) == paper)
                    for row in range(7)]
        key("a")
        wait_for("Russian letter Ef", lambda f:
                 glyph(f, 113) == [4, 14, 21, 21, 21, 14, 4])
        key("f2")
        wait_for("English layout", lambda f: pixel(f, 378, 172) == paper)
        key("a")
        wait_for("English letter A", lambda f:
                 glyph(f, 131) == [14, 17, 17, 31, 17, 17, 17])
        key("right")
        wait_for("keyboard move", lambda f: pixel(f, 90, 112) != mint and
                 pixel(f, 102, 112) == mint)
        # Cursor starts on the exposed title of the rear panel.
        button(True)
        wait_for("mouse focus and press", lambda f: pixel(f, 345, 266) == amber and
                 pixel(f, 365, 435) == amber)
        motion(50, 30)
        wait_for("drag in both axes", lambda f: pixel(f, 345, 266) != amber and
                 pixel(f, 395, 296) == amber and pixel(f, 735, 296) == amber)
        button(False)
        wait_for("mouse release", lambda f: pixel(f, 415, 465) == quiet)
        motion(-50, -30)
        wait_for("independent cursor", lambda f: pixel(f, 522, 284) == paper and
                 pixel(f, 735, 296) == amber)
        key("esc")
        self.expect()
        if self.screenshot()[:2] != old_mode:
            raise AssertionError("wmtest did not restore text mode")
        self.run("echo wm-exit=$?", "wm-exit=0")
        for letter in ("p", "w", "d", "ret"):
            key(letter)
        if "pwd\n/\n" not in self.expect():
            raise AssertionError("PS/2 keyboard did not return to Bash")
        launch()
        self.process.stdin.write(b"\n")
        self.process.stdin.flush()
        self.expect()
        self.run("echo serial-exit=$?", "serial-exit=0")
        print("\nwmtest: PS/2, RU/EN, focus, drag, release, Esc and serial exit passed")

    def check_keyboard_and_vga(self):
        for key in ("p", "w", "d", "ret"):
            self.qmp("send-key", keys=[{"type": "qcode", "data": key}],
                     **{"hold-time": 30})
            time.sleep(0.08)
        if "pwd\n/\n" not in self.expect():
            raise AssertionError("PS/2 input did not execute pwd")
        self.qmp("pmemsave", val=0xb8000, size=80 * 25 * 2, filename="vga.mem")
        chars = Path("vga.mem").read_bytes()[::2]
        if PROMPT + b"pwd" not in chars or b"Usherb Kernel" not in chars:
            raise AssertionError("VGA text missing from video memory")
        print("\nPS/2 keyboard and VGA text verified")


@contextmanager
def boot(disk, package_disk=None, video="std", *, iso=ISO, memory="2048M", network=None, prefer_kvm=False, vmport=False):
    # Repeated emulated IDE transfers are much slower with nested KVM
    # on hosted runners. Local probes keep their own accelerator choice.
    use_kvm = (prefer_kvm and os.getenv("USHERB_TEST_ACCEL") != "tcg"
               and os.access("/dev/kvm", os.R_OK | os.W_OK))
    args = [
        "qemu-system-x86_64", "-machine", "pc,vmport=on" if vmport else "pc,vmport=off",
        "-vga", video, "-accel", "kvm" if use_kvm else "tcg",
        "-cpu", "host" if use_kvm else "qemu64,+rdrand", "-m", memory,
        "-boot", "order=d" if iso else "order=c", "-display", "none",
        "-monitor", "none", "-serial", "stdio",
        "-qmp", "unix:monitor.sock,server=on,wait=off",
    ]
    args += network or ["-nic", "none"]
    if iso:
        args += ["-cdrom", str(iso)]
    if disk:
        args += ["-drive", f"file={disk},format=raw,if=ide,index=0"]
    if package_disk:
        args += ["-drive", f"file={package_disk},format=raw,if=ide,index=1"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
        try:
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(10)
                deadline = time.monotonic() + 10
                while True:
                    try:
                        sock.connect("monitor.sock")
                        break
                    except (FileNotFoundError, ConnectionRefusedError):
                        if vm.poll() is not None or time.monotonic() >= deadline:
                            raise
                        time.sleep(0.05)
                with sock.makefile("rwb", buffering=0) as monitor:
                    console = Console(vm, monitor)
                    console.greet()
                    console.qmp("qmp_capabilities")
                    yield console
                    console.qmp("quit")
                    vm.wait(timeout=5)
        finally:
            if vm.poll() is None:
                vm.kill()
                vm.wait()
            Path("monitor.sock").unlink(missing_ok=True)


def check_greeting():
    from io import BytesIO
    boot_events = b'{"event":"RESET"}\n{"event":"RESUME"}\n'
    vm = Console(None, BytesIO(boot_events + b'{"QMP":{"capabilities":[]}}\n'))
    vm.greet()
    assert vm.resets == 1
    for invalid in (b'{"return":{}}\n', b'{"QMP":false}\n', boot_events * 16):
        try:
            Console(None, BytesIO(invalid)).greet()
        except RuntimeError:
            continue
        raise AssertionError("Invalid QMP greeting accepted")


def check_disk():
    subprocess.run(["e2fsck", "-fn", "test.img"], check=True)


def test():
    check_greeting()
    subprocess.run(["sh", str(ROOT / "mkfs.sh"), "test.img"], check=True)
    with boot("test.img") as vm:
        banner = vm.expect()
        if BANNER not in banner or "Filesystem unavailable" in banner:
            raise AssertionError(banner)
        for marker in ("Usherb: console ready", "/etc/runit/1", "/etc/runit/2"):
            if marker not in banner:
                raise AssertionError(f"Missing runit marker {marker}: {banner!r}")
        vm.check_keyboard_and_vga()
        vm.run("busybox readlink /proc/1/exe", "/sbin/runit")
        vm.calculator(17, 25, "+", 42)
        vm.calculator(9, 14, "-", -5)
        vm.run('echo "parent=$PPID"', "parent=1")
        vm.run("bash -c 'bash -c \"hello; exit 7\"; echo nested=$?'", "nested=7")
        vm.run("bash -c 'cd /tmp; pwd'", "/tmp")
        vm.run("pwd", "/")
        vm.check_graphics()
        vm.check_workspace()
        # Recovery shell cannot pass these. Check Bash's own version and parser.
        version = vm.run('printf "BASH_VERSION=%s\\n" "$BASH_VERSION"')
        if not re.search(r"^BASH_VERSION=5\.\d+.*$", version, re.M):
            raise AssertionError("GNU Bash did not reach its interactive prompt")
        vm.run('declare -a v=(3 5); echo "$((v[0] + v[1]))"', "8")
        vm.run('for i in 1 2; do echo "loop-$i"; done', "loop-2")
        vm.run('greet() { echo "hello $1"; }; greet Usherb', "hello Usherb")
        vm.run('printf "echo script-ok\\n" > /tmp/hello.sh')
        vm.run('source /tmp/hello.sh', "script-ok")
        vm.run('echo one > /tmp/log; echo two >> /tmp/log')
        vm.run('cat /tmp/log', "two")
        vm.run('who=$(printf Usherb); echo "hello $who"', "hello Usherb")
        vm.run('unamx\be', "Usherb")
        vm.process.stdin.write(b"echo must-not-run;" + b" " * 1024 + b"\x04")
        vm.process.stdin.flush()
        overlong = vm.expect()
        if "Line discarded." not in overlong or "\nmust-not-run\n" in overlong:
            raise AssertionError("Ctrl+D should discard an overlong command")
        # Run the distribution ELF files, not a shell function or kernel applet.
        packages = vm.run("pkg list")
        for pkg in ("runit", "hello", "libc6", "busybox-static", "git", "libpcre2-8-0", "zlib1g"):
            if f"\napt {pkg} " not in packages:
                raise AssertionError(f"Package missing: {pkg}")
        vm.run("type -P git", "/usr/bin/git")
        if not re.search(r"\ngit version 2\.[0-9]+\.", vm.run("git --version")):
            raise AssertionError("Ubuntu Git did not start")
        if "/git-core\n" not in vm.run("git --exec-path"):
            raise AssertionError("Git cannot determine its exec path")
        vm.run("printf '[user]\\nname = Usherb\\n' > /tmp/test.gitconfig")
        vm.run("git config --file /tmp/test.gitconfig --get user.name", "Usherb")
        vm.run("net status", "Network offline")
        vm.run("netstatus", "Network offline")
        vm.run("type -P hello", "/usr/bin/hello")
        vm.run("busybox echo static-ok", "static-ok")
        vm.run("readlink /proc/1/exe", "/sbin/runit")
        vm.run("echo alpha | tr a-z A-Z | sed 's/ALPHA/BETA/'", "BETA")
        vm.run("hello | grep Hello", "Hello, world!")
        vm.run('false | true; echo codes="${PIPESTATUS[*]}"', "codes=1 0")
        vm.run("awk 'BEGIN{print 6*7}'", "42")
        vm.run("nproc", "1")
        vm.run("sleep 0.01 && echo slept", "slept")
        vm.run("sleep 0.1 & job=$!; echo foreground; wait $job && echo joined", "joined")
        processes = vm.run("ps -o pid,ppid,comm")
        if not re.search(r"^\s*1\s+0\s+runit\s*$", processes, re.M):
            raise AssertionError(f"Missing PID 1 from ps: {processes!r}")
        if not re.search(r"^\s*\d+\s+1\s+bash\s*$", processes, re.M):
            raise AssertionError(f"Missing supervised shell from ps: {processes!r}")
        vm.run("busybox grep '^PPid:' /proc/1/status | awk '{print $2}'", "0")
        vm.run("busybox seq 1 20000 | busybox wc -l | awk '{print $1+0}'", "20000",
               timeout=45)
        vm.run("hello", "Hello, world!")
        vm.run('hello --greeting="dynamic-ok"', "dynamic-ok")
        vm.run("write /usr/bin/hello BAD 2>/dev/null || echo read-only", "read-only")
        vm.run("hello", "Hello, world!")
        vm.run('printf -v guard "%08000d" 42')
        vm.run('busybox echo repeated > /tmp/guard')
        vm.run('cat /tmp/guard', "repeated")
        vm.run('hello > /tmp/hello.out && echo output-ok', "output-ok")
        vm.run('hello --greeting=again > /tmp/hello.out && echo rewrite-ok', "rewrite-ok")
        vm.run("cat /tmp/hello.out", "again")
        vm.run('hello > /tmp/hello.out')
        vm.run("cat /tmp/hello.out", "Hello, world!")
        vm.run('echo "${#guard} ${guard: -2}"', "8000 42")
        vm.run("pkg add apt bad/name 2>/dev/null || echo rejected", "rejected")
        vm.run("uname -m", "x86_64")
        vm.run("uname -r", RELEASE)
        vm.run("uname -srm", f"Usherb {RELEASE} x86_64")
        vm.run("uname -a", f"Usherb usherb {RELEASE} x86_64")
        vm.run("busybox uname -r", RELEASE)  # exercise the actual Linux uname syscall
        vm.run("uname -bad 2>/dev/null || echo invalid", "invalid")
        vm.run("cat < /tmp/log", "two")
        vm.run("cat - < /tmp/log", "one")
        vm.run("mkdir /tmp/trailing/// && echo dir-ok", "dir-ok")
        vm.run("mkdir /tmp/missing/sub/ 2>/dev/null || echo missing", "missing")
        vm.run("touch /tmp/a /tmp/b")
        vm.run("[[ /tmp/a -ef /tmp/b ]] || echo distinct", "distinct")
        vm.run("[[ /tmp/a -ef /tmp/./a ]] && echo same", "same")
        vm.run("exec 3>/tmp/held; echo original >&3")
        vm.run("rm /tmp/held 2>/dev/null || echo busy", "busy")
        vm.run("exec 3>&-; cat /tmp/held", "original")
        vm.run("rm /tmp/held && echo removed", "removed")
        vm.run("write /tmp/short keep")
        vm.run('printf -v x "%01025d" 0; write /tmp/short "$x" 2>/dev/null || echo refused', "refused")
        vm.run("cat /tmp/short", "keep")
        vm.run("sh /tmp/hello.sh", "script-ok")
        vm.run("ls /", "etc/")
        vm.run("cat /etc/os-release", "ID=usherb")
        vm.run("mkdir /tmp/test")
        cwd = "/tmp/test"
        vm.run("cd /tmp//test/.", cwd=cwd)
        vm.run("pwd", cwd, cwd)
        vm.run("touch note", cwd=cwd)
        vm.run("write note first", cwd=cwd)
        vm.run("write note Hello Usherb", cwd=cwd)
        vm.run("cat ../test/note", "Hello Usherb", cwd)
        vm.run("cd ../..")
        vm.run("touch /tmp/remove-me")
        vm.run("ls /tmp", "remove-me")
        vm.run("rm /tmp/remove-me")
        assert "remove-me" not in vm.run("ls /tmp", "test/")
    check_disk()
    with boot("test.img") as vm:
        assert "Filesystem unavailable" not in vm.expect()
        vm.run("cat /tmp/test/note", "Hello Usherb")
        vm.run("bash /tmp/hello.sh", "script-ok")
        vm.run("bash -c 'echo child-ok; exit 7'; echo status=$?", "status=7")
        vm.qmp("query-status")
        before = vm.resets
        try:
            restarted = vm.run("reboot", timeout=60)
        finally:
            state = vm.qmp("query-status")
            print(f"Guest reset events: {vm.resets - before}, QEMU status: {state['status']}")
        if (vm.resets <= before or "Usherb: console stopped" not in restarted or
                "Usherb: resetting PC." not in restarted or BANNER not in restarted):
            raise AssertionError("reboot did not start the kernel")
        vm.run("cat /tmp/test/note", "Hello Usherb")
        vm.run("rm /tmp/test/note")
        assert "note" not in vm.run("ls /tmp/test")
    check_disk()
    print("\nFile survived a cold boot. Both e2fsck checks passed.")
    with boot(None) as vm:
        assert "Filesystem unavailable" in vm.expect()
        vm.run("echo console works", "console works")
        vm.calculator(51, 9, "-", 42)
        vm.process.stdin.write(b"halt\n")
        vm.process.stdin.flush()
        stopped = vm.expect(b"Usherb halted.\r\n", timeout=30)
        if "Usherb: console stopped" not in stopped:
            raise AssertionError("Skipped stage 3 on halt")
    print("\nBoot without data disk passed.")
    with boot(None, video="none") as vm:
        vm.expect(timeout=45)
        vm.run("fbtest info", "Framebuffer unavailable")
        vm.run("fbtest kernel", "Framebuffer unavailable")
        vm.run("wmtest", "Framebuffer unavailable")
        vm.run("echo serial-ok", "serial-ok")
        vm.process.stdin.write(b"exit\n")
        vm.process.stdin.flush()
        if "Usherb: console stopped" not in vm.expect(b"Usherb halted.\r\n", timeout=30):
            raise AssertionError("exiting Bash did not reach runit stage 3")
    print("Serial fallback without VGA passed.")
    # An unrecognized data disk must never be formatted or changed by the guest.
    other = Path("other.img")
    original = b'\x5a' * (4 * 1024 * 1024)
    other.write_bytes(original)
    with boot(other) as vm:
        assert "Filesystem unavailable" in vm.expect()
        vm.run("write /foo ignored")
    assert other.read_bytes() == original
    print("\nUnrecognized disk remained untouched.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        test()
