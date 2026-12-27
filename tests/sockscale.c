/* SPDX-License-Identifier: GPL-2.0-only */
/* Native desktop's AF_UNIX capacity and queued SCM_RIGHTS references. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#define CHECK(i, test) do { if (!(test)) { \
    fprintf(stderr, "sockscale FAIL line %d pair %d: %s (errno %d)\n", \
            __LINE__, i, #test, errno); \
    _exit(1); \
} } while (0)

enum { PAIRS = 144, LAST = PAIRS - 1, SEND = MSG_DONTWAIT | MSG_NOSIGNAL };
union control { struct cmsghdr align; unsigned char data[CMSG_SPACE(sizeof(int))]; };

static ssize_t pass(int fd, int right, unsigned char label)
{
    union control control = {0};
    struct iovec vec = {&label, 1};
    struct msghdr m = { .msg_iov = &vec, .msg_iovlen = 1,
                        .msg_control = control.data, .msg_controllen = sizeof control.data };
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof right);
    memcpy(CMSG_DATA(c), &right, sizeof right);
    return sendmsg(fd, &m, SEND);
}

static int receive(int fd, int i)
{
    unsigned char label;
    union control control = {0};
    struct iovec vec = {&label, 1};
    struct msghdr m = { .msg_iov = &vec, .msg_iovlen = 1,
                        .msg_control = control.data, .msg_controllen = sizeof control.data };
    CHECK(i, recvmsg(fd, &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC) == 1 && label == i);
    CHECK(i, !(m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)));
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    CHECK(i, c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
          c->cmsg_len == CMSG_LEN(sizeof(int)));
    int next;
    memcpy(&next, CMSG_DATA(c), sizeof next);
    CHECK(i, fcntl(next, F_GETFD) == FD_CLOEXEC);
    return next;
}

static void batch(int drain)
{
    int p[PAIRS][2], i;
    const int type = SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC;
    for (i = 0; i < PAIRS; ++i)
        CHECK(i, !socketpair(AF_UNIX, type, 0, p[i]));

    /* A browser also holds ordinary files while using its sockets.
       Exercise more than 384 distinct open descriptions in the guest. */
    int files[128];
    for (i = 0; i < 128; ++i)
        CHECK(i, (files[i] = open("/dev/null", O_RDWR | O_CLOEXEC)) >= 0);
    for (i = 0; i < 128; ++i) CHECK(i, !close(files[i]));

    /* Keep a distinct record queued in both directions on every pair. */
    for (i = 0; i < PAIRS; ++i) {
        int value = 1000 * drain + i + 1, reply = -value;
        CHECK(i, send(p[i][0], &value, sizeof value, SEND) == (ssize_t)sizeof value);
        CHECK(i, send(p[i][1], &reply, sizeof reply, SEND) == (ssize_t)sizeof reply);
    }
    for (i = LAST; i >= 0; --i) {
        int value = 1000 * drain + i + 1, received;
        CHECK(i, recv(p[i][1], &received, sizeof received, MSG_DONTWAIT) == (ssize_t)sizeof received);
        CHECK(i, received == value);
        CHECK(i, recv(p[i][0], &received, sizeof received, MSG_DONTWAIT) == (ssize_t)sizeof received);
        CHECK(i, received == -value);
    }

    /* Receiver i holds receiver i+1. A final edge back to receiver 0
       would close the entire chain. Usherb rejects it before enqueueing. */
    for (i = 0; i < LAST; ++i)
        CHECK(i, pass(p[i][0], p[i + 1][1], i) == 1);
    CHECK(i, pass(p[LAST][0], p[0][1], LAST) == -1 && errno == ELOOP);
    unsigned char byte;
    CHECK(i, recv(p[LAST][1], &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(i, send(p[LAST][0], "!", 1, SEND) == 1);
    for (i = 1; i < PAIRS; ++i) CHECK(i, !close(p[i][1]));

    /* All but the head are now owned only by queued rights. First drop
       the unread chain in one close, then rebuild and receive every fd. */
    int head = p[0][1];
    if (drain) {
        for (i = 0; i < LAST; ++i) {
            int next = receive(head, i);
            CHECK(i, !close(head));
            head = next;
        }
        CHECK(i, recv(head, &byte, 1, MSG_DONTWAIT) == 1 && byte == '!');
    }
    CHECK(drain ? LAST : 0, !close(head));
    for (i = 0; i < PAIRS; ++i) {
        CHECK(i, recv(p[i][0], &byte, 1, MSG_DONTWAIT) == 0);
        CHECK(i, !close(p[i][0]));
    }
}

/* Deleting a watch or closing a dup must not starve the next ready fd. */
static void rotate(void)
{
    int p[4], ep = epoll_create1(0);
    CHECK(0, ep >= 0);
    CHECK(0, !socketpair(AF_UNIX, SOCK_STREAM, 0, p));
    p[2] = dup(p[0]);
    p[3] = dup(p[1]);
    for (int i = 0; i < 4; ++i) {
        struct epoll_event e = {.events = EPOLLOUT, .data.u32 = i};
        CHECK(i, !epoll_ctl(ep, EPOLL_CTL_ADD, p[i], &e));
    }
    struct epoll_event out[4];
    unsigned seen = 0;
    for (int i = 0; i < 4; ++i) {
        CHECK(i, epoll_wait(ep, out, 1, 0) == 1 && out->data.u32 < 4);
        seen |= 1u << out->data.u32;
    }
    CHECK(4, seen == 15);
    CHECK(4, epoll_wait(ep, out, 1, 0) == 1);
    CHECK(4, !epoll_ctl(ep, EPOLL_CTL_DEL, p[1], NULL));
    CHECK(4, !close(p[0]) && !close(p[2]));
    CHECK(4, epoll_wait(ep, out, 4, 0) == 1 && out->data.u32 == 3);
    struct epoll_event once = {.events = EPOLLOUT | EPOLLONESHOT, .data.u64 = 123};
    for (int i = 0; i < 2; ++i) {
        CHECK(i, !epoll_ctl(ep, EPOLL_CTL_MOD, p[3], &once));
        CHECK(i, epoll_wait(ep, out, 4, 0) == 1 && out->data.u64 == 123);
        CHECK(i, epoll_wait(ep, out, 4, 0) == 0);
    }
    CHECK(4, !close(p[1]) && !close(p[3]) && epoll_wait(ep, out, 4, 0) == 0);
    CHECK(4, !close(ep));
}

int main(void)
{
    rotate();
    batch(0);
    batch(1);
    return puts("sockscale OK") < 0;
}
