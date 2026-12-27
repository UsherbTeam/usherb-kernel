/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_NET_H
#define USHERB_NET_H

/* Synchronous, kernel-only API. The caller owns the binary output buffer.
   HTTP returns the exact body size, without adding a NUL terminator. */
int net_init(void);
/* After net_init(), status includes a newline. net_vm_host returns the
   conventional VMnet8 host (network + 1) on E1000, or -1 on RTL8139.
   Both strings are NUL-terminated on success. */
void net_status(char out[128]);
int net_vm_host(char out[16]);
int net_dns(const char *host, unsigned char ip[4]);
int net_http(const char *host, unsigned port, const char *path,
             unsigned char *out, unsigned capacity);
const char *net_error(void);

#endif
