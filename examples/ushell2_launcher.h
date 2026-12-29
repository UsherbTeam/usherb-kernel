/* SPDX-License-Identifier: GPL-2.0-only */
/* Search actual YDE slots and restore windows without starting a second
 * session. The view and hit tests share framebuffer coordinates. */
#ifndef USHELL2_LAUNCHER_H
#define USHELL2_LAUNCHER_H

static int choose(int i);
static int inside(int x, int y, int w, int h);

enum { U2_ROWS = 4, U2_PAGE = 2 * U2_ROWS, U2_LABEL = 40,
       U2_SURFACE = 0x1b1b1b, U2_TAB = 0x292929, U2_INK = 0xb5bdd6 };
static const wchar_t *const u2_titles[] = {
    L"Terminal", L"Files", L"Editor", L"About", L"Wayland", L"Qt Plot",
    L"Qt apps", L"Exit", L"Linux apps"
};
struct u2_result {
    int scope, index, icon;
    wchar_t label[U2_LABEL];
};
static struct u2_result u2_results[ITEMS + QT_LIMIT + LINUX_APPS + APPS];
static int u2_count, u2_windows, u2_length;
static wchar_t u2_query[64];

struct u2_layout {
    int x, y, w, h, pad, gap, left, inner, field, first, pitch, card, foot, tabs, cell;
};

static struct u2_layout u2_layout(void)
{
    int w = W * 5 / 12;
    if (w > H * 3 / 4) w = H * 3 / 4;
    if (w < 448) w = 448;
    if (w > 1024) w = 1024;
    int h = w * 3 / 4, x = (W-w)/2, y = (H-h+U2_BAR)/2;
    int pad = w*45/1000, gap = w/60, inner = w-2*pad, foot = w*106/1000;
    return (struct u2_layout){
        .x=x, .y=y, .w=w, .h=h, .pad=pad, .gap=gap, .left=x+pad, .inner=inner,
        .field=w*84/1000, .first=y+w*194/1000, .pitch=w*103/1000,
        .card=(inner-gap)/2, .foot=foot, .tabs=y+h-pad-foot, .cell=w<630 ? 9 : w/70
    };
}

static wchar_t u2_fold(wchar_t c)
{
    if (c >= L'A' && c <= L'Z') return c + L'a'-L'A';
    if (c >= L'А' && c <= L'Я') return c + L'а'-L'А';
    return c == L'Ё' ? L'ё' : c;
}

static int u2_match(const wchar_t *s)
{
    if (!u2_length) return 1;
    for (; *s; ++s) {
        int i = 0;
        while (i < u2_length && s[i] && u2_fold(s[i]) == u2_fold(u2_query[i])) ++i;
        if (i == u2_length) return 1;
    }
    return 0;
}

/* Linux and Qt markers are already validated ASCII package names. Keep the
 * catalog index separate from the window ID and never execute query text. */
static void u2_add(int scope, int index, int icon, const char *package)
{
    if (u2_count >= COUNT(u2_results)) return;
    struct u2_result *r = &u2_results[u2_count];
    r->scope = scope;
    r->index = index;
    r->icon = icon;
    if (package) {
        int n = 0;
        while (package[n] && n < U2_LABEL-1) {
            r->label[n] = (unsigned char)package[n];
            ++n;
        }
        r->label[n] = 0;
        if (!u2_match(r->label)) return;
    } else {
        if (!u2_match(u2_titles[index]) && !u2_match(items[index].label)) return;
        wcscpy(r->label, russian ? items[index].label : u2_titles[index]);
    }
    ++u2_count;
}

/* A minimized window still owns a live client. A withdrawn surface
 * belongs to a process that is finishing or replacing its toplevel. */
static int u2_switchable(int id)
{
    if (id < LOCAL_APPS) return win[id].open;
#ifdef NATIVE_DESKTOP
    if (native[id-LOCAL_APPS].withdrawn) return 0;
#endif
    return win[id].open || guest[id-LOCAL_APPS].state == YDE_CONNECTED;
}

