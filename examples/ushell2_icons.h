/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_USHELL2_ICONS_H
#define USHERB_USHELL2_ICONS_H

#include <stdint.h>
#include <string.h>

/* Original launcher artwork on a 96-unit grid. Keep the mapping separate
 * from the drawing code: linuxapps.h has two different built-in catalogs. */
enum u2_badge {
    U2I_TERM, U2I_KONSOLE, U2I_FOLDER, U2I_DOLPHIN, U2I_EDIT, U2I_ABOUT,
    U2I_KATE, U2I_FIREFOX, U2I_STEAM, U2I_QT, U2I_PLOT, U2I_WINDOWS,
    U2I_EXIT, U2I_THEME, U2I_DESKS, U2I_CALC, U2I_CLOCK, U2I_CUBE,
    U2I_GAME, U2I_PAD, U2I_XTERM, U2I_GEANY, U2I_APP, U2I_COUNT
};

static enum u2_badge u2i_for_app(int app)
{
    switch (app) {
    case TERM:  return U2I_TERM;
    case FILES: return U2I_FOLDER;
    case EDIT:  return U2I_EDIT;
    case ABOUT: return U2I_ABOUT;
    case -1: return U2I_QT;
    case -2: return U2I_PLOT;
    case -3: return U2I_WINDOWS;
    case -4: return U2I_EXIT;
    case -5: return U2I_THEME;
    case -6: return U2I_DESKS;
    case -7: return U2I_CALC;
    case LOCAL_APPS + 0: return U2I_DOLPHIN;
    case LOCAL_APPS + 1: return U2I_KATE;
    case LOCAL_APPS + 2: return U2I_KONSOLE;
    case LOCAL_APPS + 3: return U2I_FIREFOX;
#ifdef NATIVE_DESKTOP
    case LOCAL_APPS + 4: return U2I_STEAM;
    case LOCAL_APPS + 5: return U2I_CLOCK;
    case LOCAL_APPS + 6: return U2I_PLOT;
    case LOCAL_APPS + 7: return U2I_CUBE;
    case LOCAL_APPS + 8: return U2I_GAME;
#else
    case LOCAL_APPS + 4: return U2I_QT;
    case LOCAL_APPS + 5: return U2I_PAD;
    case LOCAL_APPS + 6: return U2I_CALC;
    case LOCAL_APPS + 7: return U2I_XTERM;
    case LOCAL_APPS + 8: return U2I_GEANY;
#endif
    default: return U2I_APP;
    }
}

enum { U2I_MAX = 30, U2I_SS = 4, U2I_SIDE = U2I_MAX * U2I_SS };
struct u2_ink {
    int n;
    uint32_t pixels[U2I_SIDE * U2I_SIDE];
};

/* Fill an even-odd outline on the supersampled grid. Scanlines pass
 * through sample centers. A zero color cuts a transparent hole. */
static void u2i_polygon(struct u2_ink *m, uint32_t top, uint32_t bottom,
                        const unsigned char *xy, int points)
{
    int n = m->n, lo = 96, hi = 0;
    for (int i = 0; i < points; ++i) {
        int y = xy[2*i+1];
        if (y < lo) lo = y;
        if (y > hi) hi = y;
    }
    for (int row = 0; row < n; ++row) {
        int y = (2*row+1)*96;
        if (y < 2*n*lo || y >= 2*n*hi) continue;
        int edges[64], count = 0;
        for (int i = 0, j = points-1; i < points; j = i++) {
            int a = xy[2*j+1] < xy[2*i+1] ? j : i;
            int b = a == i ? j : i;
            int x1 = xy[2*a], y1 = xy[2*a+1];
            int x2 = xy[2*b], y2 = xy[2*b+1];
            if (y < 2*n*y1 || y >= 2*n*y2) continue;
            int dy = y2-y1;
            /* First sample center on or to the right of this edge. */
            int x = ((2*n*x1+96)*dy + (y-2*n*y1)*(x2-x1)-1)/(192*dy);
            int k = count++;
            while (k && edges[k-1] > x) {
                edges[k] = edges[k-1];
                --k;
            }
            edges[k] = x < n ? x : n;
        }
        unsigned t = (unsigned)((y-2*n*lo)*255/(2*n*(hi-lo)));
        uint32_t color = 0;
        for (unsigned shift = 0; shift <= 16; shift += 8)
            color |= (((top >> shift & 255u)*(255-t) +
                       (bottom >> shift & 255u)*t)/255) << shift;
        for (int i = 0; i+1 < count; i += 2)
            for (int x = edges[i]; x < edges[i+1]; ++x)
                m->pixels[row*n+x] = color;
    }
}

