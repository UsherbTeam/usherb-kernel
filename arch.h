/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_ARCH_H
#define USHERB_ARCH_H
#include <stdint.h>

/* Order matches the stack frame in syscall_entry. rcx is userspace RIP,
   r11 is the saved flags word. The handler may replace the whole frame. */
struct regs {
    unsigned long rax, rdi, rsi, rdx, r10, r8, r9, rcx, r11, rsp;
    unsigned long rbx, rbp, r12, r13, r14, r15;
};

void process_fault(unsigned vector);
_Noreturn void resume_parent(const struct regs *frame);
void syscall_dispatch(struct regs *r);
#define INIT_PATH "/sbin/runit"
int start_init(void);
int process_wants_reboot(void);
int launch_bash(unsigned argc, const char *const argv[], const char *const env[]);

/* All argument strings must already be copied out of userspace. */
int launch_program(const char *path, unsigned argc, const char *const argv[],
                   const char *const env[]);
extern uint32_t package_bytes;

extern void (*const fault_handlers[32])(void);
void irq_wake(void);
void irq_timer(void);

#endif
