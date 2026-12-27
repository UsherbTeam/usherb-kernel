/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_KERNEL_H
#define USHERB_KERNEL_H

void console_putc(char c);
void console_write(const char *s);
void console_clear(void);
int console_getc(void);

_Noreturn void machine_reboot(void);
_Noreturn void machine_halt(void);
void shell_run(void);

#endif
