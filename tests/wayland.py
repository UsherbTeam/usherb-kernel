# SPDX-License-Identifier: GPL-2.0-only
"""Run the linked Wayland client and compositor exclusively in the guest."""
import os
from pathlib import Path
import subprocess
import tempfile

from boot import boot, ROOT


def check_frame(vm):
    width, height, rgb = vm.screenshot()
    if (width, height) != (800, 600):
        raise AssertionError(f"Unexpected surface size {width}x{height}")
    # Header, sun, three silhouettes, reflections, water and footer glyphs.
    samples = [
        (45, 50, 0x59e5bd), (56, 58, 0xffae72), (45, 96, 0xfff7e4),
        (570, 146, 0xffefba), (570, 204, 0xffd4a8), (570, 279, 0xffb091),
        (320, 260, 0x81548d), (320, 330, 0x423e78), (320, 364, 0x1d254e),
        (5, 374, 0x766ba1), (570, 374, 0xffcb91), (585, 424, 0xf0af96),
        (575, 479, 0xe0909c), (790, 522, 0x1b274b), (42, 557, 0x82e0cd),
        (592, 557, 0xffdfb8), (799, 599, 0x0e172c),
    ]
    for x, y, expected in samples:
        pos = 3 * (y * width + x)
        color = int.from_bytes(rgb[pos:pos+3], "big")
        if color != expected:
            raise AssertionError(f"wltest ({x},{y}) got {color:06x}, expected {expected:06x}")
    try:
        vm.qmp("screendump", filename=str(ROOT / "build/wltest.png"), format="png")
    except RuntimeError:
        (ROOT / "build/wltest.ppm").write_bytes(Path("screen.ppm").read_bytes())


def check_windows(vm, both):
    width, height, rgb = vm.screenshot()
    if (width, height) != (800, 600):
        raise AssertionError(f"Unexpected output size {width}x{height}")
    # Night at (72,84), Day at (292,228). Day has transparent corners.
    # After destruction its former footprint must reveal Night, even though
    # the client has already zeroed both released buffers.
    samples = [
        (72, 84, 0), (100, 164, 0x254583), (336, 194, 0xd5fff3),
        (153, 250, 0x122449), (292, 228, 0x254583), (727, 515, 0),
        (310, 247, 0xfa7953 if both else 0x254583),
        (380, 296, 0xfa7953 if both else 0x107b90),
        (451, 281, 0xfa7953 if both else 0x122449),
        (600, 338, 0xffeb99 if both else 0),
        (400, 421, 0x6d204a if both else 0),
        (619, 510, 0x6d204a if both else 0),
    ]
    for x, y, expected in samples:
        pos = 3 * (y * width + x)
        color = int.from_bytes(rgb[pos:pos+3], "big")
        if color != expected:
            raise AssertionError(f"xdgtest ({x},{y}) got {color:06x}, expected {expected:06x}")
    if both:
        try:
            vm.qmp("screendump", filename=str(ROOT / "build/xdgtest.png"), format="png")
        except RuntimeError:
            (ROOT / "build/xdgtest.ppm").write_bytes(Path("screen.ppm").read_bytes())


# Inspect dynamic dependencies as data, and execute the programs only inside Usherb.
for program, library in (("wltest", "libwayland-client.so.0"),
                         ("xdgtest", "libwayland-client.so.0"),
                         ("wlserver", "libwayland-server.so.0")):
    deps = subprocess.check_output(["readelf", "-d", ROOT / "build" / program], text=True)
    if f"[{library}]" not in deps:
        raise AssertionError(f"{program} must link to {library}")


with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    subprocess.run(["sh", str(ROOT / "mkfs.sh"), "data.img"], check=True)
    with boot("data.img") as vm:
        vm.expect(timeout=45)
        vm.run("type -P wltest", "/usr/bin/wltest")
        vm.run("type -P xdgtest", "/usr/bin/xdgtest")
        vm.run("type -P wlserver", "/usr/bin/wlserver")
        vm.run("type -P wlrun", "/usr/bin/wlrun")
        packages = vm.run("pkg list")
        for library in ("libwayland-client0", "libwayland-server0", "libffi8"):
            if f"apt {library} " not in packages:
                raise AssertionError(f"Missing library package {library}")

        # The launcher must reap wlserver even when exec fails (a directory)
        # or the application exits before connecting (an invalid option).
        vm.run("wlrun /usr/bin/no-such-client; echo missing=$?", "missing=127")
        vm.run("wlrun /usr/bin; echo exec-failed=$?", "exec-failed=126")
        vm.run("wlrun wltest --invalid; echo client-status=$?", "client-status=2")
        vm.run("wltest --client", "wltest: --client requires WAYLAND_SOCKET")
        vm.run("WAYLAND_SOCKET=invalid wltest", "wltest: invalid WAYLAND_SOCKET")

        # Compare standalone startup with the inherited Wayland socket path.
        old_mode = vm.screenshot()[:2]
        for keyboard, command in ((False, b"wltest"), (True, b"wlrun /usr/bin/wltest --client")):
            vm.process.stdin.write(command + b"\n")
            vm.process.stdin.flush()
            vm.expect(b"wltest ready. Press Enter to return.\r\n", timeout=45)
            check_frame(vm)
            if keyboard:
                vm.qmp("send-key", keys=[{"type": "qcode", "data": "ret"}],
                       **{"hold-time": 30})
            else:
                vm.process.stdin.write(b"\n")
                vm.process.stdin.flush()
            vm.expect()
            vm.run("echo wl-status=$?", "wl-status=0")
            if vm.screenshot()[:2] != old_mode:
                raise AssertionError("wltest did not restore the text console")

        vm.run("wlrun xdgtest --bad-ack", "xdgtest: cross-window ack rejected", timeout=45)
        vm.run("echo bad-ack=$?", "bad-ack=1")
        vm.process.stdin.write(b"wlrun /usr/bin/xdgtest\n")
        vm.process.stdin.flush()
        for both, marker in ((True, b"two windows. Press Enter to close Day."),
                             (False, b"one window. Press Enter to close Night.")):
            vm.expect(b"xdgtest: " + marker + b"\r\n", timeout=45)
            check_windows(vm, both)
            vm.process.stdin.write(b"\n")
            vm.process.stdin.flush()
        vm.expect()
        vm.run("echo xdg-status=$?", "xdg-status=0")
        if vm.screenshot()[:2] != old_mode:
            raise AssertionError("xdgtest did not restore the text console")

    with boot("data.img", video="none") as vm:
        vm.expect(timeout=45)
        vm.run("wltest", "wltest: Framebuffer unavailable")
        vm.run("echo wl-status=$?", "wl-status=1")
        vm.run("wlrun /usr/bin/wltest --client", "wlrun: Framebuffer unavailable")
        vm.run("echo launcher-status=$?", "launcher-status=1")
    print("Wayland client/server, xdg-shell, overlapping windows, callbacks and no-VGA checks passed.")
