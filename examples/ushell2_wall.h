/* SPDX-License-Identifier: GPL-2.0-only */
/* Decoded only when entering the second theme. Fill the canvas with a
   crop at the selected resolution, keeping the crest clear of the panel. */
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
        for (int i = 0; i < w*h; ++i) dst[i] = 0;
        return;
    }
    int sx = (width << 16) / w, sy = (height << 16) / h;
    int step = sx < sy ? sx : sy;
    int x0 = ((width << 16) - step*w + step) / 2 - 32768;
    int y0 = ((height << 16) - step*h) / 5 + step/2 - 32768;
    /* Use the luminance of the monochrome ink. Bilinear sampling keeps
     * fine lines connected at fractional zoom. Cache once per theme. */
    for (int i = 0; i < width*height; ++i) {
        uint32_t v = src[i];
        unsigned l = ((v & 255) + 2*((v>>8)&255) + ((v>>16)&255)) / 4;
        src[i] = l < 5 ? 0 : l;
    }
    for (int y = 0; y < h; ++y) {
        int v = y0 + step*y;
        if (v < 0) v = 0;
        int b = v>>16, d = b+(b+1 < height), t = (v>>8)&255;
        for (int x = 0; x < w; ++x) {
            int u = x0 + step*x;
            if (u < 0) u = 0;
            int a = u>>16, c = a+(a+1 < width), f = (u>>8)&255;
            int p = src[b*width+a]*(256-f) + src[b*width+c]*f;
            int q = src[d*width+a]*(256-f) + src[d*width+c]*f;
            dst[y*w+x] = 0x010101u * ((p*(256-t) + q*t)>>16);
        }
    }
    free(src);
}
#endif
