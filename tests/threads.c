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
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <linux/futex.h>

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

static int sockets[2], file_fd;
static atomic_int sender_tid;

static void *send_fd(void *unused)
{
    (void)unused;
    char c = '!';
    struct iovec vec = { &c, 1 };
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } buf = {0};
    struct msghdr msg = { .msg_iov = &vec, .msg_iovlen = 1,
                          .msg_control = buf.data, .msg_controllen = sizeof buf };
    struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(sizeof file_fd);
    memcpy(CMSG_DATA(h), &file_fd, sizeof file_fd);
    atomic_store(&sender_tid, gettid());
    CHECK(sendmsg(sockets[0], &msg, 0) == 1);
    return NULL;
}

static void test_pinned_rights(void)
{
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    file_fd = memfd_create("original", 0);
    int other = memfd_create("replacement", 0);
    CHECK(file_fd >= 0 && other >= 0);
    CHECK(write(file_fd, "A", 1) == 1 && write(other, "B", 1) == 1);
    char bytes[4096] = {0};
    int pending = 0;
    for (;;) {
        ssize_t n = send(sockets[0], bytes, sizeof bytes, MSG_DONTWAIT);
        if (n < 0 && errno == EAGAIN) break;
        CHECK(n > 0 && pending < 1024*1024);
        pending += n;
    }
    pthread_t sender;
    CHECK(!pthread_create(&sender, NULL, send_fd, NULL));
    int blocked = 0;
    for (int retry = 0; retry < 1000 && !blocked; ++retry) {
        sched_yield();
        int tid = atomic_load(&sender_tid);
        if (!tid) continue;
        char path[80], info[1024] = {0};
        snprintf(path, sizeof path, "/proc/self/task/%d/status", tid);
        int f = open(path, O_RDONLY);
        CHECK(f >= 0 && read(f, info, sizeof(info)-1) > 0 && !close(f));
        blocked = strstr(info, "State:\tS") != NULL;
    }
    CHECK(blocked && dup2(other, file_fd) == file_fd);
    while (pending) {
        ssize_t n = read(sockets[1], bytes, pending < 4096 ? pending : 4096);
        CHECK(n > 0);
        pending -= n;
    }
    CHECK(!pthread_join(sender, NULL));
    struct iovec vec = { bytes, 1 };
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } buf = {0};
    struct msghdr msg = { .msg_iov = &vec, .msg_iovlen = 1,
                          .msg_control = buf.data, .msg_controllen = sizeof buf };
    CHECK(recvmsg(sockets[1], &msg, 0) == 1 && bytes[0] == '!');
    struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
    CHECK(h && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS);
    int got;
    memcpy(&got, CMSG_DATA(h), sizeof got);
    CHECK(pread(got, bytes, 1, 0) == 1 && bytes[0] == 'A');
    close(got); close(other); close(file_fd); close(sockets[0]); close(sockets[1]);
}

static int child_word = -1;
static void *observe_exit(void *unused)
{
    (void)unused;
    int expected = __atomic_load_n(&child_word, __ATOMIC_ACQUIRE);
    if (expected) {
        struct timespec limit = {2, 0};
        long rc = syscall(SYS_futex, &child_word, FUTEX_WAIT, expected, &limit, NULL, 0);
        CHECK(rc == 0 || errno == EAGAIN);
    }
    CHECK(__atomic_load_n(&child_word, __ATOMIC_ACQUIRE) == 0);
    _exit(0);
}

static void test_clear_tid(int set)
{
    pid_t child = syscall(SYS_clone, SIGCHLD | CLONE_CHILD_CLEARTID | set,
                          NULL, NULL, &child_word, 0UL);
    CHECK(child >= 0);
    if (!child) {
        CHECK(child_word == (set ? getpid() : -1));
        pthread_t observer;
        CHECK(!pthread_create(&observer, NULL, observe_exit, NULL));
        syscall(SYS_exit, 0);
        _exit(2);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0 && child_word == -1);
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
    CHECK(syscall(SYS_clone, SIGCHLD | CLONE_CHILD_CLEARTID, NULL, NULL, (void *)1, 0UL) == -1
          && errno == EFAULT);
    test_clear_tid(0);
    test_clear_tid(CLONE_CHILD_SETTID);
    test_pinned_rights();
    puts("clear_child_tid and blocked SCM_RIGHTS passed");
    printf("pthread: %d joins, %d increments, TLS, fd and TIDs OK\n", ROUNDS * WORKERS, counter);
    return 0;
}
