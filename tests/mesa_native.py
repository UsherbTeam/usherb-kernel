# SPDX-License-Identifier: GPL-2.0-only
"""Run the real private Mesa binaries in offline, disposable QEMU guests."""
from contextlib import chdir
from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tests"), str(ROOT / "host")]
import accounts
import native


def test(video, as_user):
    with native.session(video=video, as_user=as_user, nat=False) as vm:
        def run(command, expected):
            if as_user:
                accounts.send(vm, command.encode("ascii"))
                output = vm.expect(b"tester@usherb:~$ ", timeout=150)
            else:
                output = vm.run(command, expected, timeout=150)
            lines = output.splitlines()[1:-1]
            if lines.count(expected) != 1 or "CPU fault vector=" in output:
                raise AssertionError(f"Incorrect console result for {command!r}: {lines!r}")
            return lines

        run("id -u", "1000" if as_user else "0")
        run("mesa-svga-report wrong; echo mesa-rc=$?", "mesa-rc=2")
        # No GPU in QEMU's VMware emulation or standard framebuffer.
        # An application-controlled JSON path must not alter either child.
        for prefix in ("", "__EGL_VENDOR_LIBRARY_FILENAMES=/missing LIBGL_ALWAYS_SOFTWARE=1 "):
            lines = run(prefix + "mesa-svga-report; echo mesa-rc=$?", "mesa-rc=77")
            if (lines.count("Mesa SVGA unavailable for OpenGL and GLES2, no device result") != 1
                    or any("readback OK" in line or "model" in line for line in lines)):
                raise AssertionError(f"Unexpected Mesa report with {video}: {lines!r}")
        lines = run("mesa-svga-report --wgl; echo mesa-rc=$?", "mesa-rc=77")
        if "Mesa SVGA unavailable for OpenGL and GLES2, no device result" not in lines or any(
                "WGL" in line or "readback OK" in line for line in lines):
            raise AssertionError("Attempted a Windows GPU check without a supported render device")
        lines = run("svga-guest --all; echo all-rc=$?", "all-rc=77")
        if ("Usherb 3D results  SVGA/X11=77  Mesa=77" not in lines or
                "Mesa SVGA unavailable for OpenGL and GLES2, no device result" not in lines or
                any("guest checks passed" in line for line in lines)):
            raise AssertionError(f"Incorrect combined Workstation check with {video}: {lines!r}")
        run("fbtest info", "800x600 32bpp BGRX stride=3200")
        print(f"Native {video} guest private Mesa OpenGL/GLES2 unavailable verified", flush=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work, chdir(work):
        test("vmware", True)
        test("std", False)
        (native.MACHINE.parent / "mesa-nodevice-ok").touch()
