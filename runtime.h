/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_RUNTIME_H
#define USHERB_RUNTIME_H

#define RUNTIME_SLOTS 8

/* Linux x86-64 register order. Negative results are Linux error numbers. */
long runtime_call(long nr, unsigned long a, unsigned long b, unsigned long c,
                  unsigned long d, unsigned long e, unsigned long f);
void runtime_init(void);
void runtime_unmap_fb(void);
void runtime_unmap_shared(void);
/* After runtime_init, clear memory before installing ELF images or stack.
   If a caller already zeroed the full region use runtime_user_zeroed instead. */
void runtime_clear_user(void);
void runtime_user_zeroed(void);
/* Slot zero starts on first init. Fork keeps the parent active. Drop the
   active slot only on exit, then switch to a live task before user return.
   Pass RUNTIME_SLOTS for a task with no live parent. */
int runtime_fork(unsigned slot, int child_pid, unsigned long clear_tid);
/* Each thread has a scheduler slot. Sharing the owner's memory does not
   allocate a second set of pages. Use ~0UL for inherited FS. */
void runtime_clone_thread(unsigned slot, int tid, unsigned long tls, unsigned long clear_tid);
void runtime_thread_exit(void);
void runtime_switch(unsigned slot);
void runtime_drop(unsigned parent_slot);
int runtime_no_zombie(unsigned parent);
int runtime_disposition(unsigned slot, unsigned sig);
int runtime_pgid(void);
int runtime_sid(void);
int user_ok(unsigned long addr, unsigned long size);
int user_writable(unsigned long addr, unsigned long size);
int user_str(unsigned long addr, unsigned long max);

#endif
