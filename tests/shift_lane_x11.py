#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host regressions for X11 delivery and the ordinary Mesa fallback."""

from contextlib import contextmanager
import os
from pathlib import Path
import select
import subprocess as sp


def check(program, *args, env, code=0, markers=()):
    result = sp.run([program, *args], env=env, text=True, timeout=60,
                    stdout=sp.PIPE, stderr=sp.STDOUT)
    print(result.stdout, end="", flush=True)
    if result.returncode != code:
        raise RuntimeError(f"{program} exited with {result.returncode}, expected {code}")
    for marker in markers:
        if marker not in result.stdout:
            raise RuntimeError(f"{program} did not report {marker!r}")
    if ("Shift Lane SVGA3D X11 readback OK" in result.stdout or
            "es2tri SVGA3D framebuffer" in result.stdout):
        raise RuntimeError("Host test unexpectedly reported a device result")


@contextmanager
def x11_environment():
    # Let Xvfb pick an unused display and report when it is ready. This
    # requires neither xauth nor a desktop session on the build machine.
    server = sp.Popen(["Xvfb", "-displayfd", "1", "-nolisten", "tcp", "-noreset",
                       "-screen", "0", "800x600x24"], stdout=sp.PIPE, text=True)
    try:
        if not select.select([server.stdout], [], [], 15)[0]:
            raise RuntimeError("Xvfb did not become ready")
        display = server.stdout.readline().strip()
        if not display.isdecimal():
            raise RuntimeError("Xvfb failed to allocate a display")
        env = dict(os.environ, DISPLAY=f":{display}", EGL_PLATFORM="x11",
                   LIBGL_ALWAYS_SOFTWARE="1", GALLIUM_DRIVER="softpipe")
        yield env
    finally:
        server.terminate()
        try:
            server.wait(timeout=10)
        except sp.TimeoutExpired:
            server.kill()
            server.wait()
        server.stdout.close()


def main():
    with x11_environment() as env:
        check("build/shift-lane-svga-test", env=env,
              markers=("Shift Lane mocked render ioctl, XImage pixel delivery",))
        if not Path("/dev/usherb3d").exists():
            check("build/shift-lane", "--verify-svga", env=env, code=77,
                  markers=("Shift Lane SVGA3D unavailable",))
            check("build/shift-lane", "--verify", env=env,
                  markers=("Shift Lane X11 Mesa software fallback",
                           "Shift Lane GLES2 X11 title, gate and pause pixels OK"))


if __name__ == "__main__":
    main()
