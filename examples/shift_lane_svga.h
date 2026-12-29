/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional direct SVGA3D renderer for the X11 version of Shift Lane.
 * Only the render node is opened, including inside the guest Steam Runtime.
 * Xlib owns presentation. The game has no access to the display framebuffer. */
#ifndef USHERB_SHIFT_LANE_SVGA_H
#define USHERB_SHIFT_LANE_SVGA_H
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include "shift_lane.h"
#include "svga_clip.h"

static struct {
    int fd;
    XImage *image;
    GC gc;
    uint32_t fence;
    uint32_t atlas[FB3D_TEX_BYTES / 4];
    struct fb3d_tex_vertex vertices[3 * FB3D_TEX_TRIANGLES];
} lane_device = {.fd = -1};

static void lane_device_close(Display *d)
{
    if (lane_device.gc) XFreeGC(d, lane_device.gc);
    if (lane_device.image) XDestroyImage(lane_device.image);
    if (lane_device.fd >= 0) close(lane_device.fd);
    lane_device.fd = -1;
    lane_device.image = NULL;
    lane_device.gc = NULL;
    lane_device.fence = 0;
}

/* 1 permits trying a frame, 0 selects system EGL, -1 reports a broken
 * device. Never mask a failed submission or a quarantined GPU as success. */
static int lane_device_probe(void)
{
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID) return 0;
    int fd = open(USHERB_3D_DEVICE, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return errno == ENOENT || errno == ENODEV || errno == ENXIO ||
               errno == EACCES || errno == EPERM || errno == EROFS ? 0 : -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != ((240u << 8) | 1)) {
        close(fd);
        return -1;
    }
    struct fb3d_texture query = {0};
    int rc = ioctl(fd, USHERB_FB_3D_TEX, &query);
    if (rc || query.view.frame.fence || query.diagnostics.reason != FB3D_ELIGIBLE) {
        int unsupported = rc == -1 && (errno == EOPNOTSUPP || errno == ENODEV);
        close(fd);
        return unsupported ? 0 : -1;
    }
    GLubyte rgba[64][64][4];
    game_atlas_pixels(rgba);
    for (unsigned y = 0; y < 64; ++y)
        for (unsigned x = 0; x < 64; ++x) {
            const GLubyte *c = rgba[y][x];
            lane_device.atlas[64 * y + x] = (c[0] << 16) | (c[1] << 8) | c[2];
        }
    lane_device.fd = fd;
    return 1;
}

static int lane_ximage_layout(const XImage *image)
{
    return image && image->format == ZPixmap && image->depth == 24 &&
           image->byte_order == LSBFirst && image->bits_per_pixel == 32 &&
           image->width == DESKTOP_W && image->height == DESKTOP_H &&
           image->bytes_per_line == 4 * DESKTOP_W &&
           image->red_mask == 0xff0000 && image->green_mask == 0xff00 &&
           image->blue_mask == 0xff;
}

static int lane_device_window(Display *d, Window w, const XWindowAttributes *attr)
{
    if (attr->depth != 24 || attr->visual->class != TrueColor ||
        attr->width != DESKTOP_W || attr->height != DESKTOP_H) return 0;
    lane_device.image = XCreateImage(d, attr->visual, 24, ZPixmap, 0, NULL,
                                     DESKTOP_W, DESKTOP_H, 32, 0);
    if (!lane_ximage_layout(lane_device.image)) return 0;
    /* XDestroyImage owns this allocation. BGRX arrives top row first. */
    lane_device.image->data = calloc(DESKTOP_H, DESKTOP_W * 4);
    if (!lane_device.image->data) return 0;
    lane_device.gc = XCreateGC(d, w, 0, NULL);
    return lane_device.gc != NULL;
}

static int lane_device_paint(Display *d, Window w)
{
    game_count = game_overflow = 0;
    game_scene_mesh();
    unsigned scenery = game_count;
    game_hud_mesh();
    if (game_overflow || !game_count || game_count % 3 ||
        game_count > 3 * FB3D_TEX_TRIANGLES) return 0;
    for (unsigned i = 0; i < game_count; ++i) {
        const struct game_vertex *v = game_mesh + i;
        struct fb3d_tex_vertex *out = lane_device.vertices + i;
        const float xyz[3] = {v->p.x, v->p.y, v->p.z};
        if (!svga_clip_vertex(&out->clip, xyz, v->color,
                              i < scenery ? game_lens : game_ortho, 1) ||
            !(v->uv[0] >= 0 && v->uv[0] <= 1 && v->uv[1] >= 0 && v->uv[1] <= 1))
            return 0;
        out->u = clip_fixed(v->uv[0]);
        out->v = clip_fixed(v->uv[1]);
    }
    uint32_t *pixels = (void *)lane_device.image->data;
    uint32_t *stripe = pixels + 22 * DESKTOP_W;
    stripe[27] = stripe[35] = 0; /* a stale image cannot verify this frame */
    struct fb3d_texture tex = {
        .view = {.width = DESKTOP_W, .height = DESKTOP_H,
                 .frame = {.count = game_count / 3, .background = svga_color(game_background),
                           .vertices = (uintptr_t)lane_device.vertices, .pixels = (uintptr_t)pixels}},
        .texels = (uintptr_t)lane_device.atlas, .tex_width = 64, .tex_height = 64
    };
    if (ioctl(lane_device.fd, USHERB_FB_3D_TEX, &tex) || !tex.view.frame.fence ||
        tex.view.frame.fence == lane_device.fence ||
        stripe[27] != 0xff2d2d2d || stripe[35] != 0xffffffff ||
        (pixels[146 * DESKTOP_W + 150] == 0xff49ffda) != (race.mode != GAME_RUN))
        return 0;
    lane_device.fence = tex.view.frame.fence;
    XPutImage(d, w, lane_device.gc, lane_device.image, 0, 0, 0, 0, DESKTOP_W, DESKTOP_H);
    XFlush(d);
    return 1;
}

#endif
