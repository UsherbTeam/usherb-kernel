/* SPDX-License-Identifier: GPL-2.0-only */
#include "framebuffer.h"
#include "display.h"

_Static_assert(FB_STRIDE == FB_WIDTH * sizeof(uint32_t), "32-bit packed pixels");
static volatile uint32_t *pixels;

int framebuffer_begin(void) {
    if (pixels || display_acquire() != 0)
        return -1;

    pixels = (volatile uint32_t *)display_pixels();

    if (!pixels) {
        display_release();
        return -1;
    }

    return 0;
}

void framebuffer_end(void) {
    if (!pixels)
        return;
    pixels = 0;
    display_release();
}

void framebuffer_clear(uint32_t color) {
    if (!pixels)
        return;

    int count = display_width() * display_height();
    for (int i = 0; i < count; i++)
        pixels[i] = color;
    display_damage(0, 0, display_width(), display_height());
}

void framebuffer_pixel(int x, int y, uint32_t color) {
    if (!pixels)
        return;

    int stride = display_width();
    if (x < 0 || x >= stride || y < 0 || y >= display_height())
        return;

    pixels[y * stride + x] = color;
    display_damage(x, y, 1, 1);
}

void framebuffer_rect(int x, int y, int width, int height, uint32_t color) {
    if (!pixels || width <= 0 || height <= 0)
        return;

    /* Clip before iterating. A guest may pass INT_MAX as either extent. */
    int64_t right = (int64_t)x + width;
    int64_t bottom = (int64_t)y + height;
    int stride = display_width(), rows = display_height();
    if (right > stride) right = stride;
    if (bottom > rows) bottom = rows;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (right <= x || bottom <= y) return;
    for (int py = y; py < bottom; ++py)
        for (int px = x; px < right; ++px)
            pixels[py * stride + px] = color;
    display_damage(x, y, right - x, bottom - y);
}
