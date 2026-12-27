/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_ONLINE_H
#define USHERB_ONLINE_H
/* Private ABI shared with our freestanding command applets. */
enum { SYS_ONLINE = 0x5550 };
enum { ADD_APT = 1, ADD_PACMAN, NET_STATUS, NET_DNS, NET_GET, CACHE_APT, CACHE_PACMAN, GUI_REQUEST };
#define GUI_CAPACITY (704u * 456 * 4 + 8192u)
long online_call(unsigned long op, unsigned long arg, unsigned long path);
#endif
