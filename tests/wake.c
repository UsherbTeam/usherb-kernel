/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "wake test line %d failed: %s (errno %d)\n", __LINE__, #test, errno); \
    _exit(1); } } while (0)

static unsigned first, second;

static long wake(unsigned *target, unsigned code)
{
    /* Legacy FUTEX_WAKE_OP checks the count after the first matching waiter. */
    return syscall(SYS_futex, &first, FUTEX_WAKE_OP_PRIVATE, 0, 0, target, code);
}

static void *waiter(void *arg)
{
    unsigned *word = arg;
    struct timespec limit = {10, 0};
    for (;;) {
        unsigned expected = __atomic_load_n(word, __ATOMIC_RELAXED);
        long rc = syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, expected, &limit, NULL, 0);
        if (!rc) return NULL;
        CHECK(errno == EAGAIN);
    }
}

static void queues(void)
{
    pthread_t a, b;
    second = ~0u;
    CHECK(!pthread_create(&a, NULL, waiter, &first));
    CHECK(!pthread_create(&b, NULL, waiter, &second));

    /* The comparison is false, so only the first queue may wake. Retry
       if the worker has not yet entered the kernel. */
    long n = 0;
    for (int i = 0; i < 10000 && !n; ++i) {
        sched_yield();
        n = wake(&second, FUTEX_OP(FUTEX_OP_SET, -1, FUTEX_OP_CMP_GE, 0));
        CHECK(n == 0 || n == 1);
    }
    CHECK(n == 1 && !pthread_join(a, NULL));

    /* The comparison must see -1 rather than the replacement zero. If
       the waiter arrives late, reset without waking on the old zero. */
    n = 0;
    for (int i = 0; i < 10000 && !n; ++i) {
        sched_yield();
        n = wake(&second, FUTEX_OP(FUTEX_OP_SET, 0, FUTEX_OP_CMP_LT, 0));
        CHECK(n == 0 || n == 1);
        if (!n) CHECK(!wake(&second, FUTEX_OP(FUTEX_OP_SET, -1, FUTEX_OP_CMP_LT, 0)));
    }
    CHECK(n == 1 && !pthread_join(b, NULL));
    CHECK(!second);
}

int main(void)
{
    second = 17;
    CHECK(!wake(&second, 0) && !second);
    unsigned shift_or = FUTEX_OP_OR | FUTEX_OP_OPARG_SHIFT;
    CHECK(!wake(&second, FUTEX_OP(shift_or, 31, FUTEX_OP_CMP_NE, -1)));
    CHECK(second == 0x80000000u);
    CHECK(!wake(&second, FUTEX_OP(FUTEX_OP_ADD, -1, FUTEX_OP_CMP_LE, 0)));
    CHECK(second == 0x7fffffffu);
    CHECK(!wake(&second, FUTEX_OP(FUTEX_OP_ANDN, 15, FUTEX_OP_CMP_GT, -1)));
    CHECK(second == 0x7ffffff0u);
    CHECK(!wake(&second, FUTEX_OP(FUTEX_OP_XOR, -1, FUTEX_OP_CMP_EQ, 0)));
    CHECK(second == 0x8000000fu);
    CHECK(wake(&second, FUTEX_OP(7, 0, 0, 0)) == -1 && errno == ENOSYS);
    CHECK(wake((unsigned *)((char *)&second + 1), 0) == -1 && errno == EINVAL);
    unsigned *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(ro != MAP_FAILED);
    CHECK(wake(ro, FUTEX_OP(FUTEX_OP_SET, 1, 0, 0)) == -1 && errno == EFAULT);
    CHECK(!munmap(ro, 4096));
    queues();
    puts("waketest OK");
    return 0;
}
