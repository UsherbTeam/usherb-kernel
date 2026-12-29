/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by the unprivileged --profile-test guest. Test the public
 * socket and pipe ABI using synthetic bytes only. No display involved. */
#include <sys/uio.h>

/* A peek returns a new descriptor without retiring the enqueued pin. */
static int private_rights(int sock, int fd, int flags)
{
    char byte;
    struct iovec vec = { &byte, 1 };
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof fd)]; } control = {0};
    struct msghdr m = { .msg_iov = &vec, .msg_iovlen = 1,
                        .msg_control = control.data, .msg_controllen = sizeof control.data };
    CHECK(recvmsg(sock, &m, flags | MSG_CMSG_CLOEXEC) == 1 && byte == 'D' &&
          !(m.msg_flags & MSG_CTRUNC));
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
          c->cmsg_len == CMSG_LEN(sizeof fd));
    int received;
    memcpy(&received, CMSG_DATA(c), sizeof received);
    struct stat a, b;
    CHECK(received >= 0 && received != fd && fcntl(received, F_GETFD) == FD_CLOEXEC);
    CHECK(!fstat(fd, &a) && !fstat(received, &b) &&
          a.st_dev == b.st_dev && a.st_ino == b.st_ino && !close(received));
    return 0;
}

static int private_packets(int type)
{
    int p[2];
    CHECK(!socketpair(AF_UNIX, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, p));
    CHECK(send(p[0], "abcd", 4, 0) == 4 && send(p[0], "ef", 2, 0) == 2);
    char c[4];
    CHECK(recv(p[1], c, 2, MSG_PEEK | MSG_TRUNC) == 4 && !memcmp(c, "ab", 2));
    CHECK(recv(p[1], c, sizeof c, MSG_PEEK) == 4 && !memcmp(c, "abcd", 4));
    /* Only the unread suffix of this record is discarded. */
    CHECK(recv(p[1], c, 1, 0) == 1 && c[0] == 'a');
    CHECK(recv(p[1], c, sizeof c, 0) == 2 && !memcmp(c, "ef", 2));
    CHECK(send(p[0], "", 0, 0) == 0 && send(p[0], "g", 1, 0) == 1);
    CHECK(recv(p[1], c, 1, MSG_PEEK) == 0 && recv(p[1], c, 1, 0) == 0);
    CHECK(recv(p[1], c, 1, 0) == 1 && c[0] == 'g');
    CHECK(recv(p[1], c, 1, 0) == -1 && errno == EAGAIN);
    CHECK(!close(p[0]) && !close(p[1]));
    return 0;
}

static int private_stream_test(void)
{
    int p[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, p));
    /* After sixteen blocks the ring head is 48 bytes from the end.
     * The next peek and short read both straddle the wrap. */
    unsigned char src[4093], dst[sizeof src];
    for (unsigned pass = 0; pass < 17; ++pass) {
        for (size_t j = 0; j < sizeof src; ++j) src[j] = 1 + (j + pass) % 251;
        CHECK(write(p[0], src, sizeof src) == (ssize_t)sizeof src);
        CHECK(recv(p[1], dst, 61, MSG_PEEK) == 61 && !memcmp(dst, src, 61));
        struct iovec vec[] = {{dst, 30}, {dst + 30, 43}};
        CHECK(readv(p[1], vec, 2) == 73);
        CHECK(read(p[1], dst + 73, sizeof dst - 73) == (ssize_t)sizeof dst - 73);
        CHECK(!memcmp(dst, src, sizeof dst));
    }
    CHECK(write(p[0], "xyz", 3) == 3 && !shutdown(p[0], SHUT_WR));
    CHECK(read(p[1], dst, 1) == 1 && dst[0] == 'x');
    CHECK(recv(p[1], dst, 3, MSG_PEEK) == 2 && !memcmp(dst, "yz", 2));
    CHECK(read(p[1], dst, 3) == 2 && !memcmp(dst, "yz", 2));
    CHECK(recv(p[1], dst, 1, MSG_PEEK) == 0 && read(p[1], dst, 1) == 0);
    CHECK(write(p[1], "qr", 2) == 2 && !close(p[1]));
    CHECK(read(p[0], dst, 3) == 2 && !memcmp(dst, "qr", 2) && !read(p[0], dst, 1));
    CHECK(!close(p[0]));

    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, p));
    CHECK(write(p[0], "discard", 7) == 7 && !shutdown(p[1], SHUT_RD));
    CHECK(read(p[1], dst, 1) == 0 && send(p[0], "x", 1, MSG_NOSIGNAL) < 0 && errno == EPIPE);
    CHECK(!close(p[0]) && !close(p[1]));
    CHECK(!private_packets(SOCK_SEQPACKET) && !private_packets(SOCK_DGRAM));

    CHECK(!pipe2(p, O_DIRECT | O_CLOEXEC | O_NONBLOCK));
    CHECK(write(p[1], "abc", 3) == 3 && write(p[1], "de", 2) == 2 && !close(p[1]));
    CHECK(read(p[0], dst, 1) == 1 && dst[0] == 'a');
    CHECK(read(p[0], dst, 3) == 2 && !memcmp(dst, "de", 2));
    CHECK(!read(p[0], dst, 1) && !close(p[0]));
    puts("Private stream, packet boundaries, peek and EOF OK");
    return 0;
}
