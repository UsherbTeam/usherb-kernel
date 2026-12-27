/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "thread test line %d failed: %s (errno %d)\n", __LINE__, #test, errno); \
    _exit(1); } } while (0)
enum { WORKERS = 3, ROUNDS = 8, STEPS = 250 };
static _Thread_local int tag = 7;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int go, ready, counter, fd[2];
static pid_t tids[WORKERS], pid;

static void *worker(void *arg)
{
    uintptr_t n = (uintptr_t)arg;
    CHECK(tag == 7 && getpid() == pid && gettid() != pid);
    tag = 10 + n;
    tids[n] = gettid();
    char path[80];
    snprintf(path, sizeof path, "/proc/%d/task/%d/status", pid, tids[n]);
    int info = open(path, O_RDONLY);
    CHECK(info >= 0);
    char data[1024] = {0};
    CHECK(read(info, data, sizeof(data)-1) > 0 && strstr(data, "Tgid:"));
    CHECK(close(info) == 0);
    CHECK(!pthread_mutex_lock(&lock));
    ++ready;
    CHECK(!pthread_cond_broadcast(&cv));
    while (!go) CHECK(!pthread_cond_wait(&cv, &lock));
    CHECK(!pthread_mutex_unlock(&lock));
    for (int i = 0; i < STEPS; ++i) {
        CHECK(!pthread_mutex_lock(&lock));
        ++counter;
        CHECK(!pthread_mutex_unlock(&lock));
        if (!(i % 50)) sched_yield();
        CHECK(tag == 10 + (int)n && gettid() == tids[n]);
    }
    char byte = 'a' + n;
    CHECK(write(fd[1], &byte, 1) == 1);
    return (void *)(n + 42);
}

int main(void)
{
    pid = getpid();
    CHECK(gettid() == pid && pipe(fd) == 0);
    pthread_attr_t attr;
    CHECK(!pthread_attr_init(&attr));
    CHECK(!pthread_attr_setstacksize(&attr, 512 * 1024));
    for (int r = 0; r < ROUNDS; ++r) {
        pthread_t threads[WORKERS];
        ready = go = 0;
        for (uintptr_t i = 0; i < WORKERS; ++i) {
            int rc = pthread_create(&threads[i], &attr, worker, (void *)i);
            if (rc) fprintf(stderr, "pthread_create: %d\n", rc);
            CHECK(!rc);
        }
        CHECK(!pthread_mutex_lock(&lock));
        while (ready != WORKERS) CHECK(!pthread_cond_wait(&cv, &lock));
        CHECK(tids[0] != tids[1] && tids[1] != tids[2] && tids[0] != tids[2]);
        go = 1;
        CHECK(!pthread_cond_broadcast(&cv));
        CHECK(!pthread_mutex_unlock(&lock));
        unsigned seen = 0;
        for (uintptr_t i = 0; i < WORKERS; ++i) {
            void *result;
            CHECK(!pthread_join(threads[i], &result) && (uintptr_t)result == i + 42);
            char c;
            CHECK(read(fd[0], &c, 1) == 1 && c >= 'a' && c <= 'c');
            seen |= 1u << (c - 'a');
        }
        CHECK(seen == 7 && tag == 7);
    }
    CHECK(counter == ROUNDS * WORKERS * STEPS);
    pthread_attr_destroy(&attr);
    printf("pthread: %d joins, %d increments, TLS, fd and TIDs OK\n", ROUNDS * WORKERS, counter);
    return 0;
}
