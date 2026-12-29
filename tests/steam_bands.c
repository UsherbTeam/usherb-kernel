/* SPDX-License-Identifier: GPL-2.0-only */
/* Independent row / run tests. There is no client, display or account here. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../examples/desktop_surface.h"
#include "steam_layout.inc"

static void uniform(uint32_t rgb, int expected)
{
    uint32_t strip[196];
    for (int i = 0; i < 196; ++i) strip[i] = rgb;
    strip[74] = 0xffffff; /* caret */
    assert((int)login_strip(strip, 196) == expected);
}

int main(void)
{
    uniform(0x0e141b, ROW_FIELD);
    uniform(0xff131b25, ROW_FIELD);
    uniform(0x32353c, ROW_LIGHT);
    uniform(0x393c44, ROW_LIGHT);
    uniform(0x212328, ROW_FLAT);
    uniform(0x06bfff, ROW_BLUE);
    uint32_t strip[196];
    for (int i = 0; i < 196; ++i)
        strip[i] = (i >= 74 && i < 122) ? 0xffffff :
                   (20u << 16) | ((110u - i / 7u) << 8) | 148u;
    assert(login_strip(strip, 196) == ROW_BUTTON);
    unsigned char rows[440] = {0};
    for (int palette = ROW_FIELD; palette <= ROW_LIGHT; ++palette) {
        memset(rows, 0, sizeof rows);
        memset(rows + 266, ROW_BUTTON, 44);
        memset(rows + 161, palette, 40);
        assert(!login_geometry(rows, 440, 700));
        memset(rows + 93, palette, 40);
        assert(login_geometry(rows, 440, 700));
        memset(rows + 93, palette == ROW_FIELD ? ROW_LIGHT : ROW_FIELD, 40);
        assert(!login_geometry(rows, 440, 700));
        memset(rows + 93, palette, 40);
        memset(rows + 266, ROW_BLUE, 44);
        assert(!login_geometry(rows, 440, 700));
        memset(rows + 20, ROW_BUTTON, 44);
        assert(!login_geometry(rows, 440, 700));
    }
    static struct desktop_surface empty;
    assert(!login_layout(&empty, 50, 80, 700, 440, 0));
    assert(!login_layout(&empty, 101, 80, 700, 440, 0));
    assert(!login_layout(&empty, -1, 0, 700, 440, 0));
    puts("Steam palette, gradient, spacing and invalid strip checks OK");
    return 0;
}
