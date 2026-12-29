/* SPDX-License-Identifier: GPL-2.0-only */
/* Included only by the separately linked X11 build of svga_egl.c. */
#ifndef USHERB_SVGA_EGL_X11_H
#define USHERB_SVGA_EGL_X11_H
#include <X11/Xlib.h>
#include <X11/Xutil.h>

static Display *xdisplay;
static Window window;
static XImage *image;
static GC image_gc;
static int release_context, release_surface;

static int visual_ok(Display *d)
{
    Visual *v = DefaultVisual(d, DefaultScreen(d));
    return DefaultDepth(d, DefaultScreen(d)) == 24 && v->class == TrueColor &&
           v->red_mask == 0xff0000 && v->green_mask == 0xff00 && v->blue_mask == 0xff;
}

EGLDisplay eglGetDisplay(EGLNativeDisplayType native)
{
    Display *d = (Display *)native;
    if (!d || (xdisplay && d != xdisplay) || !visual_ok(d)) return EGL_NO_DISPLAY;
    xdisplay = d;
    return DISPLAY;
}

const char *eglQueryString(EGLDisplay dpy, EGLint key)
{
    if (!ready(dpy)) return NULL;
    switch (key) {
    case EGL_VERSION: return "1.4 Usherb subset";
    case EGL_VENDOR: return "Usherb";
    case EGL_CLIENT_APIS: return "OpenGL_ES";
    case EGL_EXTENSIONS: return "";
    default: egl_fail(EGL_BAD_PARAMETER); return NULL;
    }
}

EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig cfg, EGLint key, EGLint *out)
{
    if (!ready(dpy)) return EGL_FALSE;
    if (!out || cfg != CONFIG) return egl_fail(!out ? EGL_BAD_PARAMETER : EGL_BAD_CONFIG);
    switch (key) {
    case EGL_NATIVE_VISUAL_ID:
        *out = XVisualIDFromVisual(DefaultVisual(xdisplay, DefaultScreen(xdisplay)));
        break;
    case EGL_SURFACE_TYPE: *out = EGL_WINDOW_BIT | EGL_PBUFFER_BIT; break;
    case EGL_RENDERABLE_TYPE: *out = EGL_OPENGL_ES2_BIT; break;
    case EGL_RED_SIZE: case EGL_GREEN_SIZE: case EGL_BLUE_SIZE: *out = 8; break;
    case EGL_BUFFER_SIZE: case EGL_DEPTH_SIZE: *out = 24; break;
    case EGL_ALPHA_SIZE: case EGL_STENCIL_SIZE: case EGL_SAMPLE_BUFFERS:
    case EGL_SAMPLES: *out = 0; break;
    case EGL_CONFIG_ID: *out = 1; break;
    case EGL_MAX_PBUFFER_WIDTH: *out = FB3D_MAX_WIDTH; break;
    case EGL_MAX_PBUFFER_HEIGHT: *out = FB3D_MAX_HEIGHT; break;
    case EGL_MAX_PBUFFER_PIXELS: *out = FB3D_MAX_WIDTH * FB3D_MAX_HEIGHT; break;
    default: return egl_fail(EGL_BAD_ATTRIBUTE);
    }
    return EGL_TRUE;
}

EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx, EGLint key, EGLint *out)
{
    if (!ready(dpy)) return EGL_FALSE;
    if (!context || ctx != CONTEXT) return egl_fail(EGL_BAD_CONTEXT);
    if (!out) return egl_fail(EGL_BAD_PARAMETER);
    if (key == EGL_CONTEXT_CLIENT_VERSION) *out = 2;
    else if (key == EGL_CONTEXT_CLIENT_TYPE) *out = EGL_OPENGL_ES_API;
    else if (key == EGL_CONFIG_ID) *out = 1;
    else return egl_fail(EGL_BAD_ATTRIBUTE);
    return EGL_TRUE;
}

static void x11_release(void)
{
    if (image) {
        image->data = NULL; /* The backing array belongs to this context. */
        XDestroyImage(image);
        image = NULL;
    }
    if (image_gc) XFreeGC(xdisplay, image_gc);
    image_gc = NULL;
    window = None;
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig cfg,
                                  EGLNativeWindowType handle, const EGLint *attrs)
{
    if (!ready(dpy)) return EGL_NO_SURFACE;
    if (cfg != CONFIG || surface || (attrs && *attrs != EGL_NONE)) {
        egl_fail(cfg != CONFIG ? EGL_BAD_CONFIG : surface ? EGL_BAD_ALLOC : EGL_BAD_ATTRIBUTE);
        return EGL_NO_SURFACE;
    }
    XWindowAttributes wa;
    if (!handle || !XGetWindowAttributes(xdisplay, (Window)handle, &wa) || wa.class != InputOutput) {
        egl_fail(EGL_BAD_NATIVE_WINDOW);
        return EGL_NO_SURFACE;
    }
    if (wa.visual != DefaultVisual(xdisplay, DefaultScreen(xdisplay)) || wa.depth != 24 ||
        wa.width < 64 || wa.height < 64 ||
        wa.width > (int)FB3D_MAX_WIDTH || wa.height > (int)FB3D_MAX_HEIGHT) {
        egl_fail(EGL_BAD_MATCH);
        return EGL_NO_SURFACE;
    }
    image = XCreateImage(xdisplay, wa.visual, wa.depth, ZPixmap, 0,
                         (char *)g.pixels, wa.width, wa.height, 32, 0);
    if (!image || image->bits_per_pixel != 32 || image->byte_order != LSBFirst ||
        image->bytes_per_line != 4 * wa.width) {
        x11_release();
        egl_fail(EGL_BAD_MATCH);
        return EGL_NO_SURFACE;
    }
    image_gc = XCreateGC(xdisplay, (Window)handle, 0, NULL);
    if (!image_gc) {
        x11_release();
        egl_fail(EGL_BAD_ALLOC);
        return EGL_NO_SURFACE;
    }
    width = wa.width;
    height = wa.height;
    window = (Window)handle;
    surface = 1;
    g.cleared = g.dirty = 0;
    return SURFACE;
}

static EGLBoolean x11_present(void)
{
    XWindowAttributes wa;
    if (!XGetWindowAttributes(xdisplay, window, &wa) || wa.width != width || wa.height != height)
        return egl_fail(EGL_BAD_SURFACE);
    XPutImage(xdisplay, window, image_gc, image, 0, 0, 0, 0, width, height);
    XFlush(xdisplay);
    return EGL_TRUE;
}

#endif
