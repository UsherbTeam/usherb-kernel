/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_RUNTIME_H
#define USHERB_RUNTIME_H

#define RUNTIME_MAX_PARENTS 5

/* Linux x86-64 register order. Negative results are Linux error numbers. */
long runtime_call(long nr, unsigned long a, unsigned long b, unsigned long c,
                  unsigned long d, unsigned long e, unsigned long f);
void runtime_init(void);
void runtime_unmap_fb(void);
/* After runtime_init, clear memory before installing ELF images or stack.
   If a caller already zeroed the full region use runtime_user_zeroed instead. */
void runtime_clear_user(void);
void runtime_user_zeroed(void);
/* Save before switching PIDs. A failed save leaves the caller unchanged. */
int runtime_save(void);
void runtime_restore(void);
int runtime_pgid(void);
int runtime_sid(void);
int user_ok(unsigned long addr, unsigned long size);
int user_writable(unsigned long addr, unsigned long size);
int user_str(unsigned long addr, unsigned long max);

#endif
