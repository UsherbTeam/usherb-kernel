# SPDX-License-Identifier: GPL-2.0-only
"""Run the official game runtime in a fresh Usherb VM without networking.

Use --graphics for the private Xvfb, Vulkan swapchains and Shift Lane.
Both modes require the same disposable CI image and delete its M4 disk.
"""
import argparse
from contextlib import chdir
import os
from pathlib import Path
import stat
import struct
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tests"), str(ROOT / "host")]
import native
import steam_game_runtime as runtime


def test(graphics):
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
        with native.session(disk, nat=False, prefer_kvm=True) as vm:
            command = "desktopuser --steam /usr/bin/slr4-test"
            if graphics:
                command += " --graphics"
            try:
                output = vm.run(command + "; echo SLR4-RC=$?", "SLR4-RC=0", timeout=420)
            finally:
                raw = Path("trace.bin").read_bytes()
                events = list(struct.iter_unpack("<HHhH", raw[:len(raw) // 8 * 8]))
                native.runtime_abi(events)
                stages = [kind for _, nr, _, kind in events if nr == 0x7ff7]
                print("SLR4 numeric guest exec classes", stages[-64:])
                print("SLR4 private syscall errors", [(p, kind, rc)
                      for p, nr, rc, kind in events if nr == 0x7ff5][-36:])
            sequence = iter(stages)
            if not all(want in sequence for want in (4, 2, 3)):
                raise AssertionError("Expected pressure-vessel-wrap, srt-bwrap, pv-adverb")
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
                expected.add("SLR4 Vulkan offscreen OK")
            if os.getenv("USHERB_SLR4_PE") == "1":
                expected.update(("SLR4 isolated Proton 11 runinprefix starting",
                                 "SLR4 Proton 11 runinprefix Beacon Run five moves exit 74 OK",
                                 "SLR4 wine spawn 0 wait 0"))
            if expected - lines:
                raise AssertionError(f"Missing SLR4 guest checks {sorted(expected - lines)}")
            print("Official SLR4 isolated amd64 and i386 guest checks passed")
    finally:
        disk.unlink()
        disk.parent.rmdir()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--graphics", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as work, chdir(work):
        test(args.graphics)
