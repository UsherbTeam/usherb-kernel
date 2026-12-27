/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_FB_DRAW_H
#define USHERB_FB_DRAW_H

#include <stdint.h>

/* Usherb extension on a writable /dev/fb0 fd. _IOW('U', 1, struct fb_draw_op).
 * Coordinates are signed, the top left is (0,0), color is 0x00RRGGBB. */
#define USHERB_FB_DRAW 0x40185501u
enum { USHERB_FB_CLEAR = 1, USHERB_FB_PIXEL, USHERB_FB_RECT };
struct fb_draw_op {
    uint32_t op, color;
    int32_t x, y, width, height;
};
_Static_assert(sizeof(struct fb_draw_op) == 24, "Usherb framebuffer request");

#endif
