/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_INPUT_H
#define USHERB_INPUT_H

/* 0 = translated PS/2 keyboard, 1 = PS/2 mouse (vmmouse.h
   permits opting in to absolute reports). The VFS owns
   the open file descriptions and validates the read buffer. Close each
   session once, when its last file reference goes away. */
int input_open(int device);
void input_close(int device);
int input_ready(int device);
long input_read(int device, void *buf, unsigned long count, int nonblock);
long input_ioctl(int device, unsigned request, unsigned long arg);

/* Next decoded PS/2 tty character or -1. Never takes an event0 key. */
int input_tty_char(void);

#endif
