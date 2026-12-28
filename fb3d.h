/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_FB3D_H
#define USHERB_FB3D_H
#include <stdint.h>

/* The render node only exists on VMware SVGA II and requires an existing
 * display owner. It cannot change video modes, map or read scanout. */
#define USHERB_3D_DEVICE "/dev/usherb3d"

/* _IOWR('U', 2, struct fb3d_frame), on an O_RDWR render fd or writable /dev/fb0.
 * Zero triangles queries capabilities only. Success on a nonempty frame
 * means that a device fence and the hidden depth test both passed. */
#define USHERB_FB_3D 0xc0285502u
#define FB3D_EDGE 256u
#define FB3D_BYTES (4u * FB3D_EDGE * FB3D_EDGE)
#define FB3D_TRIANGLES 64u

struct fb3d_vertex {
    int32_t x, y, z; /* x, y in [-1024,1024], y up. z in [0,1024], near=0 */
    uint32_t rgb;    /* 0x00RRGGBB */
};

struct fb3d_frame {
    uint32_t count, background;
    uint64_t vertices; /* user pointer to 3 * count vertices */
    uint64_t pixels;   /* user pointer to FB3D_BYTES of packed BGRX output */
    uint32_t caps, fifo_caps, hw_version, fence; /* outputs */
};

_Static_assert(sizeof(struct fb3d_frame) == 40 && sizeof(struct fb3d_vertex) == 16,
               "Usherb 3D request");
#endif
