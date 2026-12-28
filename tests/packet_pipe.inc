/* SPDX-License-Identifier: GPL-2.0-only */
/* Included in both the amd64 and i386 guest probes. */
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/uio.h>

static void packet_pipe(void)
{
    int p[2], n;
    CHECK(pipe2(p, O_DIRECT | O_CLOEXEC | O_NONBLOCK) == 0);
    CHECK((fcntl(p[0], F_GETFD) & FD_CLOEXEC) && (fcntl(p[1], F_GETFD) & FD_CLOEXEC));
    CHECK(!(fcntl(p[0], F_GETFL) & O_DIRECT));
    CHECK((fcntl(p[1], F_GETFL) & (O_DIRECT | O_NONBLOCK)) == (O_DIRECT | O_NONBLOCK));
    char b[4097];
    struct iovec pieces[] = {{"AB", 2}, {"CD", 2}};
    CHECK(writev(p[1], pieces, 2) == 4 && write(p[1], "after", 5) == 5);
    CHECK(ioctl(p[0], FIONREAD, &n) == 0 && n == 9);
    CHECK(!read(p[0], b, 0));
    struct iovec slices[] = {{b, 1}, {b + 1, 2}};
    CHECK(readv(p[0], slices, 2) == 3 && !memcmp(b, "ABC", 3));
    CHECK(ioctl(p[0], FIONREAD, &n) == 0 && n == 5);
    CHECK(read(p[0], b, sizeof b) == 5 && !memcmp(b, "after", 5));

    int slots = fcntl(p[1], F_GETPIPE_SZ) / 4096;
    CHECK(slots >= 2 && slots <= 1024);
    CHECK(fcntl(p[1], F_SETPIPE_SZ, 4097) == 8192);
    CHECK(fcntl(p[0], F_GETPIPE_SZ) == 8192);
    CHECK(write(p[1], "I", 1) == 1 && write(p[1], "J", 1) == 1);
    CHECK(fcntl(p[0], F_SETPIPE_SZ, 1) == -1 && errno == EBUSY);
    CHECK(read(p[0], b, 2) == 1 && *b == 'I');
    CHECK(fcntl(p[0], F_SETPIPE_SZ, 0) == 4096);
    CHECK(write(p[1], "K", 1) == -1 && errno == EAGAIN);
    CHECK(fcntl(p[1], F_SETPIPE_SZ, slots * 4096) == slots * 4096);
    CHECK(write(p[1], "K", 1) == 1);
    CHECK(read(p[0], b, 2) == 1 && *b == 'J');
    CHECK(read(p[0], b, 2) == 1 && *b == 'K');
    for (int i = 0; i < slots; ++i) CHECK(write(p[1], "x", 1) == 1);
    struct pollfd out = {p[1], POLLOUT, 0};
    CHECK(poll(&out, 1, 0) == 0 && write(p[1], "z", 1) == -1 && errno == EAGAIN);
    CHECK(read(p[0], b, sizeof b) == 1 && b[0] == 'x');
    CHECK(poll(&out, 1, 0) == 1 && (out.revents & POLLOUT));
    CHECK(write(p[1], "z", 1) == 1);
    for (int i = 1; i < slots; ++i) CHECK(read(p[0], b, sizeof b) == 1 && b[0] == 'x');
    CHECK(read(p[0], b, sizeof b) == 1 && b[0] == 'z');
    CHECK(read(p[0], b, 1) == -1 && errno == EAGAIN);

    /* Cross the byte ring boundary and the slot ring several times. */
    for (int i = 0; i < 19; ++i) {
        memset(b, 'a' + i, 4096);
        b[4096] = 'Z';
        CHECK(write(p[1], b, sizeof b) == sizeof b);
        memset(b, 0, sizeof b);
        CHECK(read(p[0], b, sizeof b) == 4096 && b[4095] == 'a' + i && b[0] == b[4095]);
        CHECK(read(p[0], b, sizeof b) == 1 && *b == 'Z');
    }
    int copy = dup(p[1]);
    CHECK(copy >= 0 && write(p[1], "packet", 6) == 6);
    CHECK(fcntl(copy, F_SETFL, O_NONBLOCK) == 0 && !(fcntl(p[1], F_GETFL) & O_DIRECT));
    CHECK(write(copy, "stream", 6) == 6 && write(p[1], " bytes", 6) == 6);
    CHECK(read(p[0], b, 1) == 1 && *b == 'p');
    CHECK(read(p[0], b, 2) == 2 && !memcmp(b, "st", 2));
    CHECK(read(p[0], b, sizeof b) == 10 && !memcmp(b, "ream bytes", 10));
    CHECK(fcntl(copy, F_SETFL, O_DIRECT | O_NONBLOCK) == 0);
    CHECK(write(p[1], "1", 1) == 1 && write(copy, "2", 1) == 1);
    CHECK(!close(copy) && !close(p[1]));
    CHECK(read(p[0], b, 2) == 1 && *b == '1');
    CHECK(read(p[0], b, 2) == 1 && *b == '2');
    CHECK(read(p[0], b, 2) == 0 && !close(p[0]));
}
