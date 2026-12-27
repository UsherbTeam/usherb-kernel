/* SPDX-License-Identifier: GPL-2.0-only */
/* Usherb shell: drawing and interaction. No system calls here, so the same
 * code can later live inside the Wayland compositor. */
#include <linux/input.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#include "ushell_font.h"

enum { W = 800, H = 600, BAR = 34, TITLE = 36, NOTE_MAX = 600 };
enum { NOTES, ABOUT, APPS };
enum { ACT_NONE, ACT_WINDOWS, ACT_PLOT, ACT_EXIT };

#define ACCENT 0x7c9cff
#define TEXT   0xe8eaf2
#define MUTED  0x8b90a5
#define PANEL  0x1b1d27

struct win { int open, x, y, w, h; };

struct ui {
    struct win win[APPS];
    int order[APPS];              /* bottom to top */
    int mx, my, drag, dx, dy;
    int menu, sel, russian, shift;
    wchar_t note[NOTE_MAX + 1];
    int len;
    char clock[6];
    char about[4][64];
    uint32_t wall[W * H], pix[W * H];
};

static const wchar_t *const items[] = {
    L"Заметки", L"О системе", L"Окна Wayland", L"График Qt", L"Выйти в консоль"
};
enum { ITEMS = 5, MENU_W = 300, MENU_X = (W - MENU_W) / 2, MENU_Y = 160,
       ROW = 44, MENU_H = ITEMS * ROW + 16 };

static uint32_t mix(uint32_t dst, uint32_t src, unsigned a)
{
    uint32_t r = (((src >> 16) & 255) * a + ((dst >> 16) & 255) * (255 - a)) / 255;
    uint32_t g = (((src >> 8) & 255) * a + ((dst >> 8) & 255) * (255 - a)) / 255;
    uint32_t b = ((src & 255) * a + (dst & 255) * (255 - a)) / 255;
    return r << 16 | g << 8 | b;
}

static void put(struct ui *u, int x, int y, uint32_t c, unsigned a)
{
    if (x < 0 || y < 0 || x >= W || y >= H || !a) return;
    uint32_t *p = &u->pix[y * W + x];
    *p = a == 255 ? c : mix(*p, c, a);
}

/* Rounded rectangle, 4x4 samples per corner pixel. */
static void box(struct ui *u, int x, int y, int w, int h, int r, uint32_t c, unsigned a)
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
            put(u, x + i, y + j, c, a * n / 16);
        }
}

static void shadow(struct ui *u, int x, int y, int w, int h)
{
    for (int i = 10; i > 0; i -= 2)
        box(u, x - i, y - i + 6, w + 2 * i, h + 2 * i, 12 + i, 0, 16);
}

static const struct glyph *find_glyph(const struct glyph *g, int n, unsigned cp)
{
    for (int i = 0; i < n; ++i)
        if (g[i].cp == cp) return &g[i];
    return &g['?' - 32];
}

#define COUNT(a) (int)(sizeof(a) / sizeof((a)[0]))
static const struct glyph *glyph(unsigned cp, int bold)
{
    return bold ? find_glyph(bold_glyphs, COUNT(bold_glyphs), cp)
                : find_glyph(regular_glyphs, COUNT(regular_glyphs), cp);
}

static int letter(struct ui *u, int x, int y, unsigned cp, uint32_t c, int bold)
{
    const struct glyph *g = glyph(cp, bold);
    const unsigned char *bits = (bold ? bold_bits : regular_bits) + g->offset;
    for (int j = 0; j < FONT_H; ++j)
        for (int i = 0; i < g->w; ++i)
            put(u, x + i, y + j, c, bits[j * g->w + i]);
    return g->adv;
}

static int width(const wchar_t *s, int bold)
{
    int n = 0;
    while (*s) n += glyph(*s++, bold)->adv;
    return n;
}

static void text(struct ui *u, int x, int y, const wchar_t *s, uint32_t c, int bold)
{
    while (*s) x += letter(u, x, y, *s++, c, bold);
}

static void ascii(struct ui *u, int x, int y, const char *s, uint32_t c, int bold)
{
    while (*s) x += letter(u, x, y, (unsigned char)*s++, c, bold);
}

static void ui_init(struct ui *u)
{
    memset(u, 0, sizeof *u);
    u->mx = W / 2; u->my = H / 2; u->drag = -1;
    u->win[NOTES] = (struct win){ 0, 90, 100, 420, 300 };
    u->win[ABOUT] = (struct win){ 0, 330, 210, 380, 210 };
    for (int i = 0; i < APPS; ++i) u->order[i] = i;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            uint32_t c = mix(0x151826, 0x0b0c12, y * 255 / H);
            int ex = (x - 620) / 2, ey = (y - 90) / 2, d = ex * ex + ey * ey;
            if (d < 40000) c = mix(c, 0x3b3f8f, (40000 - d) / 320);
            ex = (x - 130) / 2; ey = (y - 560) / 2; d = ex * ex + ey * ey;
            if (d < 30000) c = mix(c, 0x1f6f78, (30000 - d) / 300);
            u->wall[y * W + x] = c;
        }
}

