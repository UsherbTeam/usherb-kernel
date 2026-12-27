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

    for (int i = 0; i < FB_WIDTH * FB_HEIGHT; i++)
        pixels[i] = color;
}

void framebuffer_pixel(int x, int y, uint32_t color) {
    if (!pixels)
        return;

    if (x < 0 || x >= FB_WIDTH || y < 0 || y >= FB_HEIGHT)
        return;

    pixels[y * FB_WIDTH + x] = color;
}

void framebuffer_rect(int x, int y, int width, int height, uint32_t color) {
    if (!pixels || width <= 0 || height <= 0)
        return;

    /* Clip before iterating. A guest may pass INT_MAX as either extent. */
    int64_t right = (int64_t)x + width;
    int64_t bottom = (int64_t)y + height;
    if (right > FB_WIDTH) right = FB_WIDTH;
    if (bottom > FB_HEIGHT) bottom = FB_HEIGHT;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    for (int py = y; py < bottom; ++py)
        for (int px = x; px < right; ++px)
            pixels[py * FB_WIDTH + px] = color;
}
