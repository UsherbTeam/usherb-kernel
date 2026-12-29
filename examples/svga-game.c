/* SPDX-License-Identifier: GPL-2.0-only */
/* Shift Lane. CPU simulation builds triangles and one atlas. SVGA3D draws
   all pixels. Link explicitly with svga_egl.c and launch as a YDE window. */
#define _GNU_SOURCE
#include "shift_lane.h"

static int game_loop(EGLDisplay dpy, EGLSurface s, int fd)
{
    game_reset(GAME_TITLE);
    if (!game_init() || !game_paint(dpy, s, 1)) return 1;
    puts("svga-game SVGA3D texture readback OK 800x600");
    fflush(stdout);
    long last = game_ms();
    if (last < 0) return 1;
    for (;;) {
        struct pollfd input = {fd, POLLIN, 0};
        long now = game_ms();
        if (now < 0) return 1;
        int delay = race.mode != GAME_RUN ? -1 : now >= last + 40 ? 0 : (int)(last + 40 - now);
        int ready = poll(&input, 1, delay), redraw = 0;
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return 1;
        if (ready) {
            struct input_event events[32];
            ssize_t n = read(fd, events, sizeof events);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (n <= 0) return n < 0;
            for (int i = 0; i < (int)(n / sizeof events[0]); ++i) {
                int old = race.mode, action = game_event(&events[i]);
                if (action < 0) return 0;
                if (old != race.mode) { last = game_ms(); redraw = 1; }
            }
        }
        now = game_ms();
        if (now < 0) return 1;
        if (race.mode == GAME_RUN && now >= last + 40) {
            if (now - last > 150) last = now - 150;
            while (now >= last + 10) { game_step(); last += 10; }
            redraw = 1;
        }
        if (redraw && !game_paint(dpy, s, 0)) return 1;
    }
}

int main(void)
{
    struct desktop_surface *window;
    int input;
    if (geteuid() != DESKTOP_UID || desktop_attach(&window, &input) != 1) {
        fputs("Open svga-game from the YDE applications menu.\n", stderr);
        return 2;
    }
    int fd = open(USHERB_3D_DEVICE, O_RDWR | O_CLOEXEC);
    struct fb3d_texture caps = {0};
    if (fd < 0 || ioctl(fd, USHERB_FB_3D_TEX, &caps)) {
        int error = errno;
        if (fd >= 0) close(fd);
        fputs("svga-game textured rendering unavailable\n", stderr);
        return error == EOPNOTSUPP || error == ENODEV || error == ENOENT ? 77 : 1;
    }
    close(fd);
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
        fputs("svga-game unavailable\n", stderr);
        return 1;
    }
    const EGLint request[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                              EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                              EGL_DEPTH_SIZE, 24, EGL_NONE};
    const EGLint api[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLConfig cfg;
    EGLint count;
    int result = 1;
    if (eglBindAPI(EGL_OPENGL_ES_API) &&
        eglChooseConfig(dpy, request, &cfg, 1, &count) && count) {
        EGLSurface surface = eglCreateWindowSurface(
            dpy, cfg, (EGLNativeWindowType)(uintptr_t)window, NULL);
        EGLContext context = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, api);
        if (surface != EGL_NO_SURFACE && context != EGL_NO_CONTEXT &&
            eglMakeCurrent(dpy, surface, surface, context)) {
            result = game_loop(dpy, surface, input);
            glDeleteTextures(1, &game_texture);
            eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        if (surface != EGL_NO_SURFACE) eglDestroySurface(dpy, surface);
        if (context != EGL_NO_CONTEXT) eglDestroyContext(dpy, context);
    }
    eglTerminate(dpy);
    close(input);
    munmap(window, sizeof *window);
    if (result) fputs("svga-game failed to verify or present an SVGA3D frame\n", stderr);
    return result;
}
