// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <QPainter>

// One 656 x 432 XRGB8888 window per wlrun session. The keyboard callback
// receives evdev make codes (bit 16 for Shift). Return -1 to quit, 1 to
// repaint or 0 to wait. Without a callback Enter on the console exits.
int run_window(int argc, char **argv, const char *title,
               void (*paint)(QPainter &), int (*key)(unsigned), int interval_ms);
