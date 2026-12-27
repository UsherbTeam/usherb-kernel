/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_DESKTOP_H
#define USHERB_DESKTOP_H
/* Private x86-64 ABI for a single irreversible session transition.
 * No numeric identity is supplied by the calling program. */
#define USHERB_ENTER_DESKTOP 0x55534455
#define DESKTOP_UID 1000
#define DESKTOP_HOME "/home/guest"
#define DESKTOP_TMP "/tmp/guest"
#endif
