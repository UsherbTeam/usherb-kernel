// SPDX-License-Identifier: GPL-2.0-only
// A Qt 6 Widgets counter. Its display and buttons require no system fonts.
#include "qtwindow.h"
#include <QApplication>
#include <QPushButton>
#include <QLCDNumber>
#include <QWidget>
#include <linux/input.h>
#include <algorithm>

namespace {
class Control : public QPushButton {
    int delta;
public:
    bool selected = false;
    Control(int step, QWidget *parent) : QPushButton(parent), delta(step) {}
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setPen(Qt::NoPen);
        p.setBrush(selected ? QColor(0x55e6bd) : QColor(0x314263));
        p.drawRoundedRect(rect(), 14, 14);
        p.setPen(QPen(selected ? QColor(0x122334) : QColor(0xffffff), 9, Qt::SolidLine, Qt::RoundCap));
        p.translate(width()/2, height()/2);
        if (!delta) p.drawEllipse(QPoint(0,0), 22, 22);
        else {
            p.drawLine(-22, 0, 22, 0);
            if (delta > 0) p.drawLine(0, -22, 0, 22);
        }
    }
};

struct Counter : QWidget {
    QLCDNumber lcd{6, this};
    Control less{-1, this}, zero{0, this}, more{1, this};
    Control *buttons[3] = {&less, &zero, &more};
    int number = 0, index = 2;
    Counter() {
        resize(656, 432);
        QPalette colors = palette();
        colors.setColor(QPalette::Window, QColor(0x111c32));
        colors.setColor(QPalette::WindowText, QColor(0xdef7ff));
        setPalette(colors);
        setAutoFillBackground(true);
        lcd.setGeometry(42, 42, 572, 192);
        lcd.setFrameShape(QFrame::NoFrame);
        lcd.setSegmentStyle(QLCDNumber::Flat);
        for (int i=0; i<3; ++i) {
            buttons[i]->setGeometry(40 + i*198, 274, 180, 118);
            connect(buttons[i], &QPushButton::clicked, this, [this,i] {
                number = std::clamp(i == 1 ? 0 : number + i-1, -99999, 999999);
                lcd.display(number);
            });
        }
        ensurePolished();
    }
};
Counter *panel;
void paint(QPainter &p) {
    if (!panel) panel = new Counter;
    for (int i=0; i<3; ++i) panel->buttons[i]->selected = panel->index == i;
    panel->render(&p);
}
bool click(int x, int y) {
    for (int i = 0; i < 3; ++i) {
        if (!panel->buttons[i]->geometry().contains(x, y)) continue;
        panel->index = i;
        panel->buttons[i]->click();
        return true;
    }
    return false;
}
int key(unsigned code) {
    if (code == KEY_ESC) return -1;
    if (code == KEY_LEFT || code == KEY_RIGHT)
        panel->index = (panel->index + (code == KEY_LEFT ? 2 : 1)) % 3;
    else if (code == KEY_ENTER || code == KEY_SPACE) panel->buttons[panel->index]->click();
    else if (code == KEY_C) panel->zero.click();
    else return 0;
    return 1;
}
}
int main(int argc, char **argv) {
    return run_window(argc, argv, "Qt 6 Counter", paint, key, 0, click);
}
