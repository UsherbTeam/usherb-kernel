/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional uShell 2 appearance for YDE. The prompt, command history and
 * window stack belong to YDE and remain live across theme changes. */
enum {
    U2_BAR = 22, U2_WIDTH = 490, U2_HEIGHT = 386, U2_CELL = 6, U2_LINE = 15,
    U2_DESKS = 5, U2_SLOT = 22, U2_ACTIONS = 5,
    U2_GRAPHITE = 0x17161b, U2_WHITE = 0xf3eeeb, U2_ACTIVE = 0x68676e,
    U2_RIM = 0x66e4d4, U2_PINK = 0xffc1cd, U2_SAND = 0xffd497,
    U2_GLASS = 0x100b1e, U2_ALPHA = 157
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

static int u2_tick(void)
{
    unsigned long now = u2_millis();
    int changed = 0;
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

/* USHERB, drawn as six original 11x15 pixel letters with stepped corners. */
static void u2_wordmark(int x, int y)
{
    static const unsigned short letters[6][15] = {
        {0x707,0x707,0x707,0x707,0x707,0x707,0x707,0x707,0x707,0x707,0x707,0x707,0x7ff,0x3fe,0x1fc},
        {0x1ff,0x3ff,0x7ff,0x700,0x700,0x700,0x7fc,0x3fe,0x1ff,0x007,0x007,0x007,0x7ff,0x7fe,0x7fc},
        {0x707,0x707,0x707,0x707,0x707,0x707,0x7ff,0x7ff,0x7ff,0x707,0x707,0x707,0x707,0x707,0x707},
        {0x7ff,0x7ff,0x7ff,0x700,0x700,0x700,0x7fc,0x7fc,0x7fc,0x700,0x700,0x700,0x7ff,0x7ff,0x7ff},
        {0x7fc,0x7fe,0x7ff,0x707,0x707,0x707,0x7ff,0x7fe,0x7fc,0x738,0x71c,0x70e,0x707,0x707,0x707},
        {0x7fc,0x7fe,0x7ff,0x707,0x707,0x707,0x7fe,0x7fc,0x7fe,0x707,0x707,0x707,0x7ff,0x7fe,0x7fc}
    };
    for (int i = 0; i < 6; ++i)
        for (int row = 0; row < 15; ++row)
            for (int k = 0; k < 11; ++k)
                if (letters[i][row] & (0x400 >> k))
                    box(x+i*78+k*6, y+row*6, 6, 6, 0, U2_SAND, 255);
}

static void u2_terminal(const struct win *w, int focused)
{
    int x = w->x, y = w->y;
    uint32_t edge = u2_flash ? U2_WHITE : focused ? U2_RIM : 0x507e80;
    box(x+1, y+1, w->w-2, w->h-2, 0, U2_GLASS, U2_ALPHA);
    for (int i = 0; i < 5; ++i) {
        uint32_t color = i ? 0x090714 : edge;
        int a = i ? 114 / i : 255;
        box(x+i, y+i, w->w-2*i, 1, 0, color, a);
        box(x+i, y+w->h-i-1, w->w-2*i, 1, 0, color, a);
        box(x+i, y+i+1, 1, w->h-2*i-2, 0, color, a);
        box(x+w->w-i-1, y+i+1, 1, w->h-2*i-2, 0, color, a);
    }
    x += 17;
    if (lines == 1 && !col && !nhist && !busy && shell_pid > 0) {
        u2_wordmark(x, y+22);
        u2_string(x, y+134, about[1], COLS, U2_PINK);
        u2_text(x, y+149, L"F1 меню   F3 приложения   F8 классическая тема", U2_PINK);
        u2_text(x, y+164, L"Ctrl+Alt+1-5  рабочие столы", U2_PINK);
        y += 194;
    } else {
        int end = lines - back;
        if (!back && !col) --end;
        int start = end > 22 ? end - 22 : 0;
        y += 16;
        for (int j = start; j < end; ++j, y += U2_LINE)
            u2_text(x, y, scroll[j], U2_PINK);
    }

    if (!busy) {
        int length = strlen(cwd);
        const char *tail = length > 33 ? cwd+length-33 : cwd;
        while ((*tail & 0xc0) == 0x80) ++tail;
        x = u2_string(x, y, tail, 33, U2_PINK);
        x = u2_text(x, y, L" $ ", U2_PINK);
    } else x = u2_text(x, y, L"> ", U2_PINK);
    int room = (w->x+w->w-17-x)/U2_CELL - 1;
    x = u2_text(x, y, input + (ilen > room ? ilen-room : 0), U2_WHITE);
    if (focused && u2_blink) box(x, y+1, U2_CELL, 12, 0, U2_PINK, 255);
}

static void u2_icon(int x, int id)
{
    /* Open ring, leave session, network command, visual bell, theme. */
    static const unsigned short icons[][11] = {
        {0x0f8,0x1fc,0x306,0x600,0x600,0x600,0x603,0x603,0x306,0x1fc,0x0f8},
        {0x020,0x020,0x124,0x222,0x421,0x421,0x401,0x222,0x104,0x0f8,0x000},
        {0x070,0x050,0x070,0x020,0x1fc,0x104,0x104,0x38e,0x28a,0x38e,0x000},
        {0x020,0x070,0x088,0x104,0x104,0x104,0x104,0x202,0x3fe,0x000,0x070},
        {0x070,0x272,0x3fe,0x18c,0x707,0x707,0x707,0x18c,0x3fe,0x272,0x070}
    };
    for (int j = 0; j < 11; ++j)
        for (int i = 0; i < 11; ++i)
            if (icons[id][j] & (0x400 >> i)) put(x+i, 5+j, U2_WHITE, 255);
}

static int u2_action(void)
{
    int first = W - U2_ACTIONS * U2_SLOT;
    return my < U2_BAR && mx >= first ? (mx-first)/U2_SLOT : -1;
}

static void u2_panel(void)
{
    box(0, 0, W, U2_BAR, 0, U2_GRAPHITE, 255);
    u2_icon(7, 0);
    for (int i = 0; i < U2_DESKS; ++i) {
        int x = 28 + i*20;
        if (i == u2_desk) box(x+2, 3, 16, 16, 4, U2_ACTIVE, 255);
        else u2_letter(x+7, 4, '1'+i, U2_WHITE, 1);
    }
    int x = (W - 7*(int)strlen(u2_time))/2;
    for (int i = 0; u2_time[i]; ++i, x += 7)
        u2_letter(x, 4, u2_time[i], U2_WHITE, 1);
    int action = u2_action();
    x = W-U2_SLOT*U2_ACTIONS;
    for (int i = 0; i < U2_ACTIONS; ++i, x += U2_SLOT) {
        if (action == i) box(x+1, 1, 20, 20, 4, 0x38363f, 255);
        if (i == 1) u2_text(x+5, 4, russian ? L"RU" : L"EN", U2_WHITE);
        else u2_icon(x+5, i ? i : 1);
        if (i == 3 && !u2_bell)
            for (int k = 0; k < 11; ++k) put(x+5+k, 15-k, U2_PINK, 255);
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
        box(left, U2_BAR+3, width, 21, 3, U2_GRAPHITE, 245);
        u2_text(left+6, U2_BAR+7, hints[action], U2_WHITE);
    }
}
