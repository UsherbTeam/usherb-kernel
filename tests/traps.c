/* SPDX-License-Identifier: GPL-2.0-only */
/* Native amd64 synchronous signal frames on the low alternate stack used
   by Wine's TEB. Exercise a private guard page, UD2 and INT3. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include "../desktop.h"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "traps line %d failed (%s), errno %d\n", __LINE__, #x, errno); \
    _exit(1); } } while (0)
#define STRINGIFY_(x) #x
#define STRINGIFY(x) STRINGIFY_(x)
/* Keep the signal path independent of stdio, malloc and locks. */
#define REQUIRE(x) do { if (!(x)) { \
    static const char message[] = "traps signal line " STRINGIFY(__LINE__) " failed\n"; \
    ssize_t result = write(STDERR_FILENO, message, sizeof message - 1); \
    (void)result; _exit(1); } } while (0)

#define PAGE 4096UL
#define BLOCK 0x7ffc0000UL
#define STACK (BLOCK + 0x3800)
#define BYTES (0x10000UL - 0x3800)
#define COOKIE 0x1234567887654321UL
static volatile sig_atomic_t delivered;
static uint32_t *page;

static void handler(int sig, siginfo_t *info, void *raw)
{
    volatile unsigned char marker;
    ucontext_t *uc = raw;
    greg_t *g = uc->uc_mcontext.gregs;
    stack_t now;
    REQUIRE(info->si_signo == sig);
    REQUIRE((uintptr_t)&marker - STACK < BYTES && (uintptr_t)raw - STACK < BYTES);
    REQUIRE((uintptr_t)raw <= STACK + BYTES - sizeof(ucontext_t));
    REQUIRE((uintptr_t)uc->uc_stack.ss_sp == STACK && uc->uc_stack.ss_size == BYTES);
    REQUIRE(!sigaltstack(NULL, &now) && now.ss_flags == SS_ONSTACK);
    if (sig == SIGTRAP) {
        REQUIRE(delivered == 2 && info->si_code == SI_KERNEL && !info->si_addr);
        REQUIRE(g[REG_TRAPNO] == 3 && !g[REG_ERR]);
        REQUIRE(((const unsigned char *)(uintptr_t)g[REG_RIP])[-1] == 0xcc);
        g[REG_RAX] = 123;
        delivered = 3;
        return;
    }
    if (sig == SIGSEGV) {
        REQUIRE(!delivered && info->si_code == SEGV_ACCERR && info->si_addr == page);
        REQUIRE(g[REG_TRAPNO] == 14 && (g[REG_ERR] & 7) == 5); /* user read, present */
        REQUIRE((uintptr_t)g[REG_CR2] == (uintptr_t)page);
        REQUIRE(!syscall(SYS_mprotect, page, PAGE, PROT_READ | PROT_WRITE));
        delivered = 1;
        return; /* retry the original load */
    }
    REQUIRE(sig == SIGILL && delivered == 1 && info->si_code == ILL_ILLOPN);
    REQUIRE((uintptr_t)info->si_addr == (uintptr_t)g[REG_RIP]);
    REQUIRE(g[REG_TRAPNO] == 6 && g[REG_ERR] == 0);
    g[REG_RIP] += 2; /* UD2 */
    g[REG_RAX] = COOKIE;
    delivered = 2;
}

int main(void)
{
    CHECK(getuid() == DESKTOP_UID);
    const int flags = MAP_ANONYMOUS | MAP_PRIVATE;
    void *block = mmap((void *)BLOCK, 0x10000, PROT_READ | PROT_WRITE,
                       flags | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(block == (void *)BLOCK);
    stack_t alt = { .ss_sp = (void *)STACK, .ss_size = BYTES };
    stack_t bad = { .ss_sp = (void *)(0x7fff0000UL - PAGE), .ss_size = 2 * PAGE };
    CHECK(sigaltstack(&bad, NULL) == -1 && errno == EFAULT);
    CHECK(!sigaltstack(&alt, NULL));
    struct sigaction action = {0};
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    action.sa_sigaction = handler;
    sigemptyset(&action.sa_mask);
    CHECK(!sigaction(SIGSEGV, &action, NULL) && !sigaction(SIGILL, &action, NULL));
    CHECK(!sigaction(SIGTRAP, &action, NULL));

    page = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, flags, -1, 0);
    CHECK(page != MAP_FAILED);
    *(volatile uint32_t *)page = 0x745a23d1;
    CHECK(!mprotect(page, PAGE, PROT_NONE));
    uint32_t value = *(volatile uint32_t *)page;
    CHECK(delivered == 1 && value == 0x745a23d1);
    *(volatile uint32_t *)page = 42;
    CHECK(*page == 42);

    unsigned long returned = 0;
    __asm__ volatile ("ud2" : "+a"(returned) :: "memory");
    CHECK(delivered == 2 && returned == COOKIE);
    __asm__ volatile ("int3" : "+a"(returned) :: "memory");
    CHECK(delivered == 3 && returned == 123);
    stack_t disable = { .ss_flags = SS_DISABLE }, old;
    CHECK(!sigaltstack(&disable, &old) && !old.ss_flags && old.ss_sp == alt.ss_sp);
    CHECK(!munmap(page, PAGE) && !munmap(block, 0x10000));
    puts("guest traps OK");
    return 0;
}
