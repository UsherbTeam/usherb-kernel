#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Apply a small, checked change to a fresh copy of the pinned MIT Mesa."""
from pathlib import Path
import shutil
import sys


def edit(path, old, new):
    contents = path.read_text(encoding="utf-8")
    if contents.count(old) != 1:
        raise RuntimeError(f"Unexpected Mesa source at {path}, expected {old!r} once")
    path.write_text(contents.replace(old, new), encoding="utf-8")


def replace_block(path, start, end, new):
    contents = path.read_text(encoding="utf-8")
    left = contents.index(start)
    right = contents.index(end, left)
    edit(path, contents[left:right], new)


def main(source):
    root = Path(__file__).resolve().parents[1]
    egl = source / "src/egl/drivers/dri2"
    dri = source / "src/gallium/frontends/dri"
    svga = source / "src/gallium/drivers/svga"
    if (source / "VERSION").read_text().strip() != "26.0.0":
        raise RuntimeError("The private winsys requires Mesa 26.0.0")

    # A separate SONAME and an explicit, per-process EGL vendor. Use
    # neither X11/DRI3 nor the software loader's no-fd fallback.
    edit(source / "src/gallium/targets/dri/meson.build",
         "'gallium-@0@'.format", "'gallium-usherb-@0@'.format")
    edit(egl / "egl_dri2.c", "   loader_set_logger(_eglLog);", """
   /* Usherb diagnostic provider. eglInitialize retries on software. */
   if (disp->Platform != _EGL_PLATFORM_SURFACELESS ||
       disp->Options.ForceSoftware || disp->Options.Zink) {
      dri2_display_destroy(disp);
      return EGL_FALSE;
   }
   loader_set_logger(_eglLog);""")
    edit(egl / "egl_dri2.c", "enum dri_screen_type type = DRI_SCREEN_DRI3;",
         "enum dri_screen_type type = DRI_SCREEN_USHERB;")
    platform = egl / "platform_surfaceless.c"
    replace_block(platform, "static const __DRIextension *swrast_loader_extensions[]",
                  "EGLBoolean\ndri2_initialize_surfaceless(", "")
    replace_block(platform, "   /* When ForceSoftware is false,",
                  "   if (!driver_loaded) {", """
   /* This device is neither DRM nor EGL_MESA_device_software. */
   if (_eglHasAttrib(disp, EGL_DEVICE_EXT))
      return _eglError(EGL_BAD_MATCH, "Usherb has no EGLDevice handle");
   dri2_dpy->driver_name = strdup("usherb_svga");
   dri2_dpy->loader_extensions = image_loader_extensions;
   if (dri2_dpy->driver_name)
      driver_loaded = dri2_create_screen(disp);

""")
    edit(platform, "   return dri2_surfaceless_create_surface(disp, EGL_PBUFFER_BIT, conf,",
         """   /* No drawable, native buffers or swapchain in the diagnostic ABI. */
   if (disp->Platform == _EGL_PLATFORM_SURFACELESS) {
      _eglError(EGL_BAD_MATCH, "Use a surfaceless context with a private FBO");
      return NULL;
   }
   return dri2_surfaceless_create_surface(disp, EGL_PBUFFER_BIT, conf,""")
    edit(dri / "dri_util.h", "enum dri_screen_type {",
         "enum dri_screen_type {\n   DRI_SCREEN_USHERB,")
    edit(dri / "dri_util.c", "   case DRI_SCREEN_DRI3:", """
   case DRI_SCREEN_USHERB: {
      extern struct pipe_screen *usherb_init_screen(struct pipe_loader_device **dev);
      pscreen = usherb_init_screen(&screen->dev);
      break;
   }
   case DRI_SCREEN_DRI3:""")
    edit(svga / "meson.build", "  'svga_cmd.c',",
         "  'usherb_winsys.c',\n  'svga_cmd.c',")
    shutil.copyfile(root / "fb3d.h", svga / "fb3d.h")
    for name in ("usherb_winsys.c", "usherb_io.h", "usherb_shader.h", "usherb_commands.h"):
        shutil.copyfile(root / "mesa" / name, svga / name)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
