/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_NET_H
#define USHERB_NET_H

/* Synchronous, kernel-only API. The caller owns the binary output buffer.
   HTTP returns the exact body size, without adding a NUL terminator. */
int net_init(void);
int net_dns(const char *host, unsigned char ip[4]);
int net_http(const char *host, unsigned port, const char *path,
             unsigned char *out, unsigned capacity);
const char *net_error(void);

#endif
