/* SPDX-License-Identifier: GPL-2.0-only */
/* Compile unchanged for native Linux and for Usherb, both -m64 and -m32.
 * Exercise Linux v6.8 eventpoll, eventfd and pipe behaviour through libc. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

_Static_assert(sizeof(struct epoll_event) == 12 &&
               offsetof(struct epoll_event, data) == 4, "x86 Linux epoll ABI");
#define A UINT64_C(0xa17829d0fedcba98)
#define B UINT64_C(0x81234567000000be)
#define C UINT64_C(0xf0123abca8907623)
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "epollet%u failed line %d, errno %d\n", \
            (unsigned)sizeof(void *) * 8, __LINE__, errno); return 1; } } while (0)

static int subscribe(int ep, int command, int fd, uint32_t mask, uint64_t data)
{
    struct epoll_event ev = {.events = mask, .data.u64 = data};
    return epoll_ctl(ep, command, fd, &ev);
}

static int pending(int ep)
{
    struct pollfd p = {.fd = ep, .events = POLLIN};
    return poll(&p, 1, 0) == 1 && p.revents == POLLIN;
}

static int one(int ep, uint32_t mask, uint64_t data)
{
    struct epoll_event ev;
    return epoll_wait(ep, &ev, 1, 0) == 1 && ev.events == mask && ev.data.u64 == data;
}

static int idle(int ep)
{
    struct epoll_event ev;
    struct pollfd p = {.fd = ep, .events = POLLIN};
    return poll(&p, 1, 0) == 0 && !p.revents && epoll_wait(ep, &ev, 1, 0) == 0;
}

static int pipes(void)
{
    int p[2], ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0 && !pipe2(p, O_NONBLOCK | O_CLOEXEC));
    CHECK(!subscribe(ep, EPOLL_CTL_ADD, p[0], EPOLLIN | EPOLLET, A));
    CHECK(idle(ep));
    CHECK(write(p[1], "ab", 2) == 2);
    CHECK(pending(ep) && pending(ep));
    CHECK(one(ep, EPOLLIN, A) && idle(ep));
    char b[4];
    CHECK(read(p[0], b, 1) == 1 && *b == 'a' && idle(ep));
    /* Linux pipe_write wakes poll users on another write even without a drain. */
    CHECK(write(p[1], "c", 1) == 1);
    CHECK(one(ep, EPOLLIN, A) && idle(ep));
    CHECK(read(p[0], b, 4) == 2 && !memcmp(b, "bc", 2));
    /* No poll or wait in the gap between draining and refilling the queue. */
    CHECK(write(p[1], "d", 1) == 1 && one(ep, EPOLLIN, A) && idle(ep));
    CHECK(!subscribe(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLET | EPOLLONESHOT, B));
    CHECK(pending(ep) && pending(ep) && one(ep, EPOLLIN, B));
    CHECK(read(p[0], b, 4) == 1 && write(p[1], "e", 1) == 1 && idle(ep));
    CHECK(!subscribe(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLET | EPOLLONESHOT, C));
    CHECK(one(ep, EPOLLIN, C) && idle(ep));
    CHECK(!subscribe(ep, EPOLL_CTL_MOD, p[0], EPOLLIN, A));
    CHECK(one(ep, EPOLLIN, A) && one(ep, EPOLLIN, A)); /* level-triggered again */
    CHECK(read(p[0], b, 4) == 1 && idle(ep));
    CHECK(!subscribe(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLET, A));
    CHECK(!close(p[1]));
    CHECK(one(ep, EPOLLHUP, A) && idle(ep)); /* HUP is unconditional */
    CHECK(!close(p[0]) && idle(ep));

    CHECK(!pipe2(p, O_NONBLOCK));
    CHECK(!subscribe(ep, EPOLL_CTL_ADD, p[1], EPOLLOUT | EPOLLET, B));
    CHECK(one(ep, EPOLLOUT, B) && idle(ep));
    static char block[4096];
    int full = 0;
    for (int i = 0; i < 512; ++i) {
        ssize_t n = write(p[1], block, sizeof block);
        if (n < 0 && errno == EAGAIN) { full = 1; break; }
        CHECK(n == sizeof block);
    }
    CHECK(full && read(p[0], block, sizeof block) == sizeof block);
    CHECK(one(ep, EPOLLOUT, B) && idle(ep));
    CHECK(!close(p[0]));
    CHECK(one(ep, EPOLLERR | EPOLLOUT, B) && idle(ep));
    CHECK(!close(p[1]) && !close(ep));
    return 0;
}

