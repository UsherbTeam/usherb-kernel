/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_ARCH_H
#define USHERB_ARCH_H
#ifdef NATIVE_DESKTOP
/* GDT entry 7, following the 16-byte TSS descriptor. */
#define USER32_CS 0x3b
/* Match the Linux x86-64 GDT indexes exported by set_thread_area. */
#define TLS32_FIRST 12
#define TLS32_COUNT 3
/* Supervisor-only page tables. The boot clear and frame allocator
   must agree on their extent even when IPC or task capacity changes. */
#define NATIVE_DISK_END_MIB 2880
#define NATIVE_DISK_ALIAS_GIB 80
#define NATIVE_IPC_END_MIB 570
#define NATIVE_SHM_SIZE_MIB 384
#define NATIVE_SPACES_MIB (NATIVE_IPC_END_MIB + NATIVE_SHM_SIZE_MIB)
#define NATIVE_SPACES_SIZE_MIB 92
#define NATIVE_NET_MIB (NATIVE_SPACES_MIB + NATIVE_SPACES_SIZE_MIB)
#define NATIVE_NET_SIZE_MIB 32
#define MNT_POOL_MIB (NATIVE_NET_MIB + NATIVE_NET_SIZE_MIB)
#define MNT_POOL_SIZE_MIB 16
/* The SVGA readback is never mapped into userspace. A frame is at most
   800*600*4 bytes. Keep it separate from DMA and the frame allocator. */
#define NATIVE_SVGA_MIB (MNT_POOL_MIB + MNT_POOL_SIZE_MIB)
#define NATIVE_SVGA_SIZE_MIB 2
#endif

#ifndef __ASSEMBLER__
#include <stdint.h>

/* Same layout for SYSCALL, preemption and return from a fault. */
struct regs {
    unsigned long rax, rdi, rsi, rdx, r10, r8, r9, rcx, r11;
    unsigned long rbx, rbp, r12, r13, r14, r15;
    unsigned long rip, cs, flags, rsp, ss;
};
void task_tick(struct regs *r);

void process_fault(unsigned vector);
_Noreturn void resume_task(const struct regs *frame);
void syscall_dispatch(struct regs *r);
#define INIT_PATH "/sbin/runit"
int start_init(void);
#ifdef NATIVE_DESKTOP
void process_init(void);
void int80_entry(void);
void int80_dispatch(struct regs *r);
void compat_reset(void);
void compat_save(void);
void compat_restore(void);
int launch_memfd(int fd, unsigned argc, const char *const argv[], const char *const env[]);
_Noreturn void enter_user32(uintptr_t ip, uintptr_t sp);
#endif
int process_wants_reboot(void);
int launch_bash(unsigned argc, const char *const argv[], const char *const env[]);

/* All argument strings must already be copied out of userspace. */
int launch_program(const char *path, unsigned argc, const char *const argv[],
                   const char *const env[]);
extern uint32_t package_bytes;

extern void (*const fault_handlers[32])(void);
void irq_wake(void);
void irq_timer(void);

#endif /* !__ASSEMBLER__ */
#endif
