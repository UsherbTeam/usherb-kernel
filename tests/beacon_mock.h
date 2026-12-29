/* SPDX-License-Identifier: GPL-2.0-only */
/* Linux CI only. Build the actual supervisor against a software model.
 * Never open a render node or call the guest launcher from either test. */
#ifndef USHERB_BEACON_MOCK_H
#define USHERB_BEACON_MOCK_H
#include <assert.h>
#include <sys/ioctl.h>

static int mock_ioctl(int fd, unsigned long op, void *arg);
#define ioctl mock_ioctl
#define main host_launcher_main
#include "valve_wine_gdi.c"
#undef main
#undef ioctl

enum { MOCK_FD = 117 };
enum { GOOD, IO_ERROR, NO_FENCE, OLD_FENCE, BAD_COLOR, BAD_FACET, NO_DEPTH };
static int fault;
static unsigned sequence;

/* Sample the submitted flat triangles using their actual geometry
 * and depth, independently of the expected board colors. */
static int64_t edge(struct fb3d_clip_vertex a, struct fb3d_clip_vertex b, int x, int y)
{
    return (int64_t)(b.x - a.x) * (y - a.y) - (int64_t)(b.y - a.y) * (x - a.x);
}

static uint32_t sample(const struct fb3d_frame_size *r, int col, int row)
{
    int x = (2 * col + 1 - BEACON_WIDTH) * 65536 / BEACON_WIDTH;
    int y = (BEACON_HEIGHT - 2 * row - 1) * 65536 / BEACON_HEIGHT;
    const struct fb3d_clip_vertex *v = (void *)(uintptr_t)r->frame.vertices;
    int depth = 65536;
    uint32_t color = r->frame.background;
    for (unsigned i = 0; i < r->frame.count; ++i, v += 3) {
        assert(v[0].rgb == v[1].rgb && v[1].rgb == v[2].rgb);
        assert(v[0].w == 65536 && v[1].w == 65536 && v[2].w == 65536);
        int64_t a = edge(v[1], v[2], x, y), b = edge(v[2], v[0], x, y);
        int64_t c = edge(v[0], v[1], x, y);
        if (!((a >= 0 && b >= 0 && c >= 0) || (a <= 0 && b <= 0 && c <= 0))) continue;
        assert(a + b + c);
        int z = (int)((a * v[0].z + b * v[1].z + c * v[2].z) / (a + b + c));
        if (z < depth || fault == NO_DEPTH) {
            depth = z;
            color = v[0].rgb;
        }
    }
    return 0xff000000u | color;
}

static int mock_ioctl(int fd, unsigned long op, void *arg)
{
    struct fb3d_frame_size *r = arg;
    assert(fd == MOCK_FD && op == USHERB_FB_3D_SIZE);
    assert(r->width == 320 && r->height == 192 && !r->frame.fence);
    assert(r->frame.count == 50 && r->frame.background == 0x0d1b32);
    if (fault == IO_ERROR) return -1;
    uint32_t *p = (void *)(uintptr_t)r->frame.pixels;
    assert(!p[0] && !p[96 * 320 + 64]);
    /* The real PE also copies a patch around the current center with
     * BitBlt. Supply a complete DIB, including the sloped faces. */
    for (int y = 0; y < BEACON_HEIGHT; ++y)
        for (int x = 0; x < BEACON_WIDTH; ++x)
            p[y * BEACON_WIDTH + x] = sample(r, x, y);
    if (fault == BAD_COLOR) p[96 * 320 + 64] ^= 1;
    if (fault == BAD_FACET) p[99 * 320 + 78] ^= 1;
    if (fault != NO_FENCE) r->frame.fence = fault == OLD_FENCE ? sequence : ++sequence;
    return 0;
}

#endif
