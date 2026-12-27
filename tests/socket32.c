/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise glibc and both i386 socket ABIs on guest-local AF_UNIX streams. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

_Static_assert(sizeof(uintptr_t) == 4 && sizeof(socklen_t) == 4, "i386 only");
enum { SC_SOCKETPAIR = 8, SC_SEND = 9, SC_RECV = 10 };
enum { FLAGS = SOCK_NONBLOCK | SOCK_CLOEXEC, TYPE = SOCK_STREAM | FLAGS };

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "socket32 FAIL line %d: %s (errno %d)\n", __LINE__, #expr, errno); \
    _exit(1); \
} } while (0)

/* The legacy multiplexor takes an array of 32-bit words. */
static long legacy(int op, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
{
    uintptr_t args[] = {a, b, c, d};
    return syscall(SYS_socketcall, op, args);
}

static void exchange(int a, int b)
{
    char bytes[4];
    int type = -1;
    socklen_t len = sizeof type;
    CHECK(!getsockopt(a, SOL_SOCKET, SO_TYPE, &type, &len));
    CHECK(len == sizeof type && type == SOCK_STREAM);
    CHECK(recv(b, bytes, 4, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(legacy(SC_SEND, a, (uintptr_t)"ping", 4, MSG_DONTWAIT | MSG_NOSIGNAL) == 4);
    CHECK(!syscall(SYS_shutdown, a, SHUT_WR));
    CHECK(syscall(SYS_recvfrom, b, bytes, 4, MSG_DONTWAIT, NULL, NULL) == 4);
    CHECK(!memcmp(bytes, "ping", 4) && recv(b, bytes, 4, MSG_DONTWAIT) == 0);

    /* A half-close leaves the reverse direction open. */
    CHECK(syscall(SYS_sendto, b, "pong", 4, MSG_DONTWAIT | MSG_NOSIGNAL, NULL, 0) == 4);
    CHECK(legacy(SC_RECV, a, (uintptr_t)bytes, 4, MSG_DONTWAIT) == 4);
    CHECK(!memcmp(bytes, "pong", 4));
    CHECK(!shutdown(b, SHUT_WR) && recv(a, bytes, 4, MSG_DONTWAIT) == 0);
    CHECK(!close(a) && !close(b));
}

static void local_listener(void)
{
    int server = syscall(SYS_socket, AF_UNIX, TYPE, 0);
    int client = socket(AF_UNIX, TYPE, 0);
    CHECK(server >= 0 && client >= 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX}, peer = {0};
    snprintf(addr.sun_path, sizeof addr.sun_path, "/tmp/socket32-%d.sock", (int)getpid());
    socklen_t size = sizeof addr.sun_family + strlen(addr.sun_path) + 1;
    CHECK(!syscall(SYS_bind, server, &addr, size));
    CHECK(!syscall(SYS_listen, server, 1));
    CHECK(syscall(SYS_accept4, server, NULL, NULL, FLAGS) == -1 && errno == EAGAIN);
    CHECK(!syscall(SYS_connect, client, &addr, size));
    int accepted = syscall(SYS_accept4, server, NULL, NULL, FLAGS);
    CHECK(accepted >= 0 && fcntl(accepted, F_GETFD) == FD_CLOEXEC);
    socklen_t len = sizeof peer;
    CHECK(!syscall(SYS_getpeername, client, &peer, &len));
    CHECK(len == size && !memcmp(&addr, &peer, size));
    memset(&peer, 0, sizeof peer);
    len = sizeof peer;
    CHECK(!syscall(SYS_getsockname, accepted, &peer, &len));
    CHECK(len == size && !memcmp(&addr, &peer, size));
    CHECK(!unlink(addr.sun_path) && !close(server));
    exchange(client, accepted);
}

int main(void)
{
    void *bad = (void *)(uintptr_t)1;
    CHECK(syscall(SYS_socketcall, SC_SOCKETPAIR, bad) == -1 && errno == EFAULT);
    CHECK(syscall(SYS_socketpair, AF_UNIX, TYPE, 0, bad) == -1 && errno == EFAULT);

    int pair[2];
    CHECK(!socketpair(AF_UNIX, TYPE, 0, pair));
    exchange(pair[0], pair[1]);
    CHECK(!legacy(SC_SOCKETPAIR, AF_UNIX, TYPE, 0, (uintptr_t)pair));
    exchange(pair[0], pair[1]);
    CHECK(!syscall(SYS_socketpair, AF_UNIX, TYPE, 0, pair));
    int on = 1, seen = 0;
    socklen_t len = sizeof seen;
    CHECK(!syscall(SYS_setsockopt, pair[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof on));
    CHECK(!syscall(SYS_getsockopt, pair[0], SOL_SOCKET, SO_PASSCRED, &seen, &len));
    CHECK(seen == 1 && len == sizeof seen);
    CHECK(send(pair[0], "s", 1, MSG_DONTWAIT | MSG_NOSIGNAL) == 1);
    char c;
    CHECK(recv(pair[1], &c, 1, MSG_DONTWAIT) == 1 && c == 's');
    exchange(pair[0], pair[1]);
    local_listener();
    return puts("socket32 OK") < 0;
}
