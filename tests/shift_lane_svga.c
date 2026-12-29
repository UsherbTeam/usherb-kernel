/* SPDX-License-Identifier: GPL-2.0-only */
/* Host contract test. Real X11 presentation, synthetic ioctl replies.
 * No graphics device, privileged descriptor or GPU is used here. */
#define _GNU_SOURCE
#include <assert.h>
#include <string.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include "../examples/shift_lane.h"

enum response {
    OK_FRAME, ABSENT, DENIED, READONLY, WRONG_NODE, NO_TEXTURE, BROKEN, BAD_QUERY,
    DRAW_ERROR, FENCE_MISSING, FENCE_STALE, WRONG_STRIPE, WRONG_PANEL, SKIP_WRITE
};
static enum response response;
static unsigned opens, closes, draws, sequence;
static uid_t uid = DESKTOP_UID;

static int test_open(const char *path, int flags)
{
    assert(!strcmp(path, "/dev/usherb3d"));
    assert(flags == (O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    if (response == ABSENT || response == DENIED || response == READONLY) {
        errno = response == ABSENT ? ENOENT : response == READONLY ? EROFS : EACCES;
        return -1;
    }
    ++opens;
    return 123;
}

static int test_stat(int fd, struct stat *st)
{
    assert(fd == 123);
    *st = (struct stat){.st_mode = response == WRONG_NODE ? S_IFREG : S_IFCHR,
                        .st_rdev = (240u << 8) | 1u};
    return 0;
}

static int test_close(int fd)
{
    assert(fd == 123 && closes < opens);
    ++closes;
    return 0;
}

static int test_ioctl(int fd, unsigned long request, struct fb3d_texture *q)
{
    assert(fd == 123 && request == USHERB_FB_3D_TEX);
    struct fb3d_frame *f = &q->view.frame;
    assert(!f->fence);
    if (!f->count) {
        assert(!f->vertices && !f->pixels && !q->texels);
        if (response == NO_TEXTURE || response == BROKEN) {
            errno = response == NO_TEXTURE ? EOPNOTSUPP : EIO;
            return -1;
        }
        q->diagnostics.reason = FB3D_ELIGIBLE;
        if (response == BAD_QUERY) f->fence = 1;
        return 0;
    }
    ++draws;
    assert(q->view.width == 800 && q->view.height == 600);
    assert(q->tex_width == 64 && q->tex_height == 64);
    assert(f->count >= 300 && f->count <= FB3D_TEX_TRIANGLES);
    assert(f->background == 0x0e0a25 && f->count * 3 == game_count);
    const uint32_t *atlas = (const void *)(uintptr_t)q->texels;
    assert(atlas[32] == 0x2d2d2d && atlas[36] == 0xffffff);
    const struct fb3d_tex_vertex *v = (const void *)(uintptr_t)f->vertices;
    assert(v[0].clip.w == 64 * 65536 && v[0].clip.rgb == 0x130f3d);
    int hud = 0;
    for (unsigned i = 0; i < 3 * f->count; ++i) {
        assert(v[i].clip.w > 0 && v[i].clip.w <= FB3D_CLIP_LIMIT);
        assert((unsigned)v[i].u <= 65536 && (unsigned)v[i].v <= 65536);
        if (v[i].clip.w == 65536 && !v[i].clip.z && v[i].clip.rgb == 0x0d102c)
            hud = 1;
    }
    assert(hud);
    uint32_t *p = (void *)(uintptr_t)f->pixels;
    assert(!p[22 * 800 + 27] && !p[22 * 800 + 35]);
    if (response == DRAW_ERROR) { errno = EIO; return -1; }
    if (response != FENCE_STALE && response != FENCE_MISSING) ++sequence;
    if (response != FENCE_MISSING) f->fence = sequence;
    if (response == SKIP_WRITE) return 0;
    p[0] = 0xff001100 + draws;
    p[22 * 800 + 27] = response == WRONG_STRIPE ? 0xff777777 : 0xff2d2d2d;
    p[22 * 800 + 35] = 0xffffffff;
    int panel = (race.mode != GAME_RUN) != (response == WRONG_PANEL);
    p[146 * 800 + 150] = panel ? 0xff49ffda : 0xff000000;
    return 0;
}

/* Replace the render descriptor only. Xlib and the window are real. */
#define open test_open
#define fstat test_stat
#define close test_close
#define ioctl test_ioctl
#define getuid() uid
#define geteuid() uid
#include "../examples/shift_lane_svga.h"
#undef geteuid
#undef getuid
#undef ioctl
#undef close
#undef fstat
#undef open

#define main shift_lane_main
#include "../examples/shift-lane.c"
#undef main

static unsigned long corner(Display *d, Window w)
{
    XImage *img = XGetImage(d, w, 0, 0, 1, 1, AllPlanes, ZPixmap);
    assert(img);
    unsigned long color = XGetPixel(img, 0, 0) & 0xffffff;
    XDestroyImage(img);
    return color;
}

int main(void)
{
    uid = 0;
    assert(!lane_device_probe() && !opens);
    uid = DESKTOP_UID;
    for (response = ABSENT; response <= BAD_QUERY; ++response) {
        int fallback = response == ABSENT || response == DENIED ||
                       response == READONLY || response == NO_TEXTURE;
        assert(lane_device_probe() == (fallback ? 0 : -1));
        assert(lane_device.fd < 0 && opens == closes && !draws);
    }
    response = OK_FRAME;
    assert(lane_device_probe() == 1 && lane_device.fd == 123);
    assert(XInitThreads());
    Display *d = XOpenDisplay(NULL);
    assert(d);
    Atom close_atom = None;
    EGLConfig cfg = NULL;
    Colormap map = None;
    Window w = open_window(d, EGL_NO_DISPLAY, &cfg, &map, &close_atom);
    XWindowAttributes attr;
    assert(w && XGetWindowAttributes(d, w, &attr) && attr.map_state == IsViewable);
    assert(lane_device_window(d, w, &attr));
    XImage bad = *lane_device.image;
    bad.byte_order = MSBFirst;
    assert(!lane_ximage_layout(&bad));
    bad = *lane_device.image;
    ++bad.bytes_per_line;
    assert(!lane_ximage_layout(&bad));
    game_reset(GAME_TITLE);
    assert(paint(d, w, EGL_NO_DISPLAY, EGL_NO_SURFACE, 1));
    assert(shown(d, w, 1) && corner(d, w) == 0x1101 && lane_device.fence == 1);
    for (response = DRAW_ERROR; response <= SKIP_WRITE; ++response) {
        assert(!lane_device_paint(d, w));
        assert(lane_device.fence == 1 && corner(d, w) == 0x1101);
    }
    response = OK_FRAME;
    press(KEY_SPACE);
    press(KEY_LEFT);
    for (unsigned i = 0; i < 180; ++i) game_step();
    assert(race.mode == GAME_RUN && race.lane == -1 && race.score == 1);
    assert(paint(d, w, EGL_NO_DISPLAY, EGL_NO_SURFACE, 1) && shown(d, w, 0));
    assert(corner(d, w) == 0x1100 + draws && lane_device.fence > 1);
    press(KEY_SPACE);
    assert(race.mode == GAME_PAUSE);
    assert(paint(d, w, EGL_NO_DISPLAY, EGL_NO_SURFACE, 1) && shown(d, w, 1));
    lane_device_close(d);
    assert(lane_device.fd < 0 && !lane_device.image && !lane_device.gc && opens == closes);
    XDestroyWindow(d, w);
    XFreeColormap(d, map);
    XCloseDisplay(d);
    puts("Shift Lane mocked render ioctl, XImage pixel delivery and failure isolation passed");
    return 0;
}
