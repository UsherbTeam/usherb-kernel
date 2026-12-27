/* SPDX-License-Identifier: GPL-2.0-only */
/* Compile as a dynamic -m32 program against the same glibc as elf32pie. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "signals32 failed line %d errno=%d\n", __LINE__, errno); \
    return 1; } } while (0)
_Static_assert(sizeof(void *) == 4 && sizeof(struct robust_list_head) == 12, "build -m32");
struct action { uint32_t handler, flags, restorer, low, high; };
struct lock { uint32_t owner; struct robust_list link; };

static int actions(void)
{
    struct action ignore = {1, SA_RESTART, 0, ~0u, 0xa1234567}, saved, old;
    CHECK(!syscall(SYS_rt_sigaction, SIGTERM, &ignore, &saved, 8));
    CHECK(!syscall(SYS_rt_sigaction, SIGTERM, NULL, &old, 8));
    const uint32_t unmaskable = (1u << (SIGKILL - 1)) | (1u << (SIGSTOP - 1));
    CHECK(old.handler == 1 && old.flags == SA_RESTART);
    CHECK(old.low == ~unmaskable && old.high == ignore.high);
    CHECK(syscall(SYS_rt_sigaction, SIGKILL, &ignore, NULL, 8) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_rt_sigaction, SIGTERM, NULL, &old, 4) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_rt_sigaction, SIGTERM, &saved, (void *)1, 8) == -1 && errno == EFAULT);
    /* A request for an unsupported handler must leave the disposition alone. */
    struct action other = {.handler = (uintptr_t)actions};
    CHECK(syscall(SYS_rt_sigaction, SIGTERM, &other, NULL, 8) == -1 && errno == ENOSYS);
    CHECK(!kill(getpid(), SIGTERM));
    CHECK(!syscall(SYS_rt_sigaction, SIGTERM, &saved, &old, 8) && old.handler == 1);

    struct sigaction action = {.sa_handler = SIG_DFL, .sa_flags = SA_NOCLDWAIT};
    CHECK(!sigemptyset(&action.sa_mask));
    CHECK(!sigaction(SIGCHLD, &action, NULL));
    int pid = syscall(SYS_fork);
    CHECK(pid >= 0);
    if (!pid) _exit(0);
    CHECK(syscall(SYS_waitpid, pid, NULL, 0) == -1 && errno == ECHILD);
    action.sa_flags = 0;
    CHECK(!sigaction(SIGCHLD, &action, NULL));
    return 0;
}

static struct lock worker_lock;
static int child_tid;
static unsigned char stack[32768] __attribute__((aligned(16)));
static const uint64_t bit = 1ULL << 45;

static int worker(void *arg)
{
    (void)arg;
    uint64_t old;
    struct robust_list_head *ptr, head;
    size_t size;
    if (syscall(SYS_rt_sigprocmask, SIG_UNBLOCK, &bit, &old, 8) || !(old & bit) ||
        syscall(SYS_get_robust_list, 0, &ptr, &size) || ptr || size != sizeof head)
        return 2;
    head.list.next = &worker_lock.link;
    head.futex_offset = -(long)offsetof(struct lock, link);
    head.list_op_pending = NULL;
    worker_lock.link.next = &head.list;
    worker_lock.owner = syscall(SYS_gettid) | FUTEX_WAITERS;
    if (syscall(SYS_set_robust_list, &head, sizeof head)) return 3;
    /* Exit while this stack frame is still alive. */
    syscall(SYS_exit, 0);
    return 4;
}

static int thread_exit(void)
{
    struct robust_list_head *saved, *query, head = {0};
    head.list.next = &head.list;
    size_t size;
    CHECK(!syscall(SYS_get_robust_list, 0, &saved, &size) && size == sizeof head);
    CHECK(syscall(SYS_set_robust_list, &head, size - 1) == -1 && errno == EINVAL);
    CHECK(!syscall(SYS_set_robust_list, &head, size));
    uint64_t before, after;
    CHECK(!syscall(SYS_rt_sigprocmask, SIG_BLOCK, &bit, &before, 8));
    int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
    int tid = clone(worker, stack + sizeof stack, flags, NULL, &child_tid, NULL, &child_tid);
    CHECK(tid > 0);
    for (unsigned i = 0; i < 2048 && __atomic_load_n(&child_tid, __ATOMIC_ACQUIRE); ++i)
        CHECK(!sched_yield());
    CHECK(!__atomic_load_n(&child_tid, __ATOMIC_ACQUIRE));
    CHECK(worker_lock.owner == (FUTEX_OWNER_DIED | FUTEX_WAITERS));
    CHECK(!syscall(SYS_rt_sigprocmask, SIG_SETMASK, &before, &after, 8) && (after & bit));
    CHECK(!syscall(SYS_get_robust_list, syscall(SYS_gettid), &query, &size) && query == &head);
    CHECK(!syscall(SYS_set_robust_list, saved, size));
    return 0;
}