static void raise_win(struct ui *u, int id)
{
    int i = 0;
    while (u->order[i] != id) ++i;
    for (; i < APPS - 1; ++i) u->order[i] = u->order[i + 1];
    u->order[APPS - 1] = id;
    u->win[id].open = 1;
}

static int top_win(const struct ui *u)
{
    for (int i = APPS - 1; i >= 0; --i)
        if (u->win[u->order[i]].open) return u->order[i];
    return -1;
}

static void draw_notes(struct ui *u, const struct win *w, int focused)
{
    int x = w->x + 18, y = w->y + TITLE + 12;
    int right = w->x + w->w - 18, bottom = w->y + w->h - FONT_H - 8;
    if (!u->len) text(u, x + 4, y, L"Начните печатать…", MUTED, 0);
    for (int i = 0; i < u->len; ++i) {
        wchar_t c = u->note[i];
        if (c == '\n' || x + glyph(c, 0)->adv > right) { x = w->x + 18; y += 22; }
        if (y > bottom) return;
        if (c != '\n') x += letter(u, x, y, c, TEXT, 0);
    }
    if (focused && y <= bottom) box(u, x + 1, y + 2, 2, 16, 0, ACCENT, 255);
}

static void draw_window(struct ui *u, int id, int focused)
{
    const struct win *w = &u->win[id];
    shadow(u, w->x, w->y, w->w, w->h);
    box(u, w->x - 1, w->y - 1, w->w + 2, w->h + 2, 13, focused ? 0x4a5175 : 0x2a2d3b, 255);
    box(u, w->x, w->y, w->w, w->h, 12, PANEL, 255);
    text(u, w->x + 18, w->y + 9, items[id], focused ? TEXT : MUTED, 1);
    box(u, w->x + w->w - 28, w->y + 12, 12, 12, 6, focused ? 0xff6b81 : 0x4a4d5e, 255);
    box(u, w->x + 1, w->y + TITLE, w->w - 2, 1, 0, 0x2a2d3b, 255);
    if (id == NOTES) draw_notes(u, w, focused);
    else
        for (int i = 0; i < 4; ++i)
            ascii(u, w->x + 22, w->y + TITLE + 18 + i * 34, u->about[i], i ? TEXT : ACCENT, !i);
}

static void draw_cursor(struct ui *u)
{
    static const char *const shape[] = {
        "#", "##", "#o#", "#oo#", "#ooo#", "#oooo#", "#ooooo#", "#oooooo#",
        "#ooooooo#", "#oooo####", "#oo#o#", "#o# #o#", "##  #o#", "     ##"
    };
    for (int j = 0; j < COUNT(shape); ++j)
        for (int i = 0; shape[j][i]; ++i)
            if (shape[j][i] != ' ')
                put(u, u->mx + i, u->my + j, shape[j][i] == '#' ? 0x0b0c12 : 0xffffff, 255);
}

static void ui_draw(struct ui *u)
{
    memcpy(u->pix, u->wall, sizeof u->pix);
    int top = top_win(u);
    if (top < 0 && !u->menu) {
        const wchar_t *hint = L"F1 — меню приложений";
        text(u, (W - width(hint, 0)) / 2, H - 48, hint, MUTED, 0);
    }
    for (int i = 0; i < APPS; ++i)
        if (u->win[u->order[i]].open)
            draw_window(u, u->order[i], u->order[i] == top && !u->menu);

    box(u, 0, 0, W, BAR, 0, 0x0d0e15, 205);
    if (u->menu) box(u, 8, 5, 92, 24, 8, 0xffffff, 28);
    box(u, 18, 12, 10, 10, 3, ACCENT, 255);
    text(u, 36, 7, L"Usherb", TEXT, 1);
    ascii(u, W / 2 - 20, 7, u->clock, TEXT, 1);
    box(u, W - 52, 6, 40, 22, 7, 0xffffff, 24);
    text(u, W - 42, 7, u->russian ? L"RU" : L"EN", TEXT, 1);

    if (u->menu) {
        box(u, 0, BAR, W, H - BAR, 0, 0, 90);
        shadow(u, MENU_X, MENU_Y, MENU_W, MENU_H);
        box(u, MENU_X, MENU_Y, MENU_W, MENU_H, 14, PANEL, 250);
        for (int i = 0; i < ITEMS; ++i) {
            int y = MENU_Y + 8 + i * ROW;
            if (i == u->sel) box(u, MENU_X + 8, y, MENU_W - 16, ROW - 4, 10, ACCENT, 56);
            box(u, MENU_X + 22, y + 16, 8, 8, 4, i == u->sel ? ACCENT : 0x4a4d5e, 255);
            text(u, MENU_X + 44, y + 10, items[i], TEXT, 0);
        }
    }
    draw_cursor(u);
}

