/* SPDX-License-Identifier: GPL-2.0-only */
/* X11 Shift Lane. Try Usherb's render-only SVGA3D path in the guest,
   otherwise use system EGL. The same binary runs in pressure-vessel. */
#define _GNU_SOURCE
#include "shift_lane.h"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <string.h>
#include <sys/mman.h>
#include "shift_lane_svga.h"

static int paint(Display *d, Window w, EGLDisplay display, EGLSurface surface, int check)
{
    if (lane_device.fd < 0) return game_paint(display, surface, check);
    if (lane_device_paint(d, w)) return 1;
    fputs("Shift Lane SVGA3D frame or readback failed\n", stderr);
    return 0;
}

static int press(int key)
{
    struct input_event event = {.type = EV_KEY, .code = key, .value = 1};
    return game_event(&event);
}

static int key_code(KeySym sym)
{
    switch (sym) {
    case XK_Escape: return KEY_ESC;
    case XK_space: return KEY_SPACE;
    case XK_Left: case XK_a: return KEY_LEFT;
    case XK_Right: case XK_d: return KEY_RIGHT;
    default: return 0;
    }
}

static int play(Display *d, Window w, EGLDisplay display, EGLSurface surface, Atom close)
{
    Atom protocols = XInternAtom(d, "WM_PROTOCOLS", False);
    long last = game_ms();
    if (last < 0) return 1;
    for (;;) {
        int redraw = 0;
        while (XPending(d)) {
            XEvent e;
            XNextEvent(d, &e);
            if (e.xany.window != w) continue;
            if (e.type == DestroyNotify ||
                (e.type == ClientMessage && e.xclient.message_type == protocols &&
                 e.xclient.format == 32 && (Atom)e.xclient.data.l[0] == close)) return 0;
            if (e.type == Expose && !e.xexpose.count) redraw = 1;
            int key = 0;
            if (e.type == KeyPress) key = key_code(XLookupKeysym(&e.xkey, 0));
            if (e.type == ButtonPress && e.xbutton.button == Button1) {
                race.pointer_x = e.xbutton.x;
                key = BTN_LEFT;
            }
            if (e.type == FocusOut && race.mode == GAME_RUN) key = KEY_SPACE;
            if (!key) continue;
            int old = race.mode;
            if (press(key) < 0) return 0;
            if (race.mode != old) {
                last = game_ms();
                redraw = 1;
            }
        }
        long now = game_ms();
        if (now < 0) return 1;
        if (race.mode == GAME_RUN && now - last >= 40) {
            /* Limit catch-up on software rasterizers so a slow frame
               does not skip every obstacle while the player is waiting. */
            if (now - last > 150) last = now - 150;
            while (now - last >= 10) { game_step(); last += 10; }
            redraw = 1;
        }
        if (redraw && !paint(d, w, display, surface, 0)) return 1;
        if (XPending(d)) continue;
        long remaining = last + 40 - game_ms();
        int delay = race.mode != GAME_RUN ? -1 : remaining > 0 ? (int)remaining : 0;
        struct pollfd fd = {ConnectionNumber(d), POLLIN, 0};
        if (poll(&fd, 1, delay) < 0 && errno != EINTR) return 1;
        if (fd.revents & (POLLERR | POLLHUP | POLLNVAL)) return 1;
    }
}

/* Verify the actual X window after presentation. Check the
   texture stripes and whether the title/pause overlay is on the road. */
static int shown(Display *d, Window w, int overlay)
{
    XSync(d, False);
    XImage *img = XGetImage(d, w, 24, 20, 144, 132, AllPlanes, ZPixmap);
    if (!img) return 0;
    unsigned long a = XGetPixel(img, 3, 2) & 0xffffff;
    unsigned long b = XGetPixel(img, 11, 2) & 0xffffff;
    unsigned long edge = XGetPixel(img, 126, 126) & 0xffffff;
    XDestroyImage(img);
    if (a == 0x2d2d2d && b == 0xffffff && (edge == 0x49ffda) == overlay) return 1;
    fprintf(stderr, "Shift Lane X11 stripe %06lx %06lx overlay %06lx expected %d\n",
            a, b, edge, overlay);
    return 0;
}

