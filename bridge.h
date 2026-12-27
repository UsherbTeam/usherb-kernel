/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_BRIDGE_H
#define USHERB_BRIDGE_H
int bridge_fetch(const char *host, const char *path, unsigned char *data,
                 unsigned limit, const char **error);
#endif
