// SPDX-License-Identifier: GPL-2.0-only
// Qt Calc. The shared window supplies a raster painter and evdev key presses.
#include "qtwindow.h"
#include <QImage>
#include <QString>
#include <linux/input-event-codes.h>
#include "yde_font.h"

namespace {
// Nine whole digits and six decimal places. Even the product of two
// maximal operands fits in a signed 128-bit intermediate.
constexpr qint64 unit = 1000000, limit = 999999999 * unit + unit - 1;
constexpr int step[] = {1000000, 100000, 10000, 1000, 100, 10, 1};

QString number(qint64 value, int places = -1) {
    qint64 mag = value < 0 ? -value : value;
    QString s = QString::number(mag / unit);
    if (value < 0) s.prepend('-');
    QString rest = QString::number(mag % unit).rightJustified(6, '0');
    if (places >= 0) return s + '.' + rest.left(places);
    while (rest.endsWith('0')) rest.chop(1);
    return rest.isEmpty() ? s : s + '.' + rest;
}

struct Calculator {
    enum Phase { Entry, Waiting, Result, Failed } phase = Result;
    qint64 left = 0, value = 0;
    int places = -1;
    char pending = 0;
    QString first, second, error;

    void fail(const QString &message) {
        phase = Failed;
        pending = 0;
        error = message;
    }

    void enter(int digit) {
        if (phase != Entry) {
            if (phase != Waiting) *this = Calculator{};
            phase = Entry;
            value = 0;
            places = -1;
        }
        if (digit < 0) {
            if (places < 0) places = 0;
        } else if (places < 0) {
            if (value > limit / 10) return fail("Переполнение");
            value = value * 10 + digit * unit;
        } else if (places < 6) {
            value += digit * step[++places];
        }
    }

    void erase() {
        if (phase != Entry) *this = Calculator{};
        else if (places < 0) value = value / (10 * unit) * unit;
        else if (places == 0) places = -1;
        else {
            --places;
            value -= value % step[places];
        }
    }