static int verify(Display *d, Window w, EGLDisplay display, EGLSurface surface)
{
    if (!shown(d, w, 1)) return 1;
    press(KEY_SPACE);
    press(KEY_LEFT);
    for (int i = 0; i < 180; ++i) game_step();
    if (race.mode != GAME_RUN || race.score != 1 || race.lane != -1 ||
        !paint(d, w, display, surface, 1) || !shown(d, w, 0)) return 1;
    press(KEY_SPACE);
    if (race.mode != GAME_PAUSE || !paint(d, w, display, surface, 1) || !shown(d, w, 1))
        return 1;
    puts(lane_device.fd >= 0 ? "Shift Lane SVGA3D X11 title, gate and pause pixels OK" :
                                "Shift Lane GLES2 X11 title, gate and pause pixels OK");
    return 0;
}

static Window open_window(Display *d, EGLDisplay display, EGLConfig *config,
                          Colormap *palette, Atom *close)
{
    const EGLint request[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_NONE};
    EGLConfig choices[128] = {0};
    EGLint count = 1;
    if (display != EGL_NO_DISPLAY &&
        !eglChooseConfig(display, request, choices, 128, &count)) return None;
    Window root = DefaultRootWindow(d);
    for (int i = 0; i < count; ++i) {
        VisualID visual = XVisualIDFromVisual(DefaultVisual(d, DefaultScreen(d)));
        if (display != EGL_NO_DISPLAY) {
            EGLint id;
            if (!eglGetConfigAttrib(display, choices[i], EGL_NATIVE_VISUAL_ID, &id) || !id) continue;
            visual = (VisualID)id;
        }
        XVisualInfo match = {.screen = DefaultScreen(d), .visualid = visual};
        int n;
        XVisualInfo *v = XGetVisualInfo(d, VisualScreenMask | VisualIDMask, &match, &n);
        if (!v) continue;
        if (v->depth != 24 || v->red_mask != 0xff0000 || v->green_mask != 0xff00 ||
            v->blue_mask != 0xff) {
            XFree(v);
            continue;
        }
        *palette = XCreateColormap(d, root, v->visual, AllocNone);
        XSetWindowAttributes attr = {.colormap = *palette, .border_pixel = 0,
            .event_mask = ExposureMask | StructureNotifyMask | KeyPressMask |
                          ButtonPressMask | FocusChangeMask};
        Window w = XCreateWindow(d, root, 0, 0, DESKTOP_W, DESKTOP_H, 0, v->depth,
            InputOutput, v->visual, CWBorderPixel | CWColormap | CWEventMask, &attr);
        XFree(v);
        if (!w) return None;
        *config = choices[i];
        *close = XInternAtom(d, "WM_DELETE_WINDOW", False);
        XStoreName(d, w, "Shift Lane");
        XSetWMProtocols(d, w, close, 1);
        XMapRaised(d, w);
        XSync(d, False);
        return w;
    }
    return None;
}

