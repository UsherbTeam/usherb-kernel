/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_VMMOUSE_H
#define USHERB_VMMOUSE_H

/* ioctl(event1, USHERB_MOUSE_ABSOLUTE, 0) opts in for this open.
 * Success permits EV_ABS (ABS_X,Y in active framebuffer pixels) alongside
 * EV_REL. Consume each position and its buttons together at SYN_REPORT.
 * Unsupported guests and clients that skip the ioctl keep PS/2 input. */
#define USHERB_MOUSE_ABSOLUTE 0x55534458u

#endif
