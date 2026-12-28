/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional uShell 2 appearance for YDE. The prompt, command history and
 * window stack belong to YDE and remain live across theme changes. */
#include <sched.h>
#include <sys/sysinfo.h>

enum {
    U2_BAR = 22, U2_WIDTH = 490, U2_HEIGHT = 386, U2_CELL = 6, U2_LINE = 15,
    U2_DESKS = 5, U2_DESK_X = 136, U2_DESK_STEP = 20,
    U2_MENU_W = 76, U2_LEFT_SLOT = 28, U2_SLOT = 30, U2_ACTIONS = 5,
    U2_GRAPHITE = 0x000000, U2_WHITE = 0xffffff, U2_ACTIVE = U2_WHITE,
    U2_RIM = 0x9a9a9a, U2_DIM = 0xb5b5b5, U2_RED = 0xff6969,
    U2_GLASS = 0x111111, U2_ALPHA = 206
};
static char u2_time[24];
static int u2_flash, u2_blink = 1;
static unsigned long u2_next, u2_quiet;
static struct win u2_alternate;

static unsigned long u2_millis(void)
{
    struct timespec ts = {0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000UL + ts.tv_nsec / 1000000;
}

/* Usherb exposes its allocatable memory pool, not all physical RAM.
 * Sample the CPU mask and pool together, never on a pointer repaint. */
static int u2_cpus, u2_used = -1;
static int u2_counters(unsigned long now)
{
    static unsigned long next;
    if (now < next) return 0;
    next = now + 5000;
    cpu_set_t mask;
    CPU_ZERO(&mask);
    int cpus = sched_getaffinity(0, sizeof mask, &mask) ? 0 : CPU_COUNT(&mask);
    struct sysinfo info;
    int used = -1;
    if (!sysinfo(&info) && info.totalram && info.freeram <= info.totalram)
        used = ((info.totalram - info.freeram) * 100 + info.totalram / 2) / info.totalram;
    if (cpus == u2_cpus && used == u2_used) return 0;
    u2_cpus = cpus;
    u2_used = used;
    return 1;
}

static int u2_tick(void)
{
    unsigned long now = u2_millis();
    int changed = u2_counters(now);
    if (u2_ring) {
        u2_ring = 0;
        u2_flash = 1;
        u2_quiet = now + 180;
        changed = 1;
    } else if (u2_flash && now >= u2_quiet) {
        u2_flash = 0;
        changed = 1;
    }
    if (!u2_next || now >= u2_next) {
        u2_blink = !u2_next || !u2_blink;
        u2_next = now + 540;
        if (!menu && top_win() == TERM) changed = 1;
    }
    return changed;
}

/* Resample the existing monospace coverage masks from 9x20 to 6x13.
 * Each output sample covers 1.5 input pixels along each axis. */
static void u2_letter(int x, int y, unsigned cp, uint32_t ink, int bold)
{
    const struct glyph *g = glyph(cp, bold);
    const unsigned char *bits = (bold ? bold_bits : regular_bits) + g->offset;
    for (int j = 0; j < 13; ++j) {
        const unsigned char *row = bits + (j*3/2)*g->w;
        unsigned wy = 2 - (j & 1);
        for (int i = 0; i < U2_CELL; ++i) {
            unsigned k = i*3/2, wx = 2 - (i & 1);
            if (k + 1 >= g->w) continue;
            unsigned a = row[k]*wx + row[k+1]*(3-wx);
            unsigned b = row[k+g->w]*wx + row[k+g->w+1]*(3-wx);
            unsigned coverage = (a*wy + b*(3-wy) + 3) / 7;
            if (coverage) put(x+i, y+j, ink, coverage > 255 ? 255 : coverage);
        }
    }
}

static int u2_text(int x, int y, const wchar_t *s, uint32_t ink)
{
    while (*s) {
        u2_letter(x, y, *s++, ink, 0);
        x += U2_CELL;
    }
    return x;
}

static int u2_string(int x, int y, const char *s, int cols, uint32_t ink)
{
    int n = strlen(s);
    for (int i = 0; i < n && cols > 0; --cols) {
        wchar_t cp;
        i += decode(s+i, n-i, &cp);
        u2_letter(x, y, cp, ink, 0);
        x += U2_CELL;
    }
    return x;
}

/* One-pixel outline over a rounded translucent fill. A second opaque box
 * underneath would lose the wallpaper (or another window) in the centre. */
static void u2_outline(int x, int y, int w, int h, int r, uint32_t color)
{
    box(x+r, y, w-2*r, 1, 0, color, 255);
    box(x+r, y+h-1, w-2*r, 1, 0, color, 255);
    box(x, y+r, 1, h-2*r, 0, color, 255);
    box(x+w-1, y+r, 1, h-2*r, 0, color, 255);
    for (int j = 0; j < r; ++j)
        for (int i = 0; i < r; ++i) {
            unsigned n = 0;
            for (int s = 0; s < 16; ++s) {
                int dx = (r-i)*8 - 1 - s%4*2;
                int dy = (r-j)*8 - 1 - s/4*2;
                int d = dx*dx + dy*dy;
                n += d <= r*r*64 && d > (r-1)*(r-1)*64;
            }
            unsigned a = n * 255 / 16;
            put(x+i, y+j, color, a);
            put(x+w-1-i, y+j, color, a);
            put(x+i, y+h-1-j, color, a);
            put(x+w-1-i, y+h-1-j, color, a);
        }
}

static void u2_wordmark(int x, int y)
{
    letter(x, y, 0xf120, U2_WHITE, 0);
    text(x+30, y, L"Терминал", U2_WHITE, 1);
}

static void u2_terminal(const struct win *w, int focused)
{
    int x = w->x, y = w->y;
    uint32_t edge = u2_flash ? U2_WHITE : focused ? U2_RIM : 0x505050;
    box(x, y, w->w, w->h, 12, U2_GLASS, U2_ALPHA);
    u2_outline(x, y, w->w, w->h, 12, edge);
    x += 17;
    if (lines == 1 && !col && !nhist && !busy && shell_pid > 0) {
        u2_wordmark(x, y+52);
        u2_string(x, y+82, about[1], COLS, U2_DIM);
        box(x, y+111, w->w-34, 1, 0, U2_WHITE, 44);
        u2_text(x, y+131, L"F1 меню   F3 приложения   F8 классическая тема", U2_DIM);
        u2_text(x, y+151, L"Ctrl+Alt+1-5  рабочие столы", U2_DIM);
        y += 194;
    } else {
        int end = lines - back;
        if (!back && !col) --end;
        int start = end > 22 ? end - 22 : 0;
        y += 16;
        for (int j = start; j < end; ++j, y += U2_LINE)
            u2_text(x, y, scroll[j], U2_WHITE);
    }

    if (!busy) {
        int length = strlen(cwd);
        const char *tail = length > 33 ? cwd+length-33 : cwd;
        while ((*tail & 0xc0) == 0x80) ++tail;
        x = u2_string(x, y, tail, 33, U2_WHITE);
        x = u2_text(x, y, L" $ ", U2_WHITE);
    } else x = u2_text(x, y, L"> ", U2_WHITE);
    int room = (w->x+w->w-17-x)/U2_CELL - 1;
    x = u2_text(x, y, input + (ilen > room ? ilen-room : 0), U2_WHITE);
    if (focused && u2_blink) box(x, y+1, U2_CELL, 12, 0, U2_WHITE, 255);
}

enum { U2_NETWORK, U2_CPU, U2_RAM, U2_SCREEN, U2_LEAF, U2_BELL, U2_CHECK };

/* Original 15x15 coverage masks. Each row packs two bits per pixel,
 * leftmost first. The network icon is a shortcut, not a radio meter. */
static void u2_icon(int x, int id)
{
    static const uint32_t icons[][15] = {
        [U2_NETWORK] = {
            0x00000000,0x00000000,0x00000000,0x001aa900,0x02ffffe0,
            0x1f9001bd,0x0d01501c,0x006ffe40,0x01f95bd0,0x00404040,
            0x000bf800,0x000e6c00,0x0001d000,0x0002e000,0x00008000
        },
        [U2_CPU] = {
            0x00208200,0x0075d740,0x02ffffe0,0x07eaaaf4,0x2f8000be,
            0x0786a4b4,0x078bf8b4,0x2f8bf8be,0x078bf8b4,0x0786a4b4,
            0x2f8000be,0x07eaaaf4,0x02ffffe0,0x0075d740,0x00208200
        },
        [U2_RAM] = {
            0x00000000,0x00000000,0x05555554,0x2ffffffe,0x2955555a,
            0x2886248a,0x29db39da,0x29db39da,0x2886248a,0x2955555a,
            0x2ffffffe,0x05db79d4,0x01d735d0,0x00411040,0x00000000
        },
        [U2_SCREEN] = {
            0x00000000,0x05555554,0x2ffffffe,0x2955555a,0x2800000a,
            0x2800000a,0x2800000a,0x2800000a,0x2800000a,0x2955555a,
            0x2ffffffe,0x0555d554,0x001ae900,0x002ffe00,0x00000000
        },
        [U2_LEAF] = {
            0x00000000,0x0e000000,0x0fe50000,0x0ebff800,0x1d056f40,
            0x1d0002c0,0x0e0b41e0,0x0b02e0e0,0x07407ca0,0x03c01fd0,
            0x01e407d0,0x007eafe0,0x000aa878,0x0000002c,0x00000004
        },
        [U2_BELL] = {
            0x00004000,0x0001d000,0x000bf800,0x003eaf00,0x00b40780,
            0x00e002c0,0x01d001d0,0x01d001d0,0x01c000d0,0x038000b0,
            0x0b9555b8,0x0bfffff8,0x00015000,0x0007f400,0x00015000
        },
        [U2_CHECK] = {
            0x00000000,0x00000000,0x00000000,0x00000000,0x00500000,
            0x00b40000,0x002c0000,0x000f0280,0x00078f40,0x0001fd00,
            0x0000b400,0x00000000,0x00000000,0x00000000,0x00000000
        }
    };
    uint32_t ink = U2_WHITE;
    if (id == U2_CHECK) {
        box(x-7, 4, 15, 15, 7, 0x66d98c, 255);
        ink = U2_GRAPHITE;
    }
    if (id == U2_BELL && !u2_bell) ink = U2_RED;
    for (int j = 0; j < 15; ++j)
        for (int i = 0; i < 15; ++i)
            put(x-7+i, 4+j, ink, ((icons[id][j] >> (2*i)) & 3) * 85);
    if (id == U2_BELL && !u2_bell)
        for (int i = -6; i <= 6; ++i) {
            put(x+i, 10-i, U2_GRAPHITE, 255);
            put(x+i, 11-i, U2_RED, 255);
        }
}

static int u2_desk_at(int x)
{
    int offset = x - U2_DESK_X;
    return offset >= 0 && offset < U2_DESKS * U2_DESK_STEP ? offset / U2_DESK_STEP : -1;
}

static int u2_menu_at(int x)
{
    return x >= 0 && x < U2_MENU_W;
}

/* Index is YDE's action number. Hit tests and painting share each slot. */
static int u2_slot(int id, int *width)
{
    static const int right[U2_ACTIONS] = { 0, 3, 0, 1, 2 };
    if (right[id]) {
        *width = U2_SLOT;
        return W - right[id] * U2_SLOT;
    }
    *width = U2_LEFT_SLOT;
    return U2_MENU_W + (id == 0 ? U2_LEFT_SLOT : 0);
}

static int u2_action(void)
{
    if (my < 0 || my >= U2_BAR) return -1;
    for (int i = 0; i < U2_ACTIONS; ++i) {
        int width, left = u2_slot(i, &width);
        if (mx >= left && mx < left + width) return i;
    }
    return -1;
}

static void u2_status(void)
{
    /* Keep the display readout and controls still as the counters change.
     * The check indicates a successful local sample, not connectivity. */
    int gap = W >= 1600 ? 22 : 14;
    int x = W - 3 * U2_SLOT - 193 - gap*4;
    char value[32];
    if (u2_cpus && u2_used >= 0) u2_icon(x, U2_CHECK);
    x += 15 + gap;
    if (u2_cpus) {
        u2_icon(x, U2_CPU);
        snprintf(value, sizeof value, "%d", u2_cpus);
        utf(x+12, 1, value, 4, U2_WHITE, 0);
    }
    x += 30 + gap;
    if (u2_used >= 0) {
        u2_icon(x, U2_RAM);
        snprintf(value, sizeof value, "%d%%", u2_used);
        utf(x+12, 1, value, 4, U2_WHITE, 0);
    }
    x += 55 + gap;
    u2_icon(x, U2_SCREEN);
    snprintf(value, sizeof value, "%dx%d", W, H);
    utf(x+12, 1, value, 9, U2_WHITE, 0);
}

static void u2_panel(void)
{
    box(0, 0, W, U2_BAR, 0, U2_GRAPHITE, 255);
    text(11, 1, L"Usherb", U2_WHITE, 0);
    for (int i = 0; i < U2_DESKS; ++i) {
        int cx = U2_DESK_X + i*U2_DESK_STEP + U2_DESK_STEP/2;
        if (i == u2_desk) box(cx-5, 10, 10, 3, 1, U2_ACTIVE, 255);
        else box(cx-2, 9, 4, 4, 2, 0x727272, 255);
    }
    int x = (W - CELL*(int)strlen(u2_time))/2;
    utf(x, 1, u2_time, 5, U2_WHITE, 0);
    u2_status();

    int action = u2_action();
    for (int id = 0; id < U2_ACTIONS; ++id) {
        int width, left = u2_slot(id, &width);
        int cx = left + width/2;
        if (action == id) box(left+2, 1, width-4, 20, 6, 0x292929, 255);
        switch (id) {
        case 0: letter(cx-10, 1, 0xf011, U2_RED, 0); break;
        case 1: text(cx-CELL, 1, russian ? L"RU" : L"EN", U2_WHITE, 0); break;
        case 2: u2_icon(cx, U2_NETWORK); break;
        case 3: u2_icon(cx, U2_BELL); break;
        case 4: u2_icon(cx, U2_LEAF); break;
        }
    }
    if (action >= 0 && !menu && drag < 0) {
        const wchar_t *hints[] = {
            L"Выйти в консоль", L"Раскладка   F2", L"Сеть   net status",
            u2_bell ? L"Визуальный сигнал вкл" : L"Визуальный сигнал выкл",
            L"Тема YDE   F8"
        };
        int width = 12 + U2_CELL * (int)wcslen(hints[action]);
        int left = mx - width/2;
        if (left > W-width-4) left = W-width-4;
        if (left < 4) left = 4;
        box(left, U2_BAR+3, width, 21, 5, U2_GLASS, 245);
        u2_outline(left, U2_BAR+3, width, 21, 5, 0x595959);
        u2_text(left+6, U2_BAR+7, hints[action], U2_WHITE);
    }
}