static void u2i_box(struct u2_ink *m, int x, int y, int w, int h, int r,
                    uint32_t top, uint32_t bottom)
{
    /* A quarter circle in 15 degree steps, including the endpoints. */
    static const int sine[] = { 0, 259, 500, 707, 866, 966, 1000 };
    unsigned char xy[56];
    for (int i = 0; i <= 6; ++i) {
        int a = (r*sine[i]+500)/1000, b = (r*sine[6-i]+500)/1000;
        xy[2*i]    = x+w-r+a; xy[2*i+1]  = y+r-b;
        xy[2*i+14] = x+w-r+b; xy[2*i+15] = y+h-r+a;
        xy[2*i+28] = x+r-a;   xy[2*i+29] = y+h-r+b;
        xy[2*i+42] = x+r-b;   xy[2*i+43] = y+r-a;
    }
    u2i_polygon(m, top, bottom, xy, 28);
}

static void u2i_disc(struct u2_ink *m, int x, int y, int r,
                     uint32_t top, uint32_t bottom)
{
    u2i_box(m, x-r, y-r, 2*r, 2*r, r, top, bottom);
}

#define U2I_POLY(t, b, ...) do {                                               \
    static const unsigned char xy[] = { __VA_ARGS__ };                         \
    _Static_assert(sizeof xy <= 128 && sizeof xy % 2 == 0, "icon outline");    \
    u2i_polygon(m, (t), (b), xy, (int)sizeof xy / 2);                          \
} while (0)

