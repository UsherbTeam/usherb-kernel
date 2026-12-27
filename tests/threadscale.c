/* SPDX-License-Identifier: GPL-2.0-only */
/* Hold more than 255 joinable glibc threads in one native address space. */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { THREADS = 288, STACK = 128 * 1024 };
static struct worker {
    pthread_t thread;
    unsigned token;
    pid_t tid;
    uintptr_t tls;
} workers[THREADS];
static _Thread_local volatile unsigned tag = 7;
static atomic_uint arrived, gate;
static unsigned target;
static struct timespec deadline;
_Static_assert(sizeof(atomic_uint) == 4, "futex word");

static void fail(const char *where, int index, int error)
{
    fprintf(stderr, "threadscale FAIL %s at %d, error %d, arrived %u/%u\n",
            where, index, error, atomic_load(&arrived), target);
    /* A failed create cannot reach the barrier. Terminate the whole group. */
    _exit(1);
}

/* Absolute monotonic cutoff shared by both futex queues and all joins.
   A wake between the load and wait is handled by the kernel's EAGAIN. */
static int wait_for(atomic_uint *word, unsigned value)
{
    unsigned seen;
    while ((seen = atomic_load(word)) != value) {
        long rc = syscall(SYS_futex, word, FUTEX_WAIT_BITSET_PRIVATE, seen,
                          &deadline, NULL, FUTEX_BITSET_MATCH_ANY);
        if (rc < 0 && errno != EAGAIN && errno != EINTR) return errno;
    }
    return 0;
}

static long wake(atomic_uint *word, int count)
{
    return syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0);
}

static void *run(void *arg)
{
    struct worker *w = arg;
    int fresh = tag == 7;
    tag = w->token;
    w->tls = (uintptr_t)&tag;
    w->tid = gettid();
    if (atomic_fetch_add(&arrived, 1) + 1 == target && wake(&arrived, 1) < 0)
        return NULL;
    if (wait_for(&gate, 1) || !fresh || tag != w->token || w->tid != gettid())
        return NULL;
    return w;
}

static void batch(const pthread_attr_t *attr, unsigned count, unsigned first)
{
    target = count;
    atomic_store(&arrived, 0);
    atomic_store(&gate, 0);
    if (clock_gettime(CLOCK_MONOTONIC, &deadline)) fail("clock", 0, errno);
    deadline.tv_sec += 30;
    for (unsigned i = 0; i < count; ++i) {
        workers[i].token = first + i;
        int rc = pthread_create(&workers[i].thread, attr, run, &workers[i]);
        if (rc) fail("create", i, rc);
    }
    int rc = wait_for(&arrived, count);
    if (rc) fail("ready", 0, rc);
    /* All workers have published their TIDs and initialized TLS. Keep the
       gate closed while checking that live slots never alias one another. */
    for (unsigned i = 0; i < count; ++i) {
        if (workers[i].tid <= 0 || workers[i].tls == (uintptr_t)&tag)
            fail("identity", i, 0);
        for (unsigned j = 0; j < i; ++j)
            if (workers[i].tid == workers[j].tid || workers[i].tls == workers[j].tls)
                fail("duplicate", i, j);
    }
    /* Give a preempted last arrival a turn to enter the kernel. Count
       sleepers using the actual wake result, not the user-mode barrier. */
    const struct timespec settle = { .tv_nsec = 5000000 };
    if (nanosleep(&settle, NULL)) fail("sleep", 0, errno);
    atomic_store(&gate, 1);
    long woken = wake(&gate, INT_MAX);
    if (woken < 0) fail("wake", 0, errno);
    if (count == THREADS && woken < 270) fail("sleepers", woken, 0);
    for (unsigned i = 0; i < count; ++i) {
        void *result = NULL;
        rc = pthread_clockjoin_np(workers[i].thread, &result, CLOCK_MONOTONIC, &deadline);
        if (rc || result != &workers[i]) fail("join", i, rc);
    }
    if (tag != 7) fail("leader TLS", 0, 0);
    printf("threadscale joined %u, woke %ld waiting threads\n", count, woken);
}

int main(void)
{
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc) fail("attributes", 0, rc);
    rc = pthread_attr_setstacksize(&attr, STACK);
    if (rc) fail("stack", 0, rc);
    batch(&attr, THREADS, 1000);
    batch(&attr, 16, 2000);
    rc = pthread_attr_destroy(&attr);
    if (rc) fail("destroy", 0, rc);
    return puts("threadscale OK") < 0;
}
