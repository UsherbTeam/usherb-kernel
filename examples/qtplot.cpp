// SPDX-License-Identifier: GPL-2.0-only
#include "qtwindow.h"
#include <QPainterPath>
#include <QString>
#include <cmath>
#include <cstdio>

static int cycles;

static void plot(QPainter &painter) {
    painter.fillRect(painter.window(), QColor(15, 24, 42));
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(QColor(48, 64, 86), 1));
    for (int x = 40; x <= 616; x += 36) painter.drawLine(x, 48, x, 384);
    for (int y = 48; y <= 384; y += 28) painter.drawLine(40, y, 616, y);
    painter.setPen(QPen(QColor(120, 144, 164), 1));
    painter.drawLine(40, 216, 616, 216);
    painter.drawLine(328, 48, 328, 384);
    for (int i = 0; i != 2; ++i) {
        QPainterPath curve;
        QColor ink = i ? QColor(60, 222, 195) : QColor(255, 164, 83);
        for (int x = 0; x <= 576; ++x) {
            double phase = (x - 288) * 6.283185307179586 * cycles / 576;
            double y = 216 - 126 * (i ? std::sin(phase) : std::cos(phase));
            if (!x) curve.moveTo(40, y);
            else curve.lineTo(40 + x, y);
        }
        painter.setPen(QPen(ink, 3.5, Qt::SolidLine, Qt::RoundCap));
        painter.drawPath(curve);
        painter.fillRect(i ? 81 : 40, 22, 32, 6, ink);
    }
}

int main(int argc, char **argv) {
    cycles = argc > 1 ? QString::fromLatin1(argv[1]).toInt() : 2;
    if (argc > 2 || cycles < 1 || cycles > 8) return 2;
    std::printf("Qt %s, %d cycles\n", qVersion(), cycles);
    return run_window(argc, argv, "Qt Plot", plot, nullptr, 0);
}