static int counters(void)
{
    int ep = epoll_create1(0);
    int fd = eventfd(2, EFD_SEMAPHORE | EFD_NONBLOCK);
    CHECK(ep >= 0 && fd >= 0);
    CHECK(!subscribe(ep, EPOLL_CTL_ADD, fd, EPOLLIN | EPOLLET, A));
    CHECK(one(ep, EPOLLIN, A) && idle(ep));
    uint64_t value;
    CHECK(read(fd, &value, 8) == 8 && value == 1 && idle(ep));
    CHECK(write(fd, &value, 8) == 8);
    CHECK(one(ep, EPOLLIN, A) && idle(ep));
    CHECK(!close(fd));
    fd = eventfd(0, EFD_NONBLOCK);
    CHECK(fd >= 0 && !subscribe(ep, EPOLL_CTL_ADD, fd, EPOLLOUT | EPOLLET, B));
    CHECK(one(ep, EPOLLOUT, B) && idle(ep));
    value = UINT64_MAX - 1;
    CHECK(write(fd, &value, 8) == 8 && read(fd, &value, 8) == 8);
    CHECK(one(ep, EPOLLOUT, B) && idle(ep));
    CHECK(!close(fd) && !close(ep));
    return 0;
}

static int aliases(void)
{
    int ep = epoll_create1(0), other = epoll_create1(0);
    int fd = eventfd(0, EFD_NONBLOCK), alias = dup(fd), e = dup(ep);
    CHECK(ep >= 0 && other >= 0 && fd >= 0 && alias >= 0 && e >= 0);
    CHECK(!subscribe(ep, EPOLL_CTL_ADD, fd, EPOLLIN | EPOLLET, A));
    CHECK(!subscribe(ep, EPOLL_CTL_ADD, alias, EPOLLIN | EPOLLET, B));
    CHECK(!subscribe(other, EPOLL_CTL_ADD, fd, EPOLLIN | EPOLLET, C));
    uint64_t val = 1;
    CHECK(write(alias, &val, 8) == 8);
    struct {
        struct epoll_event events[2];
        unsigned char guard[8];
    } result;
    memset(&result, 0x5a, sizeof result);
    CHECK(epoll_pwait(e, result.events, 2, 0, NULL) == 2);
    CHECK(result.events[0].events == EPOLLIN && result.events[1].events == EPOLLIN);
    uint64_t x = result.events[0].data.u64, y = result.events[1].data.u64;
    CHECK((x == A && y == B) || (x == B && y == A));
    for (unsigned i = 0; i < sizeof result.guard; ++i) CHECK(result.guard[i] == 0x5a);
    CHECK(idle(ep) && one(other, EPOLLIN, C) && idle(other));
    CHECK(epoll_ctl(e, EPOLL_CTL_DEL, alias, NULL) == 0);
    CHECK(!close(ep) && !close(fd));
    int fresh = eventfd(0, EFD_NONBLOCK);
    /* Reuse the old number explicitly while alias keeps its open file alive. */
    CHECK(fresh >= 0);
    if (fresh != fd) {
        CHECK(dup2(fresh, fd) == fd);
        CHECK(!close(fresh));
    }
    CHECK(!subscribe(e, EPOLL_CTL_ADD, fd, EPOLLIN | EPOLLET, B));
    CHECK(read(alias, &val, 8) == 8 && write(alias, &val, 8) == 8);
    CHECK(one(e, EPOLLIN, A) && one(other, EPOLLIN, C));
    CHECK(!close(alias) && idle(other));
    CHECK(write(fd, &val, 8) == 8 && one(e, EPOLLIN, B) && idle(e));
    CHECK(!close(e) && !close(other) && !close(fd));
    return 0;
}

static int sockets(void)
{
    int p[2], ep = epoll_create1(0);
    CHECK(ep >= 0 && !socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, p));
    CHECK(!subscribe(ep, EPOLL_CTL_ADD, p[0], EPOLLIN | EPOLLRDHUP | EPOLLET, A));
    CHECK(write(p[1], "one", 3) == 3 && one(ep, EPOLLIN, A));
    char buf[8];
    CHECK(recv(p[0], buf, 1, MSG_PEEK) == 1 && idle(ep));
    CHECK(read(p[0], buf, 1) == 1 && idle(ep));
    CHECK(read(p[0], buf, sizeof buf) == 2 && write(p[1], "two", 3) == 3);
    CHECK(one(ep, EPOLLIN, A) && idle(ep));
    CHECK(read(p[0], buf, sizeof buf) == 3 && !shutdown(p[1], SHUT_WR));
    CHECK(one(ep, EPOLLIN | EPOLLRDHUP, A) && idle(ep));
    CHECK(!close(p[1]));
    CHECK(one(ep, EPOLLIN | EPOLLRDHUP | EPOLLHUP, A) && idle(ep));
    CHECK(!close(p[0]) && !close(ep));
    return 0;
}

int main(void)
{
    if (pipes() || counters() || aliases() || sockets()) return 1;
    printf("epollet%u OK\n", (unsigned)sizeof(void *) * 8);
    return 0;
}