static void u2_collect(void)
{
    u2_count = 0;
    if (u2_windows) {
        for (int j = APPS-1; j >= 0; --j) {
            int id = order[j];
            if (!u2_switchable(id)) continue;
            if (id < LOCAL_APPS) u2_add(MENU_MAIN, id, id, NULL);
            else u2_add(MENU_LINUX, id, id, linux_names[id-LOCAL_APPS]);
        }
    } else {
        if (menu == MENU_MAIN)
            for (int i = 0; i < LOCAL_APPS; ++i) u2_add(menu, i, i, NULL);
        /* F3 retains the full Linux catalog in package order, including
         * installation hints. The combined view shows installed apps. */
        if (menu != MENU_QT)
            for (int i = 0; i < linux_count; ++i) {
                int id = linux_ids[i];
                if (menu == MENU_LINUX || guest[id].installed)
                    u2_add(MENU_LINUX, i, LOCAL_APPS + id, linux_names[id]);
            }
        if (menu != MENU_LINUX)
            for (int i = 0; i < qt_count; ++i)
                u2_add(MENU_QT, i, -1, qt_apps[i]);
        if (menu == MENU_MAIN)
            for (int i = LOCAL_APPS; i < ITEMS; ++i)
                if (i != QT_ITEM && i != LINUX_ITEM) u2_add(menu, i, i, NULL);
    }
    if (sel >= u2_count) sel = u2_count ? u2_count-1 : 0;
}

static void u2_open(int scope)
{
    release_input();
    if (scope != MENU_LINUX) qt_menu();
    if (scope != MENU_QT) refresh_linux();
    menu = scope;
    u2_length = u2_windows = sel = 0;
    u2_query[0] = 0;
    u2_collect();
}

static int u2_activate(void)
{
    if (sel < 0 || sel >= u2_count) return ACT_NONE;
    struct u2_result r = u2_results[sel];
    if (u2_windows) {
        /* Do not retarget a click if a client vanished since composition. */
        if (!u2_switchable(r.index)) return ACT_NONE;
        menu = MENU_CLOSED;
        u2_desk = u2_home[r.index];
        raise_win(r.index);
        return ACT_NONE;
    }
    menu = r.scope;
    return choose(r.index);
}

/* Scale coverage, not just character spacing, for the high resolution modes. */
static void u2_label(int x, int center, const wchar_t *s, int max, int cell, uint32_t ink)
{
    int height = FONT_H * cell / CELL, y = center-height/2;
    int clipped = (int)wcslen(s) > max;
    for (int n = 0; n < max && s[n]; ++n, x += cell) {
        wchar_t ch = clipped && n >= max-3 ? L'.' : s[n];
        if (cell == CELL) {
            letter(x, y, ch, ink, 0);
            continue;
        }
        const struct glyph *g = glyph(ch, 0);
        const unsigned char *mask = regular_bits + g->offset;
        for (int j = 0; j < height; ++j) {
            int v = j*(FONT_H-1)*256/(height-1);
            int b = v/256, t = v%256, d = b+(b+1 < FONT_H);
            for (int i = 0; i < cell; ++i) {
                int u = i*(g->w-1)*256/(cell-1);
                int a = u/256, f = u%256, c = a+(a+1 < g->w);
                int p = mask[b*g->w+a]*(256-f) + mask[b*g->w+c]*f;
                int q = mask[d*g->w+a]*(256-f) + mask[d*g->w+c]*f;
                put(x+i, y+j, ink, (p*(256-t) + q*t) >> 16);
            }
        }
    }
}

static void u2_tabs(const struct u2_layout *l)
{
    int x = l->left, y = l->tabs, w = l->inner, h = l->foot;
    int half = w/2, inset = h/5, cell = l->cell;
    box(x, y, w, h, h/5, U2_SURFACE, 255);
    box(x+u2_windows*half+inset, y+inset, half-2*inset, h-2*inset,
        h/8, U2_TAB, 255);
    for (int tab = 0; tab < 2; ++tab) {
        const wchar_t *name = tab ? L"Windows" : L"Apps";
        int a = x+tab*half+(half-((int)wcslen(name)+2)*cell)/2, b = y+h/2;
        if (!tab) {
            int pitch = (cell+1)/3;
            for (int j = 0; j < 3; ++j)
                for (int i = 0; i < 3; ++i)
                    box(a+i*pitch, b-3*pitch/2+j*pitch, pitch-1, pitch-1, 0, U2_INK, 255);
        } else {
            box(a, b-cell/2, cell, cell, 0, U2_INK, 255);
            box(a+1, b-cell/2+2, cell-2, cell-3, 0, tab == u2_windows ? U2_TAB : U2_SURFACE, 255);
        }
        u2_label(a+2*cell, b, name, 12, cell, U2_INK);
    }
}

