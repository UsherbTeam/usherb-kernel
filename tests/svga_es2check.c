/* SPDX-License-Identifier: GPL-2.0-only */
/* Link this runner twice. Mesa provides an independent software reference
 * on the build host. The guest links only the explicit Usherb X11 adapter.
 * Use the original application's functions, including its GLSL sources,
 * matrix math and draw calls. Drive two frames without a keyboard. */
#define GL_GLEXT_PROTOTYPES 1
#define main mesa_es2tri_main
#include "vendor/mesa-demos/es2tri.c"
#undef main
#include <stdint.h>
#include <unistd.h>
#ifndef USHERB_MESA_REFERENCE
#include <GLES2/gl2ext.h>
#include "../desktop.h"
extern uint32_t usherb_svga_last_fence(void);
#ifdef USHERB_MOCK_IOCTL
extern void svga_adapter_checks(void);
#endif
#endif

enum { SIDE = 300 };
struct sample { int x, y, red, green, blue; };

/* GLES lower-left coordinates. At (112.5,100.5) the unrotated
 * triangle has barycentric weights 0.665, 0.165 and 0.170. The
 * mirrored locations must swap between background and vertex colors. */
static const struct sample points[] = {
    {  8,  12, 102, 102, 102}, {112, 100, 170,  42,  43},
    {187, 100,  42, 170,  43}, {150, 190,  28,  30, 196},
    {187, 199, 102, 102, 102}, {112, 199, 102, 102, 102}
};
enum { SAMPLES = sizeof points / sizeof points[0] };

static int verify_frame(Display *x, Window win, EGLDisplay d, EGLSurface s,
                        int rotated, uint32_t *previous)
{
    GLubyte rgb[SAMPLES][4] = {{0}};
    view_rotx = rotated ? 180 : 0;
    draw();
    if (glGetError() != GL_NO_ERROR) return 0;
    for (int i = 0; i < SAMPLES; ++i) {
        const struct sample *p = &points[i];
        int col = rotated ? SIDE - 1 - p->x : p->x;
        int row = rotated ? SIDE - 1 - p->y : p->y;
        glReadPixels(col, row, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgb[i]);
        if (glGetError() != GL_NO_ERROR || abs(rgb[i][0] - p->red) > 6 ||
            abs(rgb[i][1] - p->green) > 6 || abs(rgb[i][2] - p->blue) > 6) {
            fprintf(stderr, "es2tri framebuffer mismatch frame=%d sample=%d\n", rotated, i);
            return 0;
        }
    }
#ifndef USHERB_MESA_REFERENCE
    uint32_t fence = usherb_svga_last_fence();
    if (!fence || fence == *previous) return 0;
    *previous = fence;
    /* Check a packed full-frame transfer at a nonzero byte offset. */
    GLuint pbo = 0;
    GLsizeiptr length = 4 * SIDE * SIDE;
    glGenBuffers(1, &pbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER_NV, pbo);
    glBufferData(GL_PIXEL_PACK_BUFFER_NV, length + 8, NULL, GL_STREAM_DRAW);
    glReadPixels(0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, (void *)(uintptr_t)4);
    if (!pbo || glGetError() != GL_NO_ERROR) return 0;
    const GLubyte *bytes = glMapBufferRangeEXT(GL_PIXEL_PACK_BUFFER_NV, 4, length,
                                               GL_MAP_READ_BIT_EXT);
    if (!bytes) return 0;
    int match = 1;
    for (int i = 0; i < SAMPLES; ++i) {
        int col = rotated ? SIDE - 1 - points[i].x : points[i].x;
        int row = rotated ? SIDE - 1 - points[i].y : points[i].y;
        if (memcmp(bytes + 4 * (row * SIDE + col), rgb[i], 4)) match = 0;
    }
    if (!glUnmapBufferOES(GL_PIXEL_PACK_BUFFER_NV) || !match) return 0;
    glBindBuffer(GL_PIXEL_PACK_BUFFER_NV, 0);
    glDeleteBuffers(1, &pbo);
    if (glGetError() != GL_NO_ERROR || usherb_svga_last_fence() != fence) return 0;
#else
    (void)previous;
#endif
    if (!eglSwapBuffers(d, s)) return 0;
    XSync(x, False);
    XImage *snapshot = XGetImage(x, win, 0, 0, SIDE, SIDE, AllPlanes, ZPixmap);
    if (!snapshot) return 0;
    int delivered = 1;
    for (int i = 0; i < SAMPLES; ++i) {
        int col = rotated ? SIDE - 1 - points[i].x : points[i].x;
        int row = rotated ? SIDE - 1 - points[i].y : points[i].y;
        unsigned long want = (rgb[i][0] << 16) | (rgb[i][1] << 8) | rgb[i][2];
        if ((XGetPixel(snapshot, col, SIDE - 1 - row) & 0xffffff) != want) delivered = 0;
    }
    XDestroyImage(snapshot);
    return delivered;
}

int main(int argc, char **argv)
{
    if (argc != 2 || strcmp(argv[1], "--verify")) return 2;
#if !defined(USHERB_MESA_REFERENCE) && !defined(USHERB_MOCK_IOCTL)
    const char *display = getenv("DISPLAY");
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID || !display || strcmp(display, ":1"))
        return 2;
#endif
    Display *x = XOpenDisplay(NULL);
    if (!x) return 1;
    EGLDisplay d = eglGetDisplay(x);
    if (!d || !eglInitialize(d, NULL, NULL)) {
        XCloseDisplay(x);
        fputs("es2tri EGL initialization unavailable\n", stderr);
        return 77;
    }
    Window win;
    EGLContext ctx;
    EGLSurface s;
    make_x_window(x, d, "es2tri verification", 0, 0, SIDE, SIDE, &win, &ctx, &s);
    XMapWindow(x, win);
    XSync(x, False);
    int ok = eglMakeCurrent(d, s, s, ctx);
    uint32_t fence = 0;
    if (ok) {
        init();
        reshape(SIDE, SIDE);
#ifdef USHERB_MOCK_IOCTL
        svga_adapter_checks();
#endif
        ok = glGetError() == GL_NO_ERROR && verify_frame(x, win, d, s, 0, &fence) &&
             verify_frame(x, win, d, s, 1, &fence);
    }
    ok &= eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    ok &= eglDestroyContext(d, ctx);
    ok &= eglDestroySurface(d, s);
    ok &= eglTerminate(d);
    XDestroyWindow(x, win);
    XCloseDisplay(x);
    if (!ok) {
        fputs("es2tri readback or X11 delivery failed\n", stderr);
        return 1;
    }
#ifdef USHERB_MESA_REFERENCE
    puts("es2tri Mesa software reference framebuffer and X11 pixels OK");
#elif defined(USHERB_MOCK_IOCTL)
    puts("es2tri mock ioctl, shader rejection, PBO bounds and X11 pixels OK");
#else
    printf("es2tri SVGA3D framebuffer, pixel-pack buffer and X11 pixels OK frames=2 fence=%u\n",
           fence);
#endif
    return 0;
}