int main(int argc, char **argv)
{
    int require_svga = argc == 2 && !strcmp(argv[1], "--verify-svga");
    int probe = require_svga || (argc == 2 && !strcmp(argv[1], "--verify"));
    int runtime = argc == 2 && !strcmp(argv[1], "--steamrt");
    if (argc != 1 && !probe && !runtime) return 2;
    if (runtime) {
        char exe[256] = {0};
        const char *run = getenv("XDG_RUNTIME_DIR");
        if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
            !run || strcmp(run, DESKTOP_RUN) ||
            readlink("/proc/self/exe", exe, sizeof exe - 1) <= 0 ||
            strcmp(exe, "/run/host/usr/bin/shift-lane") ||
            access("/usr/lib/pressure-vessel/from-host/libexec/steam-runtime-tools-0/pv-adverb", R_OK)) {
            fputs("Shift Lane requires the mounted Valve runtime in this mode.\n", stderr);
            return 1;
        }
        fputs("Shift Lane inside pressure-vessel as UID 1000\n", stderr);
    }
    if (!XInitThreads()) return 1;
    Display *d = XOpenDisplay(NULL);
    if (!d) { fputs("Shift Lane requires an X11 display.\n", stderr); return 1; }
    if (probe) {
        /* libglvnd probes this address before treating a native EGL
         * display as Xlib. Only report the result, never the address. */
        uintptr_t slot = (uintptr_t)&((_XPrivDisplay)d)->resource_alloc;
        unsigned char resident;
        if (mincore((void *)(slot & ~(uintptr_t)4095), 4096, &resident) || !(resident & 1)) {
            fputs("Shift Lane X11 display page unavailable\n", stderr);
            XCloseDisplay(d);
            return 1;
        }
        puts("Shift Lane X11 display page resident");
    }
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    EGLConfig config = NULL;
    Window w = None;
    Atom close = None;
    Colormap palette = None;
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    int result = 1;
    const char *stage = "SVGA3D render node";
    int direct = lane_device_probe();
    if (direct < 0) goto out;
    if (!direct) {
        if (require_svga) {
            puts("Shift Lane SVGA3D unavailable");
            result = 77;
            goto out;
        }
        stage = "EGL display detection";
        display = eglGetDisplay((EGLNativeDisplayType)d);
        if (display == EGL_NO_DISPLAY) goto out;
        stage = "EGL initialization";
        if (!eglInitialize(display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API)) goto out;
    }
    stage = "visual selection";
    w = open_window(d, display, &config, &palette, &close);
    if (!w) goto out;
    XWindowAttributes attr;
    if (!XGetWindowAttributes(d, w, &attr) || attr.map_state != IsViewable) goto out;
    XSetInputFocus(d, w, RevertToParent, CurrentTime);
    game_reset(GAME_TITLE);
    if (direct) {
        stage = "SVGA3D XImage";
        if (!lane_device_window(d, w, &attr)) goto out;
        stage = "SVGA3D texture and X11 readback";
        if (!paint(d, w, display, surface, 1) || !shown(d, w, 1)) goto out;
        printf("Shift Lane SVGA3D X11 readback OK fence=%u\n", lane_device.fence);
    } else {
        stage = "window surface";
        surface = eglCreateWindowSurface(display, config, (EGLNativeWindowType)w, NULL);
        if (surface == EGL_NO_SURFACE) goto out;
        stage = "GLES2 context";
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
        if (context == EGL_NO_CONTEXT || !eglMakeCurrent(display, surface, surface, context)) goto out;
        const GLubyte *renderer = glGetString(GL_RENDERER);
        if (!renderer) goto out;
        glDisable(GL_DITHER);
        stage = "GLES2 initialization";
        if (!game_init()) goto out;
        stage = "first frame";
        if (!paint(d, w, display, surface, 1)) goto out;
        const char *name = (const char *)renderer;
        printf("Shift Lane GLES2 renderer %.128s\n", name);
        if (strstr(name, "softpipe") || strstr(name, "llvmpipe"))
            puts("Shift Lane X11 Mesa software fallback");
        else puts("Shift Lane X11 system EGL fallback");
    }
    fflush(stdout);
    stage = probe ? "X11 verification" : "game loop";
    result = probe ? verify(d, w, display, surface) : play(d, w, display, surface, close);
out:
    if (result == 1) {
        if (direct) fprintf(stderr, "Shift Lane failed at %s\n", stage);
        else fprintf(stderr, "Shift Lane failed at %s (EGL %#x)\n", stage, eglGetError());
    }
    lane_device_close(d);
    if (display != EGL_NO_DISPLAY) {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
        if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
        eglTerminate(display);
    }
    if (w) XDestroyWindow(d, w);
    if (palette) XFreeColormap(d, palette);
    XCloseDisplay(d);
    return result;
}