enum mode { EXIT, READ_ONLY, EXEC64 };

static int group_exit(enum mode mode)
{
    int fd = memfd_create("locks", MFD_CLOEXEC);
    CHECK(fd >= 0 && !ftruncate(fd, 4096));
    struct lock *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(m != MAP_FAILED && !close(fd));
    int parent = getpid();
    int pid = syscall(SYS_fork);
    CHECK(pid >= 0);
    if (!pid) {
        struct robust_list_head head, *p;
        size_t size;
        if (syscall(SYS_get_robust_list, 0, &p, &size) || p) _exit(2);
        head.list.next = &m[0].link;
        head.futex_offset = -(long)offsetof(struct lock, link);
        head.list_op_pending = &m[2].link;
        m[0].link.next = &m[1].link;
        m[1].link.next = &head.list;
        m[0].owner = m[2].owner = syscall(SYS_gettid);
        m[1].owner = parent;
        if (syscall(SYS_set_robust_list, &head, sizeof head)) _exit(3);
        if (mode == READ_ONLY && mprotect(m, 4096, PROT_READ)) _exit(4);
        if (mode == EXEC64) {
            char *argv[] = {"bash", "--noprofile", "--norc", "-c", "exit 0", NULL};
            char *env[] = {"PATH=/bin:/usr/bin", "HOME=/tmp", "LC_ALL=C", NULL};
            execve("/bin/bash", argv, env);
            _exit(5);
        }
        _exit(0);
    }
    int status;
    CHECK(syscall(SYS_waitpid, pid, &status, 0) == pid && status == 0);
    uint32_t expect = mode == READ_ONLY ? (uint32_t)pid : FUTEX_OWNER_DIED;
    CHECK(m[0].owner == expect && m[1].owner == (uint32_t)parent && m[2].owner == expect);
    CHECK(!munmap(m, 4096));
    return 0;
}

static int timed_waits(void)
{
    unsigned val = 0;
    int32_t old[2] = {0, 2000000};
    struct { int64_t sec; int32_t ns; uint32_t padding; } wide = {0, 2000000, ~0u};
    CHECK(syscall(240, &val, FUTEX_WAIT_PRIVATE, 0, old, NULL, 0) == -1 && errno == ETIMEDOUT);
    CHECK(syscall(422, &val, FUTEX_WAIT_PRIVATE, 0, &wide, NULL, 0) == -1 && errno == ETIMEDOUT);
    old[1] = 1000000000;
    CHECK(syscall(240, &val, FUTEX_WAIT_PRIVATE, 0, old, NULL, 0) == -1 && errno == EINVAL);
    CHECK(syscall(240, &val, FUTEX_WAIT_PRIVATE, 0, (void *)1, NULL, 0) == -1 && errno == EFAULT);
    old[1] = 0;
    CHECK(syscall(240, &val, FUTEX_WAIT_BITSET_PRIVATE | FUTEX_CLOCK_REALTIME, 0,
                  old, NULL, FUTEX_BITSET_MATCH_ANY) == -1 && errno == ETIMEDOUT);

    /* Exercise the same glibc path as applications waiting for another thread. */
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
    struct timespec deadline;
    CHECK(!pthread_mutex_lock(&lock) && !clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_nsec += 20000000;
    if (deadline.tv_nsec >= 1000000000) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000;
    }
    CHECK(pthread_cond_timedwait(&ready, &lock, &deadline) == ETIMEDOUT);
    CHECK(!pthread_mutex_unlock(&lock) && !pthread_cond_destroy(&ready));
    CHECK(!pthread_mutex_destroy(&lock));
    puts("i386 timed futex and glibc condition variable OK");
    return 0;
}

int main(void)
{
    if (timed_waits() || actions() || thread_exit() || group_exit(EXIT) ||
        group_exit(READ_ONLY) || group_exit(EXEC64)) return 1;
    puts("signals32 OK");
    return 0;
}