static void u2i_paint(struct u2_ink *m, enum u2_badge badge)
{
    switch (badge) {
    case U2I_TERM:
        u2i_box(m, 3, 10, 90, 76, 13, 0x8292ae, 0x61728e);
        u2i_box(m, 7, 14, 82, 68, 9, 0x353c4e, 0x181d26);
        u2i_box(m, 7, 14, 82, 12, 6, 0x515e76, 0x515e76);
        U2I_POLY(0x515e76, 0x515e76, 7,21, 89,21, 89,28, 7,28);
        u2i_disc(m, 17, 21, 3, 0xff867c, 0xff867c);
        u2i_disc(m, 28, 21, 3, 0xffcc79, 0xffcc79);
        u2i_disc(m, 39, 21, 3, 0x7cedc0, 0x7cedc0);
        U2I_POLY(0x8bf6ce, 0x8bf6ce, 42,50, 44,54, 43,57, 39,59, 36,58, 19,44, 17,40, 18,37,
                 22,35, 25,36);
        U2I_POLY(0x8bf6ce, 0x8bf6ce, 25,72, 22,73, 18,71, 17,68, 19,64, 36,50, 39,49, 43,51,
                 44,54, 42,58);
        u2i_box(m, 47, 64, 26, 8, 2, 0xf1f6ff, 0xf1f6ff);
        break;
    case U2I_KONSOLE:
        u2i_box(m, 4, 8, 88, 75, 8, 0xe3ebf2, 0xa0b2c8);
        u2i_box(m, 8, 13, 80, 65, 4, 0x3d4555, 0x192331);
        U2I_POLY(0x2a3445, 0x2a3445, 8,13, 88,13, 88,20, 8,48);
        u2i_box(m, 18, 33, 8, 9, 1, 0x75ee6d, 0x75ee6d);
        u2i_box(m, 28, 42, 8, 9, 1, 0x75ee6d, 0x75ee6d);
        u2i_box(m, 18, 51, 8, 9, 1, 0x75ee6d, 0x75ee6d);
        u2i_box(m, 42, 51, 19, 9, 1, 0xffffff, 0xffffff);
        u2i_box(m, 69, 23, 9, 45, 2, 0x7be6ff, 0x7be6ff);
        break;
    case U2I_FOLDER:
        u2i_box(m, 3, 14, 39, 31, 9, 0xffd26b, 0xe18d15);
        U2I_POLY(0xfbb841, 0xfbb841, 28,14, 37,14, 53,26, 29,26);
        u2i_box(m, 3, 24, 90, 60, 8, 0xffb335, 0xd66a08);
        u2i_box(m, 8, 31, 80, 46, 5, 0xfff8d3, 0xffe6a5);
        u2i_box(m, 3, 38, 90, 46, 8, 0xffde78, 0xffab2a);
        break;
    case U2I_DOLPHIN:
        u2i_box(m, 4, 12, 39, 31, 8, 0x6bcafa, 0x2488dc);
        U2I_POLY(0x51b5f2, 0x51b5f2, 26,12, 36,12, 52,24, 32,25);
        u2i_box(m, 4, 22, 88, 60, 7, 0x39a3ed, 0x1362c0);
        u2i_box(m, 8, 29, 80, 46, 5, 0xe1f6ff, 0xa3d5fc);
        u2i_box(m, 3, 35, 90, 49, 7, 0x61d8ff, 0x1784e9);
        U2I_POLY(0xffffff, 0xd5f6ff, 21,69, 26,61, 31,56, 39,51, 35,45, 43,45, 50,48, 57,47,
                 63,48, 68,50, 73,55, 80,57, 80,60, 71,61, 62,58, 54,58, 47,65, 40,68, 43,61,
                 36,62, 30,65, 28,70, 23,73, 22,77, 18,73, 12,71, 18,69);
        break;
    case U2I_EDIT:
        U2I_POLY(0xf9fcff, 0xbdd8ed, 11,12, 13,7, 17,5, 58,5, 77,24, 77,84, 75,89, 71,91,
                 17,91, 13,89, 11,84);
        U2I_POLY(0x95b6d6, 0x95b6d6, 56,5, 58,5, 77,24, 77,26, 61,26, 57,24);
        u2i_box(m, 20, 30, 36, 5, 2, 0x628ab1, 0x628ab1);
        u2i_box(m, 20, 43, 29, 5, 2, 0x628ab1, 0x628ab1);
        u2i_box(m, 20, 56, 17, 5, 2, 0x628ab1, 0x628ab1);
        U2I_POLY(0xffed96, 0xffb017, 35,66, 74,27, 89,42, 50,81, 29,87);
        U2I_POLY(0xd88413, 0xd88413, 43,75, 82,36, 89,42, 50,81, 36,85);
        U2I_POLY(0xffdba8, 0xffdba8, 35,66, 50,81, 29,87);
        U2I_POLY(0x343448, 0x343448, 33,75, 41,83, 29,87);
        U2I_POLY(0xfa6b6b, 0xfa6b6b, 70,31, 79,22, 83,20, 87,21, 94,28, 94,33, 92,36, 85,46);
        U2I_POLY(0xe6edf8, 0xe6edf8, 65,36, 70,31, 85,46, 80,51);
        break;
    case U2I_ABOUT:
        u2i_disc(m, 48, 48, 43, 0x67ccff, 0x3872f2);
        u2i_disc(m, 48, 27, 6, 0xffffff, 0xffffff);
        u2i_box(m, 36, 40, 18, 8, 3, 0xffffff, 0xffffff);
        u2i_box(m, 43, 40, 11, 32, 3, 0xffffff, 0xffffff);
        u2i_box(m, 35, 67, 27, 8, 3, 0xffffff, 0xffffff);
        break;
    case U2I_KATE:
        u2i_disc(m, 48, 48, 43, 0x57d5ff, 0x115fc4);
        U2I_POLY(0x1055a9, 0x1055a9, 26,74, 49,52, 79,27, 90,46, 87,63, 78,78, 63,88, 43,91);
        U2I_POLY(0xffffff, 0xd9f4ff, 16,43, 78,21, 68,67, 44,55, 32,73, 30,52);
        U2I_POLY(0x80ccfa, 0x3aa9f7, 30,52, 78,21, 39,57, 32,73);
        U2I_POLY(0xb9e8ff, 0xb9e8ff, 32,73, 40,56, 48,59);
        break;
    case U2I_FIREFOX:
        U2I_POLY(0xffb216, 0xe50063, 8,28, 14,21, 19,17, 17,31, 26,23, 41,20, 55,22, 66,29,
                 63,23, 57,16, 51,12, 59,12, 68,16, 65,10, 58,2, 69,6, 80,16, 86,24, 91,36,
                 93,49, 92,60, 88,70, 81,80, 72,87, 60,92, 47,94, 35,92, 24,87, 14,79, 7,69,
                 3,58, 2,47, 4,36);
        u2i_disc(m, 46, 52, 32, 0x568aff, 0x6412da);
        U2I_POLY(0x27dbff, 0x862afa, 26,29, 35,23, 46,20, 56,21, 63,24, 68,29, 71,34, 60,30,
                 52,29, 43,30, 36,34, 32,38, 26,39);
        U2I_POLY(0xffd844, 0xff4261, 11,20, 17,29, 21,31, 28,29, 32,30, 41,22, 41,30, 45,33,
                 52,34, 47,39, 38,41, 35,46, 34,51, 37,56, 44,58, 51,56, 58,51, 63,52, 59,60,
                 51,65, 42,67, 32,65, 25,60, 20,54, 17,46, 14,43, 10,39, 9,30);
        U2I_POLY(0xffef53, 0xff730c, 59,2, 68,6, 79,16, 87,30, 90,42, 88,55, 83,64, 74,72,
                 63,75, 70,67, 76,57, 77,47, 74,37, 69,30, 62,24, 57,16, 50,12, 57,12, 66,16,
                 65,11);
        U2I_POLY(0xff7c10, 0xf72056, 5,37, 6,44, 11,56, 20,67, 31,74, 44,78, 56,77, 68,72,
                 76,65, 83,57, 87,47, 89,39, 91,54, 87,66, 81,77, 71,85, 57,89, 43,89, 30,85,
                 19,78, 11,70, 6,60, 3,49);
        break;
    case U2I_STEAM:
        u2i_disc(m, 48, 48, 45, 0x193869, 0x128dde);
        u2i_disc(m, 48, 48, 42, 0x15233c, 0x1265a7);
        U2I_POLY(0xf9fcff, 0xf9fcff, 29,59, 38,55, 52,36, 64,41, 45,66, 38,71);
        u2i_disc(m, 62, 34, 18, 0xf9fcff, 0xf9fcff);
        u2i_disc(m, 62, 34, 14, 0x143457, 0x143457);
        u2i_disc(m, 62, 34, 10, 0xf9fcff, 0xf9fcff);
        u2i_disc(m, 62, 34, 7, 0x153b60, 0x153b60);
        u2i_disc(m, 34, 65, 14, 0xf9fcff, 0xf9fcff);
        u2i_disc(m, 34, 65, 10, 0x164974, 0x164974);
        U2I_POLY(0xf9fcff, 0xf9fcff, 3,46, 37,60, 40,64, 39,69, 35,72, 31,71, 5,60, 3,52);
        break;
    case U2I_QT:
        U2I_POLY(0x9be75a, 0x45b92a, 4,25, 20,10, 92,10, 92,71, 77,86, 4,86);
        u2i_box(m, 15, 26, 38, 44, 16, 0xffffff, 0xffffff);
        u2i_box(m, 23, 33, 22, 30, 9, 0x69c83d, 0x69c83d);
        U2I_POLY(0xffffff, 0xffffff, 55,68, 56,71, 55,74, 52,75, 49,74, 36,60, 35,57, 36,54,
                 39,53, 42,54);
        u2i_box(m, 56, 36, 23, 7, 1, 0xffffff, 0xffffff);
        u2i_box(m, 61, 26, 8, 39, 2, 0xffffff, 0xffffff);
        U2I_POLY(0xffffff, 0xffffff, 61,60, 69,60, 70,63, 79,63, 79,70, 69,70, 64,69, 61,65);
        break;
    case U2I_PLOT:
        u2i_box(m, 4, 8, 88, 80, 11, 0x46688d, 0x344c6c);
        u2i_box(m, 8, 12, 80, 72, 8, 0x243b59, 0x172b46);
        u2i_box(m, 28, 15, 2, 64, 0, 0x385578, 0x385578);
        u2i_box(m, 12, 28, 72, 2, 0, 0x385578, 0x385578);
        u2i_box(m, 48, 15, 2, 64, 0, 0x385578, 0x385578);
        u2i_box(m, 12, 48, 72, 2, 0, 0x385578, 0x385578);
        u2i_box(m, 68, 15, 2, 64, 0, 0x385578, 0x385578);
        u2i_box(m, 12, 68, 72, 2, 0, 0x385578, 0x385578);
        U2I_POLY(0x68edd9, 0x68edd9, 32,40, 34,38, 37,39, 39,41, 38,44, 19,69, 17,71, 14,70,
                 12,68, 13,65);
        U2I_POLY(0x68edd9, 0x68edd9, 54,51, 56,53, 55,56, 53,58, 50,57, 33,45, 31,43, 32,40,
                 34,38, 37,39);
        U2I_POLY(0x68edd9, 0x68edd9, 75,22, 78,21, 81,22, 82,25, 81,28, 55,57, 52,58, 49,57,
                 48,54, 49,51);
        u2i_disc(m, 16, 67, 5, 0xffdb74, 0xffdb74);
        u2i_disc(m, 35, 42, 5, 0xffdb74, 0xffdb74);
        u2i_disc(m, 52, 54, 5, 0xffdb74, 0xffdb74);
        u2i_disc(m, 78, 25, 5, 0xffdb74, 0xffdb74);
        break;
    case U2I_WINDOWS:
        u2i_box(m, 24, 9, 68, 57, 8, 0xb6b8ff, 0x8074e6);
        u2i_box(m, 29, 22, 58, 39, 4, 0x5348aa, 0x5348aa);
        u2i_box(m, 29, 30, 50, 37, 5, 0x463c96, 0x463c96);
        u2i_box(m, 4, 30, 69, 57, 8, 0x79e8ff, 0x3784f7);
        u2i_box(m, 9, 43, 59, 39, 4, 0x1e5187, 0x183862);
        u2i_disc(m, 14, 37, 3, 0xffffff, 0xffffff);
        u2i_disc(m, 23, 37, 3, 0xc3eeff, 0xc3eeff);
        break;
    case U2I_EXIT:
        U2I_POLY(0xff9f9e, 0xff5066, 26,15, 32,14, 36,19, 34,25, 25,32, 21,39, 19,47, 19,56,
                 22,64, 26,70, 32,75, 40,78, 48,79, 56,78, 64,75, 70,70, 74,64, 77,56, 77,47,
                 75,39, 71,32, 62,25, 60,19, 64,14, 70,15, 79,22, 85,32, 89,42, 89,57, 85,69,
                 78,78, 70,85, 59,90, 48,91, 37,90, 26,85, 18,78, 11,69, 7,57, 7,42, 11,32,
                 17,22);
        u2i_box(m, 42, 4, 12, 48, 6, 0xffb0a7, 0xff796e);
        break;
    case U2I_THEME:
        U2I_POLY(0xffdcff, 0x9367e7, 61,7, 52,10, 42,18, 37,29, 36,39, 39,50, 46,59, 56,65,
                 68,67, 79,65, 90,60, 85,70, 78,80, 68,87, 56,91, 43,91, 31,87, 19,80, 10,68,
                 6,57, 5,44, 9,30, 16,20, 25,12, 36,7, 49,5);
        U2I_POLY(0xffdb74, 0xffdb74, 67,12, 72,26, 86,31, 72,36, 67,50, 62,36, 48,31, 62,26);
        U2I_POLY(0xffec96, 0xffec96, 82,40, 85,46, 91,49, 85,52, 82,58, 79,52, 73,49, 79,46);
        break;
    case U2I_DESKS:
        u2i_box(m, 5, 9, 41, 34, 7, 0x8beeff, 0x36bbfd);
        u2i_box(m, 53, 9, 38, 34, 7, 0xc7bcff, 0x9278f2);
        u2i_box(m, 5, 51, 41, 36, 7, 0x80e9c2, 0x30caad);
        u2i_box(m, 53, 51, 38, 36, 7, 0xffdc96, 0xffad6c);
        break;
    case U2I_CALC:
        u2i_box(m, 12, 4, 72, 88, 12, 0xd3dfed, 0x849bbc);
        u2i_box(m, 19, 12, 58, 21, 5, 0x294663, 0x294663);
        u2i_box(m, 42, 23, 6, 5, 1, 0xb7fecd, 0xb7fecd);
        u2i_box(m, 52, 19, 6, 9, 1, 0xb7fecd, 0xb7fecd);
        u2i_box(m, 62, 16, 6, 12, 1, 0xb7fecd, 0xb7fecd);
        u2i_box(m, 19, 41, 15, 11, 3, 0xf5f8ff, 0xf5f8ff);
        u2i_box(m, 39, 41, 15, 11, 3, 0xf5f8ff, 0xf5f8ff);
        u2i_box(m, 19, 58, 15, 11, 3, 0xf5f8ff, 0xf5f8ff);
        u2i_box(m, 39, 58, 15, 11, 3, 0xf5f8ff, 0xf5f8ff);
        u2i_box(m, 19, 75, 15, 11, 3, 0xf5f8ff, 0xf5f8ff);
        u2i_box(m, 39, 75, 15, 11, 3, 0xf5f8ff, 0xf5f8ff);
        u2i_box(m, 59, 41, 18, 11, 3, 0xffb45c, 0xffb45c);
        u2i_box(m, 59, 58, 18, 28, 4, 0xff9238, 0xff634d);
        u2i_box(m, 62, 66, 12, 3, 1, 0xffffff, 0xffffff);
        u2i_box(m, 62, 74, 12, 3, 1, 0xffffff, 0xffffff);
        break;
    case U2I_CLOCK:
        u2i_disc(m, 48, 48, 44, 0x77ddff, 0x318dde);
        u2i_disc(m, 48, 48, 37, 0xfaffff, 0xddeaff);
        u2i_disc(m, 18, 48, 3, 0x8191a8, 0x8191a8);
        u2i_disc(m, 48, 18, 3, 0x8191a8, 0x8191a8);
        u2i_disc(m, 78, 48, 3, 0x8191a8, 0x8191a8);
        u2i_disc(m, 48, 78, 3, 0x8191a8, 0x8191a8);
        U2I_POLY(0x22334b, 0x22334b, 29,41, 27,39, 28,36, 30,34, 33,35, 50,45, 52,47, 51,50,
                 49,52, 46,51);
        U2I_POLY(0x22334b, 0x22334b, 55,22, 58,20, 61,20, 63,23, 63,26, 52,50, 49,52, 46,52,
                 44,49, 44,46);
        U2I_POLY(0xf35834, 0xf35834, 66,66, 67,67, 66,68, 65,69, 64,68, 47,49, 46,48, 47,47,
                 48,46, 49,47);
        u2i_disc(m, 48, 48, 5, 0xf35834, 0xf35834);
        break;
    case U2I_CUBE:
        U2I_POLY(0x99f4ff, 0x58bee6, 48,3, 90,25, 48,47, 6,25);
        U2I_POLY(0x5ca7ff, 0x366ee5, 6,29, 46,51, 46,93, 6,70);
        U2I_POLY(0x938cff, 0x7545da, 50,51, 90,29, 90,70, 50,93);
        U2I_POLY(0xddfbff, 0xddfbff, 27,14, 31,12, 73,34, 69,37);
        break;
    case U2I_GAME:
        U2I_POLY(0xe4caff, 0x9159e6, 5,52, 11,32, 19,22, 26,19, 34,19, 40,22, 56,22, 62,19,
                 70,19, 77,22, 85,32, 91,52, 94,67, 92,74, 86,78, 80,79, 73,76, 61,63, 35,63,
                 23,76, 16,79, 10,78, 4,74, 2,67);
        u2i_box(m, 13, 38, 28, 9, 3, 0x382e64, 0x382e64);
        u2i_box(m, 23, 29, 9, 27, 3, 0x382e64, 0x382e64);
        u2i_disc(m, 60, 46, 6, 0x574588, 0x574588);
        u2i_disc(m, 76, 37, 6, 0x574588, 0x574588);
        u2i_disc(m, 60, 44, 5, 0x64ffca, 0x64ffca);
        u2i_disc(m, 76, 35, 5, 0xffdf83, 0xffdf83);
        break;
    case U2I_PAD:
        u2i_box(m, 13, 9, 70, 82, 8, 0xa9d2fa, 0x5289d0);
        u2i_box(m, 17, 12, 62, 72, 5, 0xfffffb, 0xdaf0ff);
        u2i_box(m, 25, 4, 6, 18, 3, 0x668eb9, 0x37658f);
        u2i_box(m, 45, 4, 6, 18, 3, 0x668eb9, 0x37658f);
        u2i_box(m, 65, 4, 6, 18, 3, 0x668eb9, 0x37658f);
        u2i_box(m, 26, 30, 44, 5, 1, 0x6da2d7, 0x6da2d7);
        u2i_box(m, 26, 44, 32, 5, 1, 0x6da2d7, 0x6da2d7);
        u2i_box(m, 26, 58, 39, 5, 1, 0x6da2d7, 0x6da2d7);
        break;
    case U2I_XTERM:
        u2i_box(m, 4, 9, 88, 78, 7, 0xc5cfe3, 0x8b9fc5);
        u2i_box(m, 8, 20, 80, 63, 4, 0x3e4d7b, 0x202242);
        U2I_POLY(0x9ce5ff, 0x9ce5ff, 16,30, 28,30, 58,69, 46,69);
        U2I_POLY(0xf5f5ff, 0xf5f5ff, 50,30, 57,30, 24,69, 17,69);
        u2i_box(m, 61, 29, 17, 5, 1, 0xffffff, 0xffffff);
        u2i_box(m, 61, 65, 17, 5, 1, 0xffffff, 0xffffff);
        u2i_box(m, 67, 32, 6, 36, 1, 0xffffff, 0xffffff);
        break;
    case U2I_GEANY:
        U2I_POLY(0xffd469, 0xe38620, 6,32, 34,43, 65,43, 73,37, 83,36, 92,42, 93,51, 87,59,
                 71,64, 66,71, 57,74, 61,79, 70,83, 70,88, 32,88, 32,83, 42,79, 45,73, 32,68,
                 26,60, 24,53, 18,47, 8,43);
        U2I_POLY(0x000000, 0x000000, 74,46, 80,42, 86,45, 87,50, 84,54, 73,57);
        u2i_box(m, 28, 38, 45, 6, 2, 0xffe596, 0xffe596);
        U2I_POLY(0xffde74, 0xff936a, 34,39, 41,33, 50,31, 50,24, 56,22, 59,27, 58,32, 65,35,
                 68,39);
        U2I_POLY(0xffec99, 0xffec99, 14,30, 9,22, 13,16, 24,12, 30,7, 30,15, 24,20, 16,22);
        U2I_POLY(0x99eeff, 0x99eeff, 48,2, 51,9, 58,12, 51,15, 48,22, 45,15, 38,12, 45,9);
        break;
    case U2I_APP:
        U2I_POLY(0x95c1fb, 0x717bdc, 48,5, 90,28, 48,50, 6,28);
        U2I_POLY(0x9be1ff, 0x608edc, 10,44, 48,64, 86,44, 91,51, 48,75, 5,51);
        U2I_POLY(0xa6b8ff, 0x9875e5, 10,61, 48,81, 86,61, 91,69, 48,93, 5,69);
        break;
    default: break;
    }
}
#undef U2I_POLY

