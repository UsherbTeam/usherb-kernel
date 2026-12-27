/* SPDX-License-Identifier: GPL-2.0-only */
/* Native x86-64 glibc, dynamically linked with -pthread. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "pthreadcancel failed line %d: %s (errno %d)\n", \
            __LINE__, #x, errno); \
    return 1; } } while (0)

enum { CANCEL = 32 };
static volatile sig_atomic_t seen, bad;

static void inspect(int sig, siginfo_t *si, void *ctx)
{
    if (sig != CANCEL || !ctx || si->si_signo != CANCEL || si->si_code != SI_TKILL ||
        si->si_pid != getpid() || si->si_uid != getuid()) bad = 1;
    ++seen;
}

/* glibc reserves signal 32. Borrow its normal x86-64 restorer from a
   public action to check the kernel ABI before NPTL installs its handler. */
static int check_frame(void)
{
    struct action { unsigned long handler, flags, restorer, mask; } probe, saved;
    struct sigaction action = {.sa_sigaction = inspect, .sa_flags = SA_SIGINFO}, old;
    CHECK(!sigemptyset(&action.sa_mask));
    CHECK(!sigaction(SIGUSR1, &action, &old));
    CHECK(!syscall(SYS_rt_sigaction, SIGUSR1, NULL, &probe, 8));
    CHECK(!sigaction(SIGUSR1, &old, NULL));
    CHECK(!syscall(SYS_rt_sigaction, CANCEL, &probe, &saved, 8));
    unsigned long bit = 1UL << (CANCEL - 1), mask, pending;
    int pid = getpid(), tid = gettid();
    CHECK(!syscall(SYS_rt_sigprocmask, SIG_BLOCK, &bit, &mask, 8));
    CHECK(syscall(SYS_tgkill, pid + 1, tid, CANCEL) == -1 && errno == ESRCH);
    for (int i = 0; i < 2; ++i) CHECK(!syscall(SYS_tgkill, pid, tid, CANCEL));
    CHECK(!syscall(SYS_rt_sigpending, &pending, 8) && (pending & bit) && !seen);
    CHECK(!syscall(SYS_rt_sigprocmask, SIG_UNBLOCK, &bit, NULL, 8));
    CHECK(seen == 2 && !bad);
    CHECK(!syscall(SYS_rt_sigpending, &pending, 8) && !(pending & bit));
    CHECK(!syscall(SYS_rt_sigaction, CANCEL, &saved, NULL, 8));
    CHECK(!syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask, NULL, 8));
    return 0;
}

static int announce[2];
static atomic_int cleaned;

static void cleanup(void *arg)
{
    (void)arg;
    atomic_store(&cleaned, gettid());
}

static void *worker(void *arg)
{
    (void)arg;
    int tid = gettid();
    const struct timespec limit = {.tv_sec = 8};
    pthread_cleanup_push(cleanup, NULL);
    if (write(announce[1], &tid, sizeof tid) == sizeof tid)
        ppoll(NULL, 0, &limit, NULL);
    pthread_cleanup_pop(0);
    return NULL; /* Timeout or a plain EINTR must not count as cancellation. */
}

int main(void)
{
    CHECK(!check_frame());
    CHECK(!pipe(announce));
    for (int i = 0; i < 2; ++i) {
        pthread_t thread;
        atomic_store(&cleaned, 0);
        CHECK(!pthread_create(&thread, NULL, worker, NULL));
        struct pollfd p = {.fd = announce[0], .events = POLLIN};
        CHECK(poll(&p, 1, 5000) == 1 && (p.revents & POLLIN));
        int tid;
        CHECK(read(announce[0], &tid, sizeof tid) == sizeof tid && tid != gettid());
        /* Give the worker its turn even if the timer hit just after write. */
        CHECK(!sched_yield());
        CHECK(!pthread_cancel(thread));
        void *result;
        CHECK(!pthread_join(thread, &result));
        CHECK(result == PTHREAD_CANCELED && atomic_load(&cleaned) == tid);
    }
    close(announce[0]);
    close(announce[1]);
    puts("pthreadcancel OK");
    return 0;
}