static void u2_draw_menu(void)
{
    struct u2_layout l = u2_layout();
    int cell = l.cell, r = l.w/42;
    int x = l.left+l.w/18, y = l.y+l.pad+l.field/2;
    int room = (l.inner-l.w/9)/cell;
    int skip = u2_length > room ? u2_length-room : 0;
    u2_collect();
    box(l.x, l.y, l.w, l.h, l.w/38, 0, 198);
    u2_outline(l.x, l.y, l.w, l.h, l.w/38, 0x272727);
    box(l.left, l.y+l.pad, l.inner, l.field, r, U2_SURFACE, 255);
    const wchar_t *placeholder = menu == MENU_LINUX ? L"Search Linux apps..." :
                                 menu == MENU_QT ? L"Search Qt apps..." : L"Type to search...";
    u2_label(x, y, u2_length ? u2_query+skip : placeholder, room,
             cell, u2_length ? 0xdde2f3 : 0xa2abc6);
    box(x-1+(u2_length-skip)*cell, y-cell, cell/5+1, 2*cell, 0, 0xd2dcf6, 255);

    int first = sel/U2_PAGE*U2_PAGE;
    if (!u2_count) {
        const wchar_t *message = u2_length ? L"No matches" :
            u2_windows ? L"No open windows" : L"No apps installed";
        u2_label(l.left, l.first+l.pitch/2, message, 22, cell, U2_INK);
    }
    for (int i = first; i < first+U2_PAGE && i < u2_count; ++i) {
        const struct u2_result *item = &u2_results[i];
        int h = l.pitch-l.gap, size = h/2;
        if (size > U2I_MAX) size = U2I_MAX;
        x = l.left+(i-first)/U2_ROWS*(l.card+l.gap);
        y = l.first+i%U2_ROWS*l.pitch;
        box(x, y, l.card, h, h/5, i == sel ? U2_SURFACE : 0x242424, i == sel ? 255 : 173);
        if (i == sel) u2_outline(x, y, l.card, h, h/5, 0x46474c);
        int cy = y+h/2;
        u2_app_icon(x+h/3, cy-size/2, size, item->scope, item->icon, i == sel);
        int dot = x+h+h/4, start = dot+cell*3/2;
        box(dot-1, cy-1, 3, 3, 1, U2_INK, 255);
        int end = x+l.card-cell;
        if (u2_windows) {
            wchar_t desk[] = L"1";
            desk[0] += u2_home[item->index];
            end -= 3*cell;
            box(end, cy-1, 3, 3, 1, U2_INK, 255);
            u2_label(end+cell, cy, desk, 1, cell, U2_INK);
        } else if (menu == MENU_LINUX && !guest[item->icon-LOCAL_APPS].installed) {
            end -= 2*cell;
            u2_label(end+cell/2, cy, L"+", 1, cell, 0x9197aa);
        }
#ifdef NATIVE_DESKTOP
        if (item->scope == MENU_LINUX && item->icon == LOCAL_APPS + NATIVE_PLAY) {
            unsigned app = u2_windows ? native[NATIVE_PLAY].appid : (uint32_t)play_preview;
            if (app) {
                /* No game-supplied title or icon. Keep all ten possible
                 * digits visible, including in the smallest window list. */
                wchar_t subtitle[24];
                int n = swprintf(subtitle, COUNT(subtitle), L"AppID %u", app);
                int small = cell - 2;
                if (16 * small > end-start) small = (end-start)/16;
                if (small < 6 || n <= 0 || n > 16) continue;
                u2_label(start, cy+(FONT_H*cell/CELL+2)/2, subtitle, 16, small,
                         i == sel ? 0xf0c685 : U2_INK);
                cy -= (FONT_H*small/CELL+2)/2;
            }
            if (!u2_windows) play_presented = play_preview;
        }
#endif
        const wchar_t *title = item->label;
#ifdef NATIVE_DESKTOP
        if (!u2_windows && item->scope == MENU_LINUX && item->icon == LOCAL_APPS + NATIVE_PLAY)
            title = play_online ? L"steam-play NET" : L"steam-play";
#endif
        u2_label(start, cy, title, (end-start)/cell, cell, i == sel ? 0xdce1f1 : U2_INK);
    }
    int pages = (u2_count+U2_PAGE-1)/U2_PAGE;
    if (pages > 1) {
        int page = sel/U2_PAGE;
        int bottom = l.first+U2_ROWS*l.pitch-l.gap;
        int center = (bottom+l.tabs)/2;
        int n = pages < 7 ? pages : 7;
        int base = page < 4 ? 0 : page+4 >= pages ? pages-n : page-3;
        for (int i = 0; i < n; ++i)
            box(W/2+(2*i-n+1)*cell/2-2, center-2, 4, 4, 2,
                base+i == page ? U2_INK : 0x52545a, 255);
    }
    u2_tabs(&l);
}

static int u2_card_at(const struct u2_layout *l)
{
    int first = sel/U2_PAGE*U2_PAGE;
    for (int i = first; i < first+U2_PAGE && i < u2_count; ++i)
        if (inside(l->left+(i-first)/U2_ROWS*(l->card+l->gap),
                   l->first+i%U2_ROWS*l->pitch, l->card, l->pitch-l->gap)) return i;
    return -1;
}

static void u2_tab(int tab)
{
    if (u2_windows == tab) return;
    u2_windows = tab;
    sel = 0;
    u2_collect();
}

static int u2_click(void)
{
    struct u2_layout l = u2_layout();
    int row = u2_card_at(&l);
    if (row >= 0) {
        sel = row;
        return u2_activate();
    }
    if (inside(l.left, l.tabs, l.inner, l.foot)) {
        int tab = mx >= l.left+l.inner/2;
        if (!tab && !u2_windows && menu != MENU_MAIN) u2_open(MENU_MAIN);
        else u2_tab(tab);
    } else if (!inside(l.x, l.y, l.w, l.h)) menu = MENU_CLOSED;
    return ACT_NONE;
}

static int u2_move(int wheel)
{
    struct u2_layout l = u2_layout();
    int old = sel, row = u2_card_at(&l);
    if (wheel && u2_count) sel = (sel+u2_count+(wheel > 0 ? -1 : 1))%u2_count;
    else if (row >= 0) sel = row;
    return sel != old;
}

static int u2_key(unsigned code, int value)
{
    if (code == KEY_ESC) menu = MENU_CLOSED;
    else if (code == KEY_F2 && value == 1) { russian = !russian; u2_collect(); }
    else if (code == KEY_TAB && value == 1) u2_tab(!u2_windows);
    else if ((code == KEY_ENTER || code == KEY_KPENTER) && value == 1) return u2_activate();
    else if (code == KEY_DOWN && u2_count) sel = (sel+1)%u2_count;
    else if (code == KEY_UP && u2_count) sel = (sel+u2_count-1)%u2_count;
    else if (code == KEY_RIGHT && sel+U2_ROWS < u2_count) sel += U2_ROWS;
    else if (code == KEY_LEFT && sel >= U2_ROWS) sel -= U2_ROWS;
    else if (code == KEY_HOME) sel = 0;
    else if (code == KEY_END && u2_count) sel = u2_count-1;
    else if (code == KEY_PAGEDOWN && u2_count)
        sel = sel+U2_PAGE < u2_count ? sel+U2_PAGE : u2_count-1;
    else if (code == KEY_PAGEUP) sel = sel >= U2_PAGE ? sel-U2_PAGE : 0;
    else {
        wchar_t c = ctrl ? 0 : typed(code, russian, shift);
        if (code == KEY_BACKSPACE && u2_length) --u2_length;
        else if (ctrl && code == KEY_U) u2_length = 0;
        else if (c && u2_length < COUNT(u2_query)-1) u2_query[u2_length++] = c;
        else return ACT_NONE;
        u2_query[u2_length] = 0;
        sel = 0;
        u2_collect();
    }
    return ACT_NONE;
}
#endif
