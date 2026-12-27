/* SPDX-License-Identifier: GPL-2.0-only */
#include "framebuffer.h"
#include "display.h"

static volatile uint32_t *pixels;

int framebuffer_begin(void) {
    if (display_acquire() != 0)
        return -1;

    pixels = (volatile uint32_t *)display_pixels();

    if (!pixels) {
        display_release();
        return -1;
    }

    return 0;
}

void framebuffer_end(void) {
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

    for (int py = y; py < y + height; py++) {
        for (int px = x; px < x + width; px++) {
            framebuffer_pixel(px, py, color);
        }
    }
}