/* SPDX-License-Identifier: GPL-2.0-only */
/* Yaherb DE: drawing primitives, font and keyboard layouts. */
#include <linux/input.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#include "yde_font.h"

enum { W = 800, H = 600, BAR = 34, TITLE = 36 };
#define ACCENT 0x7c9cff
#define TEXT   0xe8eaf2
#define MUTED  0x8b90a5
#define PANEL  0x1b1d27
#define COUNT(a) (int)(sizeof(a) / sizeof((a)[0]))

static uint32_t pix[W * H], wall[W * H];
static uint32_t mix(uint32_t dst, uint32_t src, unsigned a)
{
    uint32_t r = (((src >> 16) & 255) * a + ((dst >> 16) & 255) * (255 - a)) / 255;
    uint32_t g = (((src >> 8) & 255) * a + ((dst >> 8) & 255) * (255 - a)) / 255;
    uint32_t b = ((src & 255) * a + (dst & 255) * (255 - a)) / 255;
    return r << 16 | g << 8 | b;
}

static void put(int x, int y, uint32_t c, unsigned a)
{
    if (x < 0 || y < 0 || x >= W || y >= H || !a) return;
    uint32_t *p = &pix[y * W + x];
    *p = a == 255 ? c : mix(*p, c, a);
}

/* Rounded rectangle, 4x4 samples per corner pixel. */
static void box(int x, int y, int w, int h, int r, uint32_t c, unsigned a)
{
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i) {
            int cx = i < r ? i : i >= w - r ? w - 1 - i : r;
            int cy = j < r ? j : j >= h - r ? h - 1 - j : r;
            int n = 16;
            if (cx < r && cy < r) {
                n = 0;
                for (int s = 0; s < 16; ++s) {
                    int ex = r * 8 - (cx * 8 + 1 + (s % 4) * 2);
                    int ey = r * 8 - (cy * 8 + 1 + (s / 4) * 2);
                    n += ex * ex + ey * ey <= r * r * 64;
                }
            }
            put(x + i, y + j, c, a * n / 16);
        }
}

static void shadow(int x, int y, int w, int h)
{
    for (int i = 10; i > 0; i -= 2)
        box(x - i, y - i + 6, w + 2 * i, h + 2 * i, 12 + i, 0, 16);
}

static const struct glyph *glyph(unsigned cp, int bold)
{
    const struct glyph *g = bold ? bold_glyphs : regular_glyphs;
    int n = bold ? COUNT(bold_glyphs) : COUNT(regular_glyphs);
    for (int i = 0; i < n; ++i)
        if (g[i].cp == cp) return &g[i];
    return &g['?' - 32];
}

static int letter(int x, int y, unsigned cp, uint32_t c, int bold)
{
    const struct glyph *g = glyph(cp, bold);
    const unsigned char *bits = (bold ? bold_bits : regular_bits) + g->offset;
    for (int j = 0; j < FONT_H; ++j)
        for (int i = 0; i < g->w; ++i)
            put(x + i, y + j, c, bits[j * g->w + i]);
    return g->w;
}

static void text(int x, int y, const wchar_t *s, uint32_t c, int bold)
{
    while (*s) x += letter(x, y, *s++, c, bold);
}

/* US and ЙЦУКЕН layouts by physical key position. */
static wchar_t typed(unsigned code, int russian, int shift)
{
    static const struct { unsigned first; const wchar_t *us, *US, *ru, *RU; } rows[] = {
        { KEY_1, L"1234567890-=", L"!@#$%^&*()_+", L"1234567890-=", L"!\"№;%:?*()_+" },
        { KEY_Q, L"qwertyuiop[]", L"QWERTYUIOP{}", L"йцукенгшщзхъ", L"ЙЦУКЕНГШЩЗХЪ" },
        { KEY_A, L"asdfghjkl;'`", L"ASDFGHJKL:\"~", L"фывапролджэё", L"ФЫВАПРОЛДЖЭЁ" },
        { KEY_BACKSLASH, L"\\zxcvbnm,./", L"|ZXCVBNM<>?", L"\\ячсмитьбю.", L"/ЯЧСМИТЬБЮ," },
    };
    if (code == KEY_SPACE) return ' ';
    for (int i = 0; i < COUNT(rows); ++i) {
        const wchar_t *s = russian ? (shift ? rows[i].RU : rows[i].ru)
                                   : (shift ? rows[i].US : rows[i].us);
        if (code >= rows[i].first && code - rows[i].first < wcslen(s))
            return s[code - rows[i].first];
    }
    return 0;
}

