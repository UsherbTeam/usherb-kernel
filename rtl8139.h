/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_RTL8139_H
#define USHERB_RTL8139_H

/* RTL8139 or Intel E1000. Single CPU, synchronous calls.
   Ethernet buffers exclude the four-byte FCS.
   init/send return 0 on success. recv returns frame size or 0 if idle.
   All three return -1 for offline, invalid input or device failure. */
int nic_init(unsigned char mac[6]);
int nic_connected(void);
int nic_is_e1000(void);
int nic_send(const void *frame, unsigned length);
int nic_recv(void *frame, unsigned capacity);

/* Milliseconds since first use, including while interrupts are masked. */
unsigned long net_millis(void);
#ifdef NATIVE_DESKTOP
/* PIT-calibrated guest TSC frequency, or zero when no sample was valid. */
unsigned measured_tsc_khz(void);
#endif

#endif
