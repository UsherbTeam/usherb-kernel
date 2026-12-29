#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the same external EGL client under Mesa and the checked adapter."""

from pathlib import Path
from shift_lane_x11 import check, x11_environment


def main():
    with x11_environment() as env:
        check("build/beacon-svga-test", env=env,
              markers=("Beacon Lights mock ioctl, IPC and X11 checks OK",))
        check("build/svga-es2-reference", "--verify", env=env,
              markers=("es2tri Mesa software reference framebuffer and X11 pixels OK",))
        if not Path("/dev/usherb3d").exists():
            # The original application should refuse to initialize when the
            # render node is absent. Its main returns -1 on this path.
            check("build/svga-es2tri", env=env, code=255,
                  markers=("Error: eglInitialize() failed",))
        for mode in ("absent", "unsupported", "query-fence"):
            check("build/svga-es2-mock", "--verify",
                  env=dict(env, USHERB_SVGA_MOCK=mode), code=77,
                  markers=("es2tri EGL initialization unavailable",))
        for mode in ("failed", "missing", "stale", "corrupt"):
            check("build/svga-es2-mock", "--verify",
                  env=dict(env, USHERB_SVGA_MOCK=mode), code=1,
                  markers=("es2tri readback or X11 delivery failed",))
        check("build/svga-es2-mock", "--verify",
              env=dict(env, USHERB_SVGA_MOCK="valid"),
              markers=("es2tri mock ioctl, shader rejection, PBO bounds and X11 pixels OK",))


if __name__ == "__main__":
    main()