static int choose(struct ui *u, int i)
{
    u->menu = 0;
    if (i == 0) raise_win(u, NOTES);
    else if (i == 1) raise_win(u, ABOUT);
    else return i == 2 ? ACT_WINDOWS : i == 3 ? ACT_PLOT : ACT_EXIT;
    return ACT_NONE;
}

static int inside(const struct ui *u, int x, int y, int w, int h)
{
    return u->mx >= x && u->mx < x + w && u->my >= y && u->my < y + h;
}

static int click(struct ui *u)
{
    if (inside(u, 0, 0, 108, BAR)) { u->menu = !u->menu; u->sel = 0; return ACT_NONE; }
    if (inside(u, W - 56, 0, 56, BAR)) { u->russian = !u->russian; return ACT_NONE; }
    if (u->menu) {
        for (int i = 0; i < ITEMS; ++i)
            if (inside(u, MENU_X, MENU_Y + 8 + i * ROW, MENU_W, ROW)) return choose(u, i);
        u->menu = 0;
        return ACT_NONE;
    }
    for (int i = APPS - 1; i >= 0; --i) {
        int id = u->order[i];
        struct win *w = &u->win[id];
        if (!w->open || !inside(u, w->x, w->y, w->w, w->h)) continue;
        raise_win(u, id);
        if (inside(u, w->x + w->w - 36, w->y + 4, 28, 28)) w->open = 0;
        else if (u->my < w->y + TITLE) { u->drag = id; u->dx = u->mx - w->x; u->dy = u->my - w->y; }
        break;
    }
    return ACT_NONE;
}

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void ui_move(struct ui *u, int dx, int dy)
{
    u->mx = clamp(u->mx + dx, 0, W - 1);
    u->my = clamp(u->my + dy, 0, H - 1);
    if (u->drag >= 0) {
        struct win *w = &u->win[u->drag];
        w->x = clamp(u->mx - u->dx, 0, W - w->w);
        w->y = clamp(u->my - u->dy, BAR, H - w->h);
    }
    if (u->menu)
        for (int i = 0; i < ITEMS; ++i)
            if (inside(u, MENU_X, MENU_Y + 8 + i * ROW, MENU_W, ROW)) u->sel = i;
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

/* value: 1 press, 0 release, 2 repeat */
static int ui_key(struct ui *u, unsigned code, int value)
{
    static unsigned held;
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
        unsigned bit = code == KEY_LEFTSHIFT ? 1 : 2;
        held = value ? held | bit : held & ~bit;
        u->shift = held != 0;
        return ACT_NONE;
    }
    if (code == BTN_LEFT) {
        if (value == 1) return click(u);
        if (!value) u->drag = -1;
        return ACT_NONE;
    }
    if (!value) return ACT_NONE;
    if (value == 2 && (code == KEY_F1 || code == KEY_F2 || code == KEY_LEFTMETA ||
                       code == KEY_ESC || code == KEY_ENTER)) return ACT_NONE;
    if (code == KEY_F1 || code == KEY_LEFTMETA) { u->menu = !u->menu; u->sel = 0; }
    else if (code == KEY_F2) u->russian = !u->russian;
    else if (u->menu) {
        if (code == KEY_UP) u->sel = (u->sel + ITEMS - 1) % ITEMS;
        else if (code == KEY_DOWN || code == KEY_TAB) u->sel = (u->sel + 1) % ITEMS;
        else if (code == KEY_ENTER) return choose(u, u->sel);
        else if (code == KEY_ESC) u->menu = 0;
    } else if (code == KEY_ESC) {
        int id = top_win(u);
        if (id >= 0) u->win[id].open = 0;
        else { u->menu = 1; u->sel = 0; }
    } else if (code == KEY_TAB) {
        for (int i = 0; i < APPS; ++i)
            if (u->win[u->order[i]].open) { raise_win(u, u->order[i]); break; }
    } else if (top_win(u) == NOTES) {
        wchar_t c = code == KEY_ENTER ? L'\n' : typed(code, u->russian, u->shift);
        if (code == KEY_BACKSPACE) { if (u->len) --u->len; }
        else if (c && u->len < NOTE_MAX) u->note[u->len++] = c;
    }
    return ACT_NONE;
}
