// SPDX-License-Identifier: GPL-2.0-only
// Qt Paint. The bitmap labels use the font notices in YDE-FONTS.txt.
#include "qtwindow.h"
#include <linux/input-event-codes.h>
#include "yde_font.h"

namespace {
constexpr int columns = 22, rows = 12, step = 28, left = 20, top = 16;
const QColor background(0x101b2c), grid(0xced8df), light(0xf6f7f2);
const QColor colors[] = {
    light, // empty
    QColor(0x14b89c), QColor(0xff786b), QColor(0xffc448),
    QColor(0x478bff), QColor(0xa872e9), QColor(0x243450)
};

unsigned char canvas[rows][columns] = {};
int column = 0, row = 0;
unsigned ink = 1;

void label(QPainter &p, int center, int y, const char32_t *text, bool strong)
{
    const char32_t *end = text;
    while (*end) ++end;
    int x = center - (end - text) * CELL / 2;
    const glyph *font = strong ? bold_glyphs : regular_glyphs;
    const unsigned char *bits = strong ? bold_bits : regular_bits;
    const unsigned count = strong ? sizeof bold_glyphs / sizeof *font
                                  : sizeof regular_glyphs / sizeof *font;
    QColor color = strong ? light : QColor(0xb9cbe1);
    for (; text != end; ++text, x += CELL) {
        unsigned i = 0;
        while (i < count && font[i].cp != *text) ++i;
        if (i == count) continue;
        const glyph &g = font[i];
        const unsigned char *alpha = bits + g.offset;
        for (int v = 0; v < FONT_H; ++v) {
            for (int u = 0; u < g.w; ++u, ++alpha) {
                if (!*alpha) continue;
                color.setAlpha(*alpha);
                p.fillRect(x + u, y + v, 1, 1, color);
            }
        }
    }
}

void tools(QPainter &p)
{
    p.setPen(Qt::NoPen);
    p.setRenderHint(QPainter::Antialiasing);
    for (unsigned i = 1; i <= 6; ++i) {
        int x = 36 + (i - 1) * 38;
        if (i == ink) {
            p.setBrush(light);
            p.drawRoundedRect(QRect(x - 16, 365, 32, 32), 7, 7);
            p.setBrush(background);
            p.drawRoundedRect(QRect(x - 14, 367, 28, 28), 5, 5);
        }
        p.setBrush(colors[i]);
        p.drawRoundedRect(QRect(x - 12, 369, 24, 24), 4, 4);
        const char32_t number[] = {char32_t(U'0' + i), 0};
        label(p, x, 400, number, i == ink);
    }

    p.fillRect(251, 368, 1, 48, QColor(0x334760));
    struct Hint { int x, width; const char32_t *key, *action; };
    static const Hint hints[] = {
        {308, 80, U"СТРЕЛКИ", U"Курсор"},
        {399, 72, U"ПРОБЕЛ", U"Рисовать"},
        {501, 98, U"BACKSPACE", U"Стереть"},
        {602, 56, U"ESC", U"Выход"}
    };
    p.setBrush(QColor(0x293d58));
    for (const Hint &h : hints) {
        p.drawRoundedRect(QRect(h.x - h.width / 2, 368, h.width, 26), 5, 5);
        label(p, h.x, 371, h.key, true);
        label(p, h.x, 400, h.action, false);
    }
}

void paint(QPainter &p)
{
    p.save();
    p.fillRect(0, 0, 656, 432, background);
    p.fillRect(left, top, columns * step + 1, rows * step + 1, grid);
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < columns; ++c)
            p.fillRect(left + c * step + 1, top + r * step + 1,
                       step - 1, step - 1, colors[canvas[r][c]]);

    // Keep the stored color visible inside a ring showing the active ink.
    const int x = left + column * step, y = top + row * step;
    p.fillRect(x, y, step + 1, step + 1, background);
    p.fillRect(x + 2, y + 2, step - 3, step - 3, colors[ink]);
    p.fillRect(x + 5, y + 5, step - 9, step - 9, light);
    p.fillRect(x + 6, y + 6, step - 11, step - 11, colors[canvas[row][column]]);
    tools(p);
    p.restore();
}

int key(unsigned code)
{
    code &= ~(1u << 16); // Ignore Shift for physical shortcuts.
    if (code == KEY_ESC) return -1;
    if (code >= KEY_1 && code <= KEY_6) ink = 1 + code - KEY_1;
    else if (code == KEY_SPACE) canvas[row][column] = ink;
    else if (code == KEY_BACKSPACE) canvas[row][column] = 0;
    else if (code == KEY_LEFT && column > 0) --column;
    else if (code == KEY_RIGHT && column + 1 < columns) ++column;
    else if (code == KEY_UP && row > 0) --row;
    else if (code == KEY_DOWN && row + 1 < rows) ++row;
    else return 0;
    return 1;
}
}

int main(int argc, char **argv)
{
    return run_window(argc, argv, "Qt Paint", paint, key, 0);
}
