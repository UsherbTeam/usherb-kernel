/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_E1000_H
#define USHERB_E1000_H

/* Internal backend for the synchronous nic_* interface in rtl8139.h. */
int e1000_connected(void);
int e1000_init(unsigned char mac[6]);
int e1000_send(const void *frame, unsigned length);
int e1000_recv(void *frame, unsigned capacity);

#endif
