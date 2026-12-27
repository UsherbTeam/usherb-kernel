/* SPDX-License-Identifier: GPL-2.0-only */
/* Test-only x86-64 ELF, no libc. The VM harness bounds deadlocks: the
   handshake deliberately cannot finish with a syscall-only scheduler. */
#include <asm/errno.h>
#include <linux/mman.h>
#include <asm/prctl.h>
#include <asm/unistd.h>
#include <linux/futex.h>
#include <linux/memfd.h>
#include <linux/wait.h>

static long sys(long nr, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile ("syscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c),
                      "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "cc", "memory");
    return nr;
}

#define call(n, a, b, c) sys(__NR_##n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define CHECK(ok) do { if (!(ok)) fail(__LINE__); } while (0)

struct control { int turn, error, gate, ready; };
_Static_assert(__builtin_offsetof(struct control, error) == 4, "exchange error offset");
static volatile struct control *shared;

static _Noreturn void done(int status)
{
    call(exit, status, 0, 0);
    __builtin_unreachable();
}

static _Noreturn void fail(int line)
{
    if (shared) {
        if (shared->error) line = shared->error;
        shared->error = line;
    }
    done(line);
}

static unsigned long tls_value(void)
{
    unsigned long value;
    __asm__ volatile ("movq %%fs:0, %0" : "=r"(value) :: "memory");
    return value;
}

/* Set register canaries BEFORE publishing the turn, then wait for the other
   process. No syscall, signal, sleep or yield in this round trip. In
   particular RCX and R11 must survive IRQ frames despite syscall clobbers. */
extern int exchange(volatile struct control *, int turn, unsigned long token);
__asm__(
    ".text\n"
    ".globl exchange\n"
    ".type exchange,@function\n"
    "exchange:\n"
    "movq %rdx, %rcx\n"
    "movq %rdx, %r11\n"
    "notq %r11\n"
    "movq %rdx, %xmm15\n"
    "movl %esi, (%rdi)\n"
    "incl %esi\n"
    "xorl %eax, %eax\n"
    "1: pause\n"
    "cmpl $0, 4(%rdi)\n"
    "jne 2f\n"
    "cmpl %esi, (%rdi)\n"
    "jne 1b\n"
    "cmpq %rdx, %rcx\n"
    "jne 2f\n"
    "notq %r11\n"
    "cmpq %rdx, %r11\n"
    "jne 2f\n"
    "movq %xmm15, %r8\n"
    "cmpq %rdx, %r8\n"
    "sete %al\n"
    "2: ret\n"
    ".size exchange, .-exchange\n"
);

void _start(void)
{
    const int rw = PROT_READ | PROT_WRITE;
    const unsigned long parent_tag = 0x1122334455667788UL;
    const unsigned long child_tag = 0x9988776655443322UL;
    long fd = call(memfd_create, "taskabi", MFD_CLOEXEC, 0);
    CHECK(fd >= 0);
    CHECK(!call(ftruncate, fd, 8192, 0));
    long base = sys(__NR_mmap, 0, 8192, rw, MAP_SHARED, fd, 0);
    long alias = sys(__NR_mmap, 0, 4096, rw, MAP_SHARED, fd, 4096);
    CHECK(base > 0 && alias > 0 && alias != base + 4096);
    CHECK(!call(close, fd, 0, 0));
    shared = (void *)(base + 4096);
    volatile struct control *other = (void *)alias;
    CHECK(!shared->turn && !shared->error && !shared->ready && !shared->gate);
    shared->gate = 42;
    CHECK(other->gate == 42);

    /* Leave page 2 clean in the parent. Page 1 and FS are inherited. */
    long area = sys(__NR_mmap, 0, 8192, rw, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(area > 0);
    volatile unsigned long *private = (void *)area;
    private[0] = parent_tag;
    CHECK(!call(arch_prctl, ARCH_SET_FS, area, 0));
    CHECK(tls_value() == parent_tag);

    long pid = call(fork, 0, 0, 0);
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(tls_value() == parent_tag && private[0] == parent_tag);
        private[0] = 123;
        private[512] = child_tag;
        CHECK(!call(arch_prctl, ARCH_SET_FS, area + 4096, 0));
        while (!shared->turn && !shared->error) __asm__ volatile ("pause");
        CHECK(!shared->error && shared->turn == 1);
        CHECK(exchange(shared, 2, child_tag));
        CHECK(exchange(shared, 4, child_tag));
        CHECK(tls_value() == child_tag && private[0] == 123);
        shared->ready = 1;
        CHECK(!call(futex, &other->gate, FUTEX_WAIT, 42));
        CHECK(tls_value() == child_tag);
        done(37);
    }

    int status = -1;
    CHECK(call(wait4, pid, &status, WNOHANG) == 0);
    CHECK(exchange(shared, 1, parent_tag));
    CHECK(exchange(shared, 3, parent_tag));
    CHECK(private[0] == parent_tag && !private[512] && tls_value() == parent_tag);
    shared->turn = 5;

    /* Avoid assuming which task runs between ready=1 and FUTEX_WAIT. Only
       a real wake on the alias of the same memfd word satisfies the test. */
    while (!shared->ready && !shared->error) __asm__ volatile ("pause");
    for (;;) {
        CHECK(!shared->error);
        long woken = call(futex, &shared->gate, FUTEX_WAKE, 1);
        if (woken == 1) break;
        CHECK(!woken && !call(sched_yield, 0, 0, 0));
    }
    CHECK(call(wait4, pid, &status, 0) == pid);
    CHECK(!shared->error && status == (37 << 8));
    CHECK(call(wait4, pid, &status, WNOHANG) == -ECHILD);
    CHECK(!call(munmap, alias, 4096, 0));

    /* Reuse the released child slot. No prior private data may leak. */
    long next = call(fork, 0, 0, 0);
    CHECK(next >= 0 && next != pid);
    if (!next) {
        CHECK(!private[512] && tls_value() == parent_tag);
        CHECK(shared->turn == 5 && shared->gate == 42);
        shared->turn = 6;
        done(0);
    }
    CHECK(call(wait4, next, &status, 0) == next);
    CHECK(!shared->error && !status && shared->turn == 6);
    CHECK(!call(arch_prctl, ARCH_SET_FS, 0, 0));
    CHECK(!call(munmap, area, 8192, 0));
    shared = 0;
    CHECK(!call(munmap, base, 8192, 0));
    done(0);
}
