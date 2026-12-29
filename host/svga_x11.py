# SPDX-License-Identifier: GPL-2.0-only
"""Ship the direct X11 clients, their archive and corresponding source."""

from pathlib import Path


def add_svga_x11(volume):
    build = Path("build").resolve()
    for name in ("svga-es2tri", "svga-es2check"):
        app = build / name
        volume.add(app, "/usr/bin/" + name)
        volume.dependencies(app)
    volume.add(build / "libusherb-svga-x11.a", "/usr/lib/usherb/libusherb-svga-x11.a")
    # Keep the original VMware notice and permission text embedded in
    # es2tri.c with both binaries. Never install a fake ioctl or Mesa test.
    for source in (
            "LICENSE", "SVGA3D.md", "desktop.h", "fb3d.h",
            "examples/svga_egl.c", "examples/svga_egl_x11.h",
            "examples/svga_texture.h", "examples/svga_clip.h", "examples/svga_glsl.h",
            "tests/vendor/mesa-demos/README.md", "tests/vendor/mesa-demos/es2tri.c",
            "tests/svga_es2check.c", "host/build_svga_x11.sh"):
        volume.files["/usr/share/doc/usherb-svga/" + source] = Path(source).read_bytes()
