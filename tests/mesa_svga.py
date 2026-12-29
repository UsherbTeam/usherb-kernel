#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Load only this vendor through GLVND. Headless, no DRM, X11 or swrast."""
from pathlib import Path
import json
import os
import re
import shutil
import subprocess as sp
import sys


def main(build, tests):
    vendor = build / "src/egl/libEGL_usherb_svga.so.0.0.0"
    manifest = build / "private-vendor.json"
    manifest.write_text(json.dumps({"file_format_version": "1.0.0",
                                    "ICD": {"library_path": str(vendor)}}))
    base = {"PATH": "/usr/bin:/bin", "LC_ALL": "C", "HOME": str(build),
            "MESA_SHADER_CACHE_DISABLE": "true", "MESA_GLTHREAD": "false",
            "__EGL_VENDOR_LIBRARY_FILENAMES": str(manifest),
            "LD_LIBRARY_PATH": str(build / "src/gallium/targets/dri")}

    def check(exe, mode, rc, marker, count=0):
        args = [str(exe)]
        env = dict(base, USHERB_MESA_TEST=mode)
        if mode == "mixed-depth":
            args.append("--mixed-depth")
        if mode == "nonlinear":
            args.append("--nonlinear")
        if mode == "software":
            env["LIBGL_ALWAYS_SOFTWARE"] = "1"
        if mode == "swtnl":
            env["SVGA_FORCE_SWTNL"] = "1"
        p = sp.run(args, env=env, stdout=sp.PIPE, stderr=sp.STDOUT, text=True, timeout=30)
        print(f"Testing {exe.name} {mode} exited {p.returncode}\n{p.stdout}", flush=True)
        if p.returncode < 0 and shutil.which("gdb"):
            # Only replay the failing synthetic test in its exact process
            # environment. No attach, core dumps, external symbols or locals.
            sp.run(["gdb", "-q", "-nx", "-batch",
                    "-iex", "set auto-load off", "-iex", "set debuginfod enabled off",
                    "-ex", "set print frame-arguments none", "-ex", "run",
                    "-ex", "bt 25", "--args", *args], env=env, timeout=60)
        if p.returncode != rc or marker not in p.stdout:
            raise RuntimeError(f"Expected {rc} and {marker!r}")
        if any(s in p.stdout.lower() for s in ("llvmpipe", "softpipe", "swrast",
                                               "mesa svga3d glsl", "mesa device submit")):
            raise RuntimeError("Unexpected fallback or device claim from model")
        completed = re.findall(r"Usherb Mesa model submit triangles=(\d+) fence=(\d+)", p.stdout)
        if mode == "valid" and not all(re.search(fr"VGPU9 indexed width={width} length={size}\b", p.stdout)
                                  for width, size in ((2, 3), (4, 6))):
            raise RuntimeError("Both index widths must reach the driver")
        if completed != [(str(n), str(i+1)) for i, n in enumerate((1, 1, 2, 1, 2, 3)[:count])]:
            raise RuntimeError(f"Incorrect number or order of model submissions {completed!r}")

    for exe in tests:
        check(exe, "valid", 0, "Mesa host ioctl model GLSL VBO FBO glReadPixels OK", 6)
        check(exe, "mixed-depth", 1, "rejected mixed depth modes", 4)
        for mode in ("absent", "sm2", "query-fence", "software"):
            check(exe, mode, 77, "private EGL initialization unavailable")
        check(exe, "nonlinear", 1, "rejected fragment shader")
        check(exe, "swtnl", 1, "rejected unsupported shader or vertex path")
        for mode in ("error", "no-fence", "stale"):
            check(exe, mode, 1, "rejected submission or fence", int(mode == "stale"))
        check(exe, "corrupt", 1, "rejected incomplete readback")
        check(exe, "wrong-color", 1, "bad pixel", 1)

    # Exercise the actual guest binaries with no device, including
    # dynamic SONAME resolution, without ever touching host hardware.
    guest = build.parent / "guest"
    if not os.path.lexists("/dev/usherb3d"):
        manifest.write_text(json.dumps({"file_format_version": "1.0.0",
                                        "ICD": {"library_path": str(guest / "libEGL_usherb_svga.so.0")}}))
        for exe in tests:
            p = sp.run([str(guest / exe.name)], env=dict(base, LD_LIBRARY_PATH=str(guest)),
                       stdout=sp.PIPE, stderr=sp.STDOUT, text=True, timeout=30)
            if (p.returncode != 77 or "Usherb Mesa device VGPU9 unavailable" not in p.stdout or
                    "private EGL initialization unavailable" not in p.stdout or
                    "model" in p.stdout or "device submit" in p.stdout):
                raise RuntimeError(f"Guest provider failed the no-device path: {p.stdout}")
            print(f"{exe.name} guest GLVND no-device test OK")


if __name__ == "__main__":
    main(Path(sys.argv[1]), [Path(name) for name in sys.argv[2:]])
