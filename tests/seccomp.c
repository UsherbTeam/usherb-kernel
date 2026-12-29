/* SPDX-License-Identifier: GPL-2.0-only */
/* Guest-only. A task restricts its own harmless ID queries, never another
 * process. Compile against each distribution ABI's unmodified Linux UAPI. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../examples/session_filter.h"
#ifdef __x86_64__
#include <seccomp.h>
#include <ucontext.h>
#endif

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "seccomp check at %d failed, errno %d\n", __LINE__, errno); \
    _exit(80); } } while (0)
#define LENGTH(a) (sizeof(a) / sizeof((a)[0]))
#define RESULT(a) BPF_STMT(BPF_RET | BPF_K, (a))
#define LOAD(offset) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (offset))
#define EQ(value, t, f) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (value), (t), (f))
#define VALUE(x) offsetof(struct seccomp_data, x)
#define ALLOW RESULT(SECCOMP_RET_ALLOW)

#ifdef __i386__
#define THIS_ARCH AUDIT_ARCH_I386
#define SELF "/usr/bin/filter32"
#else
#define THIS_ARCH AUDIT_ARCH_X86_64
#define SELF "/usr/bin/filter64"
#endif

static long attach(struct sock_filter *code, unsigned length, unsigned flags)
{
    struct sock_fprog program = {length, code};
    return syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, flags, &program);
}

static long restrict_parent(unsigned action, unsigned flags)
{
    struct sock_filter code[] = {
        LOAD(VALUE(arch)), EQ(THIS_ARCH, 1, 0), RESULT(SECCOMP_RET_KILL_PROCESS),
        LOAD(VALUE(nr)), EQ(SYS_getppid, 0, 1), RESULT(action), ALLOW
    };
    return attach(code, LENGTH(code), flags);
}

static void denied(int expected)
{
    errno = 0;
    CHECK(syscall(SYS_getppid) == -1 && errno == expected);
}

static void report(unsigned depth)
{
    char info[2048], line[64];
    int fd = open("/proc/self/status", O_RDONLY);
    CHECK(fd >= 0);
    ssize_t n = read(fd, info, sizeof(info)-1);
    CHECK(n > 0 && !close(fd));
    info[n] = 0;
    snprintf(line, sizeof line, "\nSeccomp_filters:\t%u\n", depth);
    CHECK(strstr(info, line) && strstr(info, "\nNoNewPrivs:\t1\n") &&
          strstr(info, "\nSeccomp:\t2\n"));
}

static atomic_int stage;
static void *peer(void *arg)
{
    if (arg) {
        CHECK(!restrict_parent(SECCOMP_RET_ERRNO | ENODATA, 0));
        denied(ENODATA);
    }
    atomic_store(&stage, (int)syscall(SYS_gettid));
    while (atomic_load(&stage) > 0) sched_yield();
    CHECK(prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 2);
    denied(arg ? ENODATA : EACCES);
    return NULL;
}

static void sync_threads(int conflict)
{
    pthread_t thread;
    atomic_store(&stage, 0);
    CHECK(!pthread_create(&thread, NULL, peer, conflict ? &thread : NULL));
    while (!atomic_load(&stage)) sched_yield();
    int tid = atomic_load(&stage);
    CHECK(tid > 0);
    long rc = restrict_parent(SECCOMP_RET_ERRNO | EACCES, SECCOMP_FILTER_FLAG_TSYNC);
    if (conflict) {
        CHECK(rc == tid);
        CHECK(restrict_parent(SECCOMP_RET_KILL_PROCESS,
              SECCOMP_FILTER_FLAG_TSYNC | SECCOMP_FILTER_FLAG_TSYNC_ESRCH) < 0 && errno == ESRCH);
        CHECK(syscall(SYS_getppid) > 0);
    } else {
        CHECK(!rc);
        denied(EACCES);
    }
    atomic_store(&stage, -1);
    CHECK(!pthread_join(thread, NULL));
}

static int reap(pid_t pid)
{
    int status;
    pid_t rc;
    do rc = waitpid(pid, &status, 0); while (rc < 0 && errno == EINTR);
    CHECK(rc == pid);
    return status;
}

static void check_args(void)
{
    /* A harmless query ignores its six arguments. Match two distinct
     * registers including the upper half to distinguish the two ABIs. */
    struct sock_filter code[] = {
        LOAD(VALUE(nr)), EQ(SYS_getpid, 0, 10),
        LOAD(VALUE(args[5])), EQ(0x54321, 0, 8),
        LOAD(VALUE(args[3]) + 4), EQ(sizeof(long) == 8 ? 0x1234 : 0, 0, 6),
        LOAD(VALUE(args[3])), BPF_STMT(BPF_ST, 2),
        BPF_STMT(BPF_LDX | BPF_MEM, 2), BPF_STMT(BPF_ALU | BPF_ADD | BPF_X, 0),
        EQ(0x4444, 0, 1), RESULT(SECCOMP_RET_ERRNO | ERANGE), ALLOW
    };
    struct sock_fprog pg = {LENGTH(code), code};
    CHECK(!prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &pg, 0, 0));
    memset(code, 0, sizeof code);
    const unsigned long fourth = (unsigned long)0x123400002222ULL;
    CHECK(syscall(SYS_getpid, 0L, 0L, 0L, fourth, 0L, 0L) > 0);
    CHECK(syscall(SYS_getpid, 0L, 0L, 0L, fourth, 0L, 0x54321L) == -1 && errno == ERANGE);
}