/* One cached size per drawing. Only the single YDE compositor writes here.
 * Average the covered samples before blending once over the current row,
 * so selection and theme changes never leave dark halos on the edges. */
static void u2_app_icon(int x, int y, int size, int app)
{
    static struct u2_ink ink;
    static uint32_t cache[U2I_COUNT][U2I_MAX * U2I_MAX];
    static int sizes[U2I_COUNT];
    if (size < 1 || size > U2I_MAX) return;
    enum u2_badge badge = u2i_for_app(app);
    uint32_t *dst = cache[badge];
    if (sizes[badge] != size) {
        int n = size * U2I_SS;
        ink.n = n;
        memset(ink.pixels, 0, (size_t)n*n*sizeof ink.pixels[0]);
        u2i_paint(&ink, badge);
        for (int j = 0; j < size; ++j) {
            for (int i = 0; i < size; ++i) {
                unsigned r = 0, g = 0, b = 0, hits = 0;
                for (int v = 0; v < U2I_SS; ++v) {
                    const uint32_t *line = ink.pixels + (j*U2I_SS+v)*n + i*U2I_SS;
                    for (int u = 0; u < U2I_SS; ++u) {
                        uint32_t c = line[u];
                        if (!c) continue;
                        r += c >> 16;
                        g += c >> 8 & 255u;
                        b += c & 255u;
                        ++hits;
                    }
                }
                unsigned samples = U2I_SS * U2I_SS;
                unsigned alpha = (hits*255u + samples/2)/samples;
                dst[j*size+i] = hits ? (alpha << 24) | (r/hits << 16) |
                                       (g/hits << 8) | (b/hits) : 0;
            }
        }
        sizes[badge] = size;
    }
    for (int j = 0; j < size; ++j) {
        for (int i = 0; i < size; ++i) {
            uint32_t c = dst[j*size+i];
            if (c) put(x+i, y+j, c & 0xffffffu, c >> 24);
        }
    }
}

#endif
