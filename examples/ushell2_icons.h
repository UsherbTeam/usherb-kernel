/* SPDX-License-Identifier: GPL-2.0-only */
/* Use the original YDE font for internal commands. PNGs are the upstream
 * assets supplied by the distribution and application packages. */
#ifndef USHERB_USHELL2_ICONS_H
#define USHERB_USHELL2_ICONS_H
#include <png.h>

enum { U2I_MAX = 30 };
static const char *const u2_pngs[] = {
    "dolphin", "kate", "konsole", "firefox", "steam", "qt",
    "mousepad", "galculator", "xterm", "geany"
};

struct u2_png {
    int size;
    uint32_t argb[U2I_MAX*U2I_MAX];
};

/* Area average in premultiplied alpha. Blend against the actual pixels of
 * the card or title bar only at paint time, including transparent edges. */
static int u2_read_png(struct u2_png *out, const char *name, int size)
{
    char path[96];
    snprintf(path, sizeof path, "/usr/share/usherb/icons/%s.png", name);
    png_image img = {.version = PNG_IMAGE_VERSION};
    if (!png_image_begin_read_from_file(&img, path)) return 0;
    int side = img.width;
    if (img.width != img.height || !img.width || img.width > 256) {
        png_image_free(&img);
        return 0;
    }
    img.format = PNG_FORMAT_BGRA;
    uint32_t *pixels = malloc(PNG_IMAGE_SIZE(img));
    int ok = pixels && png_image_finish_read(&img, NULL, pixels, 0, NULL);
    png_image_free(&img);
    if (!ok) { free(pixels); return 0; }

    for (int j = 0; j < size; ++j) {
        int y0 = j*side, y1 = y0+side;
        for (int i = 0; i < size; ++i) {
            unsigned long a = 0, r = 0, g = 0, b = 0;
            int x0 = i*side, x1 = x0+side;
            for (int y = y0/size; y*size < y1; ++y) {
                int h = ((y+1)*size < y1 ? (y+1)*size : y1) - (y*size > y0 ? y*size : y0);
                for (int x = x0/size; x*size < x1; ++x) {
                    int w = ((x+1)*size < x1 ? (x+1)*size : x1) - (x*size > x0 ? x*size : x0);
                    uint32_t c = pixels[y*side+x];
                    unsigned weight = (c>>24)*w*h;
                    a += weight;
                    r += ((c>>16)&255)*weight;
                    g += ((c>>8)&255)*weight;
                    b += (c&255)*weight;
                }
            }
            unsigned alpha = (a+side*side/2)/(side*side);
            out->argb[j*size+i] = a ? (alpha<<24) | ((r/a)<<16) | ((g/a)<<8) | (b/a) : 0;
        }
    }
    free(pixels);
    out->size = size;
    return 1;
}

static void u2_app_icon(int x, int y, int size, int scope, int slot, int selected)
{
    /* Title and launcher sizes differ. Cache both, independent of z-order. */
    static struct u2_png cache[2][COUNT(u2_pngs)];
    if (size <= 0 || size > U2I_MAX) return;
    if (scope != MENU_MAIN) {
#ifdef NATIVE_DESKTOP
        if (scope == MENU_LINUX && slot == LOCAL_APPS + NATIVE_BEACON) {
            /* Beacon Lights, second turn: caught, lit and waiting. */
            static const uint32_t colors[] = {0xffb938, 0x49dcca, 0x243756};
            int pitch = size/3, edge = (pitch-1)/2, cy = y+size/2;
            box(x, y, size, size, size/5, 0x0d1b32, 255);
            box(x+size/2-pitch, cy, 2*pitch, 1, 0, 0x243756, 255);
            for (int i = 0; i < 3; ++i) {
                int cx = x+size/2+(i-1)*pitch;
                box(cx-edge, cy-edge, edge*2+1, edge*2+1, 0, colors[i], 255);
                if (edge < 2) continue;
                box(cx-edge+1, cy-edge+1, edge*2-1, edge*2-1, 0, 0x0d1b32, 255);
                for (int j = 0; j <= edge-2; ++j)
                    box(cx-j, cy-edge+2+j, 2*j+1, (edge-2-j)*2+1, 0, colors[i], 255);
                box(cx-edge+1, cy+edge+2, edge*2-1, 1, 0, i ? 0x243756 : colors[i], 255);
            }
            return;
        }
#endif
        const char *name = scope == MENU_QT ? "qt" : linux_names[slot-LOCAL_APPS];
        if (!strcmp(name, "qt6widgets") || !strcmp(name, "qtplot")) name = "qt";
#ifdef NATIVE_DESKTOP
        if (slot >= LOCAL_APPS + LINUX_BUILTINS) name = "qt";
#endif
        for (int i = 0; i < COUNT(u2_pngs); ++i) {
            if (strcmp(name, u2_pngs[i])) continue;
            struct u2_png *icon = &cache[size == 20][i];
            if (icon->size < 0) break;
            if (icon->size != size && !u2_read_png(icon, name, size)) {
                icon->size = -1;
                fprintf(stderr, "ushell2: missing package icon %s\n", name);
                break;
            }
            for (int j = 0; j < size; ++j)
                for (int k = 0; k < size; ++k) {
                    uint32_t c = icon->argb[j*size+k];
                    put(x+k, y+j, c&0xffffff, c>>24);
                }
            return;
        }
    }
    /* A program without a brand asset uses its original UDE menu glyph. */
    int which = scope == MENU_MAIN ? slot : scope == MENU_QT ? QT_ITEM : LINUX_ITEM;
    unsigned cp = items[which].icon;
    const struct glyph *g = glyph(cp, 0);
    letter(x+(size-g->w)/2, y+(size-FONT_H)/2, cp, selected ? ACCENT : MUTED, 0);
}
#endif