#ifdef __x86_64__
static volatile sig_atomic_t traps;
static void handle_sys(int sig, siginfo_t *si, void *u)
{
    ucontext_t *ctx = u;
    if (sig != SIGSYS || si->si_signo != SIGSYS || si->si_code != 1 ||
        si->si_syscall != SYS_getppid || si->si_arch != AUDIT_ARCH_X86_64 ||
        si->si_errno != 42 || si->si_call_addr != (void *)ctx->uc_mcontext.gregs[REG_RIP] ||
        ctx->uc_mcontext.gregs[REG_RAX] != SYS_getppid) _exit(83);
    ctx->uc_mcontext.gregs[REG_RAX] = -ENOTCONN;
    ++traps;
}

static void check_trap(void)
{
    struct sigaction action = {.sa_sigaction = handle_sys, .sa_flags = SA_SIGINFO};
    CHECK(!sigemptyset(&action.sa_mask));
    CHECK(!sigaction(SIGSYS, &action, NULL));
    CHECK(!restrict_parent(SECCOMP_RET_TRAP | 42u, 0));
    denied(ENOTCONN);
    denied(ENOTCONN);
    CHECK(traps == 2);
}

static void check_library(void)
{
    /* Use the distribution's real BPF generator and load operation. */
    scmp_filter_ctx filter = seccomp_init(SCMP_ACT_ALLOW);
    CHECK(filter);
    CHECK(!seccomp_attr_set(filter, SCMP_FLTATR_CTL_TSYNC, 1));
    CHECK(!seccomp_rule_add(filter, SCMP_ACT_ERRNO(ENETDOWN), SCMP_SYS(getppid), 0));
    CHECK(!seccomp_load(filter));
    seccomp_release(filter);
    denied(ENETDOWN);
    report(1);
}
#endif

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--child")) {
        CHECK(prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == SECCOMP_MODE_FILTER);
        denied(EPERM);
        report(3);
        return 42;
    }
    CHECK(argc == 1 && getuid() == 1000);
    CHECK(prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 0);
    CHECK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 0);
    CHECK(restrict_parent(SECCOMP_RET_KILL_PROCESS, 0) < 0 && errno == EACCES);
    CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
    unsigned action = SECCOMP_RET_KILL_PROCESS;
    CHECK(!syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0, &action));
    action = SECCOMP_RET_USER_NOTIF;
    CHECK(syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0, &action) == -1 && errno == EOPNOTSUPP);
    struct sock_filter bad[][4] = {
        { LOAD(63), ALLOW, ALLOW, ALLOW },
        { LOAD(64), ALLOW, ALLOW, ALLOW },
        { BPF_STMT(BPF_JMP|BPF_JA, ~0U), ALLOW, ALLOW, ALLOW },
        { EQ(0, 3, 0), ALLOW, ALLOW, ALLOW },
        { EQ(0, 1, 0), BPF_STMT(BPF_ST, 0), BPF_STMT(BPF_LD|BPF_MEM, 0), ALLOW },
        { BPF_STMT(BPF_ALU|BPF_DIV|BPF_K, 0), ALLOW, ALLOW, ALLOW },
        { ALLOW, ALLOW, ALLOW, LOAD(0) },
        { RESULT(SECCOMP_RET_USER_NOTIF), ALLOW, ALLOW, ALLOW },
    };
    for (unsigned i = 0; i < LENGTH(bad); ++i)
        CHECK(attach(bad[i], LENGTH(bad[i]), 0) == -1 && errno == EINVAL);
    CHECK(prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 0);
#ifdef __x86_64__
    void (*checks[])(void) = {check_trap, check_library};
    for (unsigned i = 0; i < LENGTH(checks); ++i) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            checks[i]();
            _exit(0);
        }
        CHECK(reap(child) == 0);
    }
    puts("guest seccomp Linux libseccomp and SIGSYS context OK");
#endif
    sync_threads(1);
    sync_threads(0);
    report(1);
    check_args();
    CHECK(!restrict_parent(SECCOMP_RET_ERRNO | EPERM, 0));
    denied(EPERM);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        denied(EPERM);
        execl(SELF, SELF, "--child", (char *)NULL);
        _exit(81);
    }
    CHECK(reap(pid) == (42 << 8));
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!restrict_parent(SECCOMP_RET_KILL_PROCESS, 0));
        (void)syscall(SYS_getppid);
        _exit(82);
    }
    int status = reap(pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS);
    denied(EPERM);
    CHECK(!session_filter());
    report(4);
    denied(EPERM);
    CHECK(syscall(SYS_getpid, 0L, 0L, 0L, 0L, 0L, 0L) > 0);
    puts("guest session filter stacked with application rules OK");
    printf("guest seccomp %zu fork exec args TSYNC SIGSYS OK\n", sizeof(long)*8);
    return 0;
}
