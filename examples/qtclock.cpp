// SPDX-License-Identifier: GPL-2.0-only
// Qt Clock. Both views use the same UTC sample and need no system fonts.
#include "qtwindow.h"
#include <QPainterPath>
#include <linux/input-event-codes.h>
#include <time.h>

namespace {
const QColor night(12, 22, 37), dial(20, 36, 55), track(37, 56, 80);
const QColor frost(237, 245, 245), mint(100, 231, 203), coral(255, 150, 104);
bool digital = false;

void stroke(QPainter &p, const QColor &color, double width)
{
    p.setPen(QPen(color, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
}

void hand(QPainter &p, double angle, int length, int tail, int width, const QColor &color)
{
    p.save();
    p.rotate(angle);
    stroke(p, color, width);
    p.drawLine(0, tail, 0, -length);
    p.restore();
}

void face(QPainter &p, const tm *utc)
{
    p.save();
    p.translate(184, 216);
    p.setPen(QPen(track, 3));
    p.setBrush(dial);
    p.drawEllipse(QPointF(0, 0), 153, 153);
    p.save();
    for (int i = 0; i < 60; ++i) {
        const bool major = i % 5 == 0;
        stroke(p, major ? (i ? frost : mint) : QColor(99, 123, 149), major ? 5 : 2);
        p.drawLine(0, -140, 0, major ? -126 : -135);
        p.rotate(6);
    }
    p.restore();

    if (utc) {
        const double minutes = utc->tm_min + utc->tm_sec / 60.0;
        hand(p, (utc->tm_hour % 12) * 30 + minutes / 2, 73, 0, 10, frost);
        hand(p, minutes * 6, 105, 0, 6, mint);
        hand(p, utc->tm_sec * 6, 119, 22, 2, coral);
    }
    p.setPen(Qt::NoPen);
    p.setBrush(night);
    p.drawEllipse(QPointF(0, 0), 11, 11);
    p.setBrush(coral);
    p.drawEllipse(QPointF(0, 0), 6, 6);
    p.restore();
}

// 32 x 60. Bits follow the perimeter clockwise from the top, then the
// middle bar. A dash indicates a missing RTC reading.
void digit(QPainter &p, int x, int n, const QColor &color)
{
    static const unsigned char glyphs[] = {
        0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f
    };
    static const QLineF bars[] = {
        {7, 3, 25, 3}, {29, 8, 29, 25}, {29, 35, 29, 52},
        {25, 57, 7, 57}, {3, 52, 3, 35}, {3, 25, 3, 8}, {7, 30, 25, 30}
    };
    unsigned bits = n < 0 ? 0x40 : glyphs[n % 10];
    for (int i = 0; i < 7; ++i) {
        stroke(p, bits & (1u << i) ? color : dial, 5);
        p.drawLine(bars[i].translated(x, 0));
    }
}

void pair(QPainter &p, int x, int n, const QColor &color)
{
    digit(p, x, n < 0 ? -1 : n / 10, color);
    digit(p, x + 40, n, color);
}

void colon(QPainter &p, int x, const QColor &color)
{
    p.setPen(Qt::NoPen);
    p.setBrush(color);
    p.drawEllipse(QPointF(x, 18), 4, 4);
    p.drawEllipse(QPointF(x, 42), 4, 4);
}

void date(QPainter &p, const tm *utc)
{
    p.save();
    p.setBrush(Qt::NoBrush);
    stroke(p, mint, 3);
    QPainterPath tag;
    tag.moveTo(2, 3);
    tag.lineTo(2, 15);
    tag.cubicTo(2, 24, 14, 24, 14, 15);
    tag.lineTo(14, 3);
    tag.moveTo(21, 3);
    tag.lineTo(35, 3);
    tag.moveTo(28, 3);
    tag.lineTo(28, 21);
    tag.moveTo(53, 5);
    tag.cubicTo(36, -7, 36, 31, 53, 19);
    p.drawPath(tag); // UTC

    p.translate(107, 0);
    p.scale(0.4, 0.4);
    const int year = utc ? utc->tm_year + 1900 : -1;
    pair(p, 0, utc ? year / 100 : -1, frost);
    pair(p, 80, year, frost);
    digit(p, 160, -1, mint);
    pair(p, 200, utc ? utc->tm_mon + 1 : -1, frost);
    digit(p, 280, -1, mint);
    pair(p, 320, utc ? utc->tm_mday : -1, frost);
    p.restore();
}

void paint(QPainter &p)
{
    time_t now = time(nullptr);
    tm sample = {};
    const tm *utc = now == time_t(-1) ? nullptr : gmtime_r(&now, &sample);
    p.save();
    p.fillRect(0, 0, 656, 432, night);
    p.setRenderHint(QPainter::Antialiasing);
    if (digital) {
        p.translate(64, 48);
        p.scale(2, 2);
    } else {
        face(p, utc);
        p.translate(366, 132);
    }
    date(p, utc);
    p.translate(0, 52);
    pair(p, 0, utc ? utc->tm_hour : -1, frost);
    colon(p, 84, frost);
    pair(p, 96, utc ? utc->tm_min : -1, frost);
    colon(p, 180, coral);
    pair(p, 192, utc ? utc->tm_sec : -1, coral);

    for (int i = 0; i < 60; ++i) {
        const int h = i % 5 ? 8 : 16;
        p.fillRect(QRectF(1 + i * 4.4, 108 - h, 2.4, h),
                   utc && i <= utc->tm_sec ? coral : track);
    }
    p.restore();
}

int key(unsigned code)
{
    if (code == KEY_ENTER || code == KEY_ESC) return -1;
    if (code != KEY_SPACE) return 0;
    digital = !digital;
    return 1;
}
}

int main(int argc, char **argv)
{
    return run_window(argc, argv, "Qt Clock", paint, key, 1000);
}