    void operation(char op) {
        if (phase == Failed) return;
        if (pending && (phase == Entry || op == '=')) {
            second = number(value) + " =";
            __int128 num = left;
            qint64 den = 1;
            switch (pending) {
            case '+': num += value; break;
            case '-': num -= value; break;
            case '*': num *= value; den = unit; break;
            case '/':
                if (!value) return fail("Деление на ноль");
                num *= unit;
                den = value;
                if (den < 0) { den = -den; num = -num; }
                break;
            }
            // Round once, to the nearest millionth, with ties away from zero.
            num = (num + (num < 0 ? -den / 2 : den / 2)) / den;
            if (num > limit || num < -limit) return fail("Переполнение");
            value = static_cast<qint64>(num);
        }
        places = -1;
        if (op == '=') {
            phase = Result;
            pending = 0;
        } else {
            phase = Waiting;
            pending = op;
            left = value;
            first = number(left) + ' ' + QChar(op == '*' ? 'x' : op);
            second.clear();
        }
    }
} calc;

int key(unsigned code) {
    const bool shift = code & (1u << 16);
    code &= ~(1u << 16);
    static constexpr unsigned pad[] = {
        KEY_KP0, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4,
        KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9
    };
    if (shift && code == KEY_8) code = KEY_KPASTERISK;
    for (int n = 0; n < 10; ++n) {
        if (code == pad[n] || code == unsigned(n ? KEY_1 + n - 1 : KEY_0)) {
            calc.enter(n);
            return 1;
        }
    }
    switch (code) {
    case KEY_ESC: return -1;
    case KEY_C: case KEY_DELETE: calc = Calculator{}; break;
    case KEY_BACKSPACE: calc.erase(); break;
    case KEY_DOT: case KEY_COMMA: case KEY_KPDOT: case KEY_KPCOMMA: calc.enter(-1); break;
    case KEY_EQUAL: case KEY_KPPLUS: calc.operation('+'); break;
    case KEY_MINUS: case KEY_KPMINUS: calc.operation('-'); break;
    case KEY_X: case KEY_KPASTERISK: calc.operation('*'); break;
    case KEY_SLASH: case KEY_KPSLASH: calc.operation('/'); break;
    case KEY_ENTER: case KEY_KPENTER: case KEY_KPEQUAL: calc.operation('='); break;
    default: return 0;
    }
    return 1;
}

constexpr QRgb panel = 0x1b1d27, screen = 0x11141f, ink = 0xe8eaf2;
constexpr QRgb accent = 0x7c9cff, muted = 0xa2aac2, rose = 0xff9ca8;

// Reuse the YDE glyph masks. QCoreApplication has no platform font database.
void label(QPainter &p, int x, int y, const QString &s, QRgb rgb, int scale = 1) {
    if (s.isEmpty()) return;
    QImage img(s.size() * CELL, FONT_H, QImage::Format_ARGB32);
    if (img.isNull()) return;
    img.fill(0);
    int column = 0;
    for (QChar ch : s) {
        for (const glyph &g : bold_glyphs) {
            if (ch.unicode() != g.cp || g.w != CELL) continue;
            const auto *mask = bold_bits + g.offset;
            for (int row = 0; row < FONT_H; ++row) {
                auto pixels = reinterpret_cast<QRgb *>(img.scanLine(row)) + column;
                for (int i = 0; i < CELL; ++i)
                    pixels[i] = rgb | (unsigned(*mask++) << 24);
            }
            break;
        }
        column += CELL;
    }
    p.drawImage(QRect(x, y, img.width() * scale, FONT_H * scale), img);
}

void box(QPainter &p, int x, int y, int w, int h, int r, QRgb color) {
    p.setPen(Qt::NoPen);
    p.setBrush(QColor::fromRgb(color));
    p.drawRoundedRect(QRectF(x, y, w, h), r, r);
}

void readout(QPainter &p) {
    box(p, 20, 20, 616, 115, 16, screen);
    for (int i = 0; i < 4; ++i)
        box(p, 40 + (i % 2) * 9, 36 + (i / 2) * 9, 7, 7, 2, i == 3 ? ink : accent);
    label(p, 66, 34, "Qt Calc", accent);
    label(p, 40, 65, calc.first, muted);
    label(p, 40, 90, calc.second, muted);
    if (calc.phase == Calculator::Failed) {
        label(p, 610 - 2 * CELL * calc.error.size(), 62, calc.error, rose, 2);
        return;
    }
    const QString s = number(calc.value, calc.places);
    // Seven segments, clockwise from the top, then the middle bar.
    constexpr int digit[] = {0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f};
    constexpr int bars[][4] = {
        {-13,-35,26,6}, {13,-28,6,24}, {13,4,6,24}, {-13,29,26,6},
        {-19,4,6,24}, {-19,-28,6,24}, {-13,-3,26,6}
    };
    int width = 48 * s.size() - 34 * s.count('.');
    const double scale = width > 392 ? 392.0 / width : 1.0;
    p.save();
    p.translate(616, 82);
    p.scale(scale, scale);
    for (int i = s.size() - 1; i >= 0; --i) {
        if (s[i] == '.') {
            box(p, -12, 27, 9, 9, 4, ink);
            p.translate(-14, 0);
            continue;
        }
        int mask = s[i] == '-' ? 0x40 : digit[s[i].digitValue()];
        p.translate(-24, 0);
        for (int j = 0; j < 7; ++j) {
            const auto &r = bars[j];
            if (mask & (1 << j)) box(p, r[0], r[1], r[2], r[3], 3, ink);
        }
        p.translate(-24, 0);
    }
    p.restore();
}

void paint(QPainter &p) {
    p.fillRect(0, 0, 656, 432, QColor::fromRgb(panel));
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    readout(p);
    static const char *rows[] = {"789/C", "456*<", "123-=", "0 .+ "};
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 5; ++col) {
            char c = rows[row][col];
            if (c == ' ') continue;
            int x = 20 + col * 125, y = 148 + row * 62;
            int w = c == '0' ? 241 : 116, h = c == '=' ? 116 : 54;
            int cx = x + w / 2, cy = y + h / 2;
            QRgb bg = 0x2a2e3e, fg = ink;
            if (col == 3) { bg = 0x303e61; fg = 0xb9ccff; }
            if (c == 'C' || c == '<') { bg = 0x45303e; fg = rose; }
            if (c == '=' || c == calc.pending) { bg = accent; fg = screen; }
            box(p, x, y, w, h, 12, bg);
            p.setPen(QPen(QColor::fromRgb(fg), 3, Qt::SolidLine, Qt::RoundCap));
            if (c == '*') {
                p.drawLine(cx-7, cy-7, cx+7, cy+7);
                p.drawLine(cx-7, cy+7, cx+7, cy-7);
            } else if (c == '<') {
                p.drawLine(cx-11, cy, cx+11, cy);
                p.drawLine(cx-11, cy, cx-3, cy-8);
                p.drawLine(cx-11, cy, cx-3, cy+8);
            } else if (c == '=') {
                p.drawLine(cx-13, cy-13, cx+13, cy-13);
                p.drawLine(cx-13, cy-4, cx+13, cy-4);
                label(p, cx-22, cy+7, "Enter", fg);
            } else if (col == 3) {
                p.drawLine(cx-10, cy, cx+10, cy);
                if (c == '+') p.drawLine(cx, cy-10, cx, cy+10);
                if (c == '/') {
                    box(p, cx-3, cy-11, 6, 6, 3, fg);
                    box(p, cx-3, cy+5, 6, 6, 3, fg);
                }
            } else label(p, cx-CELL, cy-FONT_H, QString(1, QChar(c)), fg, 2);
        }
    }
    label(p, 22, 400, "Esc  Выход", muted);
    label(p, 167, 400, "C  Сброс", muted);
    label(p, 300, 400, "X  Умножить", muted);
    label(p, 468, 400, "Backspace  Стереть", muted);
}
}

int main(int argc, char **argv) {
    return run_window(argc, argv, "Qt Calc", paint, key, 0);
}
