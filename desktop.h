/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_DESKTOP_H
#define USHERB_DESKTOP_H
/* Private x86-64 ABI for a single irreversible session transition.
 * No numeric identity is supplied by the calling program. */
#define USHERB_ENTER_DESKTOP 0x55534455
/* Same irreversible transition, preserving just a validated YDE channel. */
#define USHERB_ENTER_WINDOW 0x55534456
/* Opt in after dropping privileges. Inherited across fork and exec. */
#define USHERB_PRIVATE_TMP  0x55534457
/* Irreversibly start a local, unprivileged physical console session. */
#define USHERB_ENTER_CONSOLE 0x55534459
#define USHERB_WINDOW_BYTES (12 + 800 * 600 * 4)
/* The X bridge adds one fixed-size cursor sprite after the normal frame.
   The original handoff stays byte-identical for Wayland and SVGA. */
#define USHERB_XWINDOW_BYTES (USHERB_WINDOW_BYTES + 5 * 4 + 64 * 64 * 4)
#define DESKTOP_UID 1000
#define DESKTOP_HOME "/home/guest"
#define DESKTOP_TMP "/tmp/guest"
#define DESKTOP_RUN "/run/user/1000"
#define DESKTOP_RUN_STORE DESKTOP_TMP "/.xdg-runtime"
#endif
