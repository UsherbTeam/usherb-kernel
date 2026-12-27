/* SPDX-License-Identifier: GPL-2.0-only */
/* Native x86-64 glibc probe for sigaltstack and the SIGCHLD restorer. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef SS_AUTODISARM
#define SS_AUTODISARM (1u << 31)
#endif
#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "sigstack FAIL line %d: %s (errno %d)\n", \
            __LINE__, #test, errno); \
    return 1; \
} } while (0)

enum { GUARD = 4096, BYTES = 64 * 1024 };
static volatile sig_atomic_t calls, received;

static void handler(int sig, siginfo_t *si, void *ptr)
{
    int saved = errno;
    ucontext_t *uc = ptr;
    volatile unsigned char marker;
    uintptr_t base = (uintptr_t)uc->uc_stack.ss_sp;
    uintptr_t interrupted = uc->uc_mcontext.gregs[REG_RSP];
    stack_t now, disable = { .ss_flags = SS_DISABLE };
    ++calls;
    if (sig == SIGCHLD && si->si_code == CLD_EXITED &&
        uc->uc_stack.ss_size == BYTES &&
        (uintptr_t)&marker - base < BYTES && (uintptr_t)ptr - base < BYTES &&
        interrupted - base >= BYTES && sigaltstack(NULL, &now) == 0) {
        if ((unsigned)uc->uc_stack.ss_flags == SS_AUTODISARM) {
            if (now.ss_flags == SS_DISABLE && sigaltstack(&disable, NULL) == 0)
                received = si->si_pid;
        } else if (uc->uc_stack.ss_flags == 0 && now.ss_flags == SS_ONSTACK &&
                   now.ss_sp == uc->uc_stack.ss_sp && now.ss_size == BYTES &&
                   sigaltstack(&disable, NULL) == -1 && errno == EPERM) {
            received = si->si_pid;
        }
    }
    errno = saved;
}

static int disabled(void)
{
    stack_t ss;
    return sigaltstack(NULL, &ss) == 0 && ss.ss_flags == SS_DISABLE;
}

static void *check_thread(void *arg)
{
    return disabled() ? NULL : arg;
}

static int matches(const stack_t *expected)
{
    stack_t ss;
    return sigaltstack(NULL, &ss) == 0 && ss.ss_flags == expected->ss_flags &&
           ss.ss_sp == expected->ss_sp && ss.ss_size == expected->ss_size;
}

int main(int argc, char **argv)
{
    CHECK(disabled());
    if (argc == 2 && !strcmp(argv[1], "--exec-check")) return 0;
    unsigned char *region = mmap(NULL, BYTES + 2 * GUARD, PROT_NONE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(region != MAP_FAILED);
    CHECK(mprotect(region + GUARD, BYTES, PROT_READ | PROT_WRITE) == 0);
    stack_t ss = { .ss_sp = region + GUARD, .ss_size = 1 }, old;
    CHECK(sigaltstack(&ss, NULL) == -1 && errno == ENOMEM);
    ss.ss_size = BYTES;
    ss.ss_flags = 8;
    CHECK(sigaltstack(&ss, NULL) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_sigaltstack, 1UL, NULL) == -1 && errno == EFAULT);
    CHECK(syscall(SYS_sigaltstack, NULL, 1UL) == -1 && errno == EFAULT);
    ss.ss_flags = 0;
    CHECK(sigaltstack(&ss, &old) == 0 && old.ss_flags == SS_DISABLE);

    pthread_t tid;
    void *result;
    CHECK(pthread_create(&tid, NULL, check_thread, &ss) == 0);
    CHECK(pthread_join(tid, &result) == 0 && result == NULL && matches(&ss));

    struct sigaction action = {0};
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NOCLDSTOP;
    action.sa_sigaction = handler;
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGCHLD, &action, NULL) == 0);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    for (int i = 0; i < 2; ++i) {
        CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
        if (i) {
            ss.ss_flags = (int)SS_AUTODISARM;
            CHECK(sigaltstack(&ss, NULL) == 0);
        }
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            if (!matches(&ss)) _exit(80);
            if (!i) _exit(0);
            execl("/usr/bin/sigstack", "sigstack", "--exec-check", (char *)NULL);
            _exit(81);
        }
        siginfo_t info;
        CHECK(waitid(P_PID, child, &info, WEXITED | WNOWAIT) == 0);
        CHECK(info.si_code == CLD_EXITED && info.si_status == 0 && calls == i);
        CHECK(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0);
        CHECK(calls == i + 1 && received == child && matches(&ss));
        CHECK(waitpid(child, NULL, 0) == child);
    }
    stack_t disable = { .ss_flags = SS_DISABLE };
    CHECK(sigaltstack(&disable, &old) == 0 && old.ss_sp == ss.ss_sp && disabled());
    CHECK(munmap(region, BYTES + 2 * GUARD) == 0);
    puts("sigstack OK");
    return 0;
}
