// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <QPainter>

// One 656 x 432 XRGB8888 window per wlrun session. The keyboard callback
// receives evdev make codes (bit 16 for Shift). Return -1 to quit, 1 to
// repaint or 0 to wait. Without a key callback Enter exits. An optional
// left click callback receives window-local coordinates from wl_pointer.
int run_window(int argc, char **argv, const char *title,
               void (*paint)(QPainter &), int (*key)(unsigned), int interval_ms,
               bool (*click)(int, int) = nullptr);
