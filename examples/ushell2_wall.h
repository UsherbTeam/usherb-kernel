/* SPDX-License-Identifier: GPL-2.0-only */
/* Decoded only when entering the second theme. Fill the canvas with a
   centered crop at the selected resolution, preserving the landscape ratio. */
#ifndef USHELL2_WALL_H
#define USHELL2_WALL_H
#include <png.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static void ushell2_wall(uint32_t *dst, int w, int h)
{
    png_image img = {.version = PNG_IMAGE_VERSION};
    uint32_t *src = NULL;
    if (png_image_begin_read_from_file(&img, "/usr/share/usherb/ushell2.png") &&
        img.width && img.height && img.width <= 4096 && img.height <= 4096) {
        img.format = PNG_FORMAT_BGRA;
        src = malloc(PNG_IMAGE_SIZE(img));
        if (src && !png_image_finish_read(&img, NULL, src, 0, NULL)) {
            free(src);
            src = NULL;
        }
    }
    const int width = img.width, height = img.height;
    png_image_free(&img);
    if (!src) {
        fputs("ushell2: wallpaper unavailable\n", stderr);
        for (int i = 0; i < w*h; ++i) dst[i] = 0x312055;
        return;
    }
    int sx = (width << 16) / w, sy = (height << 16) / h;
    int step = sx < sy ? sx : sy;
    int x0 = ((width << 16) - step*w + step) / 2;
    int y0 = ((height << 16) - step*h + step) / 2;
    for (int y = 0; y < h; ++y) {
        unsigned v = (y0 + step*y) >> 16;
        for (int x = 0; x < w; ++x) {
            unsigned u = (x0 + step*x) >> 16;
            dst[y*w+x] = src[v*width+u] & 0x00ffffff;
        }
    }
    free(src);
}
#endif
