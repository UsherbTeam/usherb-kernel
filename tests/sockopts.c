/* SPDX-License-Identifier: GPL-2.0-only */
/* Same guest test for Ubuntu amd64 and i386. No network service needed. */
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <string.h>
#include <stddef.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "sockopts failed line %d: %s errno=%d\n", __LINE__, #x, errno); \
    exit(1); } } while (0)

static int64_t millis(void)
{
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void scalar(int fd, int level, int name, int value)
{
    int got = -1;
    socklen_t len = sizeof got;
    CHECK(!setsockopt(fd, level, name, &value, sizeof value));
    CHECK(!getsockopt(fd, level, name, &got, &len));
    CHECK(len == sizeof got && got == value);
}

static void priority(int fd)
{
    int alias = dup(fd), got = -1;
    socklen_t len = sizeof got;
    CHECK(alias >= 0 && !getsockopt(fd, SOL_SOCKET, SO_PRIORITY, &got, &len) && got == 0);
    scalar(fd, SOL_SOCKET, SO_PRIORITY, 6);
    CHECK(!getsockopt(alias, SOL_SOCKET, SO_PRIORITY, &got, &len) && got == 6);
    int above = 7;
    CHECK(setsockopt(alias, SOL_SOCKET, SO_PRIORITY, &above, 1) == -1 && errno == EINVAL);
    if (getuid()) {
        CHECK(setsockopt(alias, SOL_SOCKET, SO_PRIORITY, &above, sizeof above) == -1 && errno == EPERM);
        above = -1;
        CHECK(setsockopt(alias, SOL_SOCKET, SO_PRIORITY, &above, sizeof above) == -1 && errno == EPERM);
        CHECK(!getsockopt(fd, SOL_SOCKET, SO_PRIORITY, &got, &len) && got == 6);
    } else {
        scalar(alias, SOL_SOCKET, SO_PRIORITY, 7);
    }
    CHECK(!close(alias));
    scalar(fd, SOL_SOCKET, SO_PRIORITY, 0);
}

static atomic_int receiving;

static void *disable_timeout(void *arg)
{
    int fd = *(int *)arg;
    struct timeval zero = {0};
    while (!atomic_load(&receiving)) sched_yield();
    CHECK(!usleep(40000));
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &zero, sizeof zero));
    return NULL;
}

static void timeouts(int fd)
{
    int alias = dup(fd);
    CHECK(alias >= 0);
    struct timeval t = {.tv_usec = 50000}, out;
    socklen_t n = sizeof out;
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t));
    CHECK(!getsockopt(alias, SOL_SOCKET, SO_RCVTIMEO, &out, &n));
    CHECK(n == sizeof out && !out.tv_sec && out.tv_usec == 50000);
    t.tv_usec = 1000000;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t) < 0 && errno == EDOM);

    /* SO_SNDTIMEO_NEW is always a pair of s64s, even via int 0x80. */
    int64_t wide[2] = {2, 345000};
    CHECK(syscall(SYS_setsockopt, fd, SOL_SOCKET, 67, wide, 8) == -1 && errno == EINVAL);
    CHECK(!syscall(SYS_setsockopt, fd, SOL_SOCKET, 67, wide, sizeof wide));
    CHECK(!getsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &out, &n));
    CHECK(n == sizeof out && out.tv_sec == 2 && out.tv_usec == 345000);
#ifdef __i386__
    int32_t old[2] = {0, 0};
    uintptr_t args[] = {fd, SOL_SOCKET, 21, (uintptr_t)old, (uintptr_t)&n};
    n = sizeof old;
    CHECK(!syscall(SYS_socketcall, 15, args));
    CHECK(n == sizeof old && old[0] == 2 && old[1] == 345000);
#endif
    char c;
    CHECK(recv(fd, &c, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN);
    /* Each retry keeps its own deadline. A second call starts afresh. */
    for (int i = 0; i < 2; ++i) {
        int64_t start = millis();
        CHECK(recv(alias, &c, 1, 0) < 0 && errno == EAGAIN);
        CHECK(millis() - start >= 49);
    }
    /* A concurrent update through dup affects only the next recv. */
    pthread_t thread;
    t = (struct timeval){.tv_usec = 160000};
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t));
    CHECK(!pthread_create(&thread, NULL, disable_timeout, &alias));
    int64_t start = millis();
    atomic_store(&receiving, 1);
    CHECK(recv(fd, &c, 1, 0) < 0 && errno == EAGAIN);
    CHECK(millis() - start >= 159);
    CHECK(!pthread_join(thread, NULL));
    n = sizeof wide;
    CHECK(!syscall(SYS_getsockopt, alias, SOL_SOCKET, 66, wide, &n));
    CHECK(n == sizeof wide && !wide[0] && !wide[1]);
    CHECK(!close(alias));
}

/* X11 and D-Bus clients pass variable-length abstract Linux addresses. */
static void abstract_unix(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX }, got;
    memcpy(a.sun_path, "\0us\0herb", 8);
    socklen_t len = offsetof(struct sockaddr_un, sun_path) + 8;
    int srv = socket(AF_UNIX, SOCK_STREAM, 0), alt = socket(AF_UNIX, SOCK_STREAM, 0);
    int cl = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(srv >= 0 && alt >= 0 && cl >= 0);
    priority(srv);
    CHECK(!bind(srv, (struct sockaddr *)&a, len));
    CHECK(bind(alt, (struct sockaddr *)&a, len) < 0 && errno == EADDRINUSE);
    CHECK(!bind(alt, (struct sockaddr *)&a, len + 1));
    CHECK(!listen(srv, 2));
    CHECK(!connect(cl, (struct sockaddr *)&a, len));
    int conn = accept4(srv, NULL, NULL, SOCK_CLOEXEC);
    CHECK(conn >= 0);
    socklen_t n = sizeof got;
    CHECK(!getpeername(cl, (struct sockaddr *)&got, &n) && n == len && !memcmp(&got, &a, n));
    n = 4;
    memset(&got, 0xff, sizeof got);
    CHECK(!getsockname(conn, (struct sockaddr *)&got, &n) && n == len);
    CHECK(!memcmp(&got, &a, 4) && (unsigned char)got.sun_path[2] == 255);
    CHECK(!close(srv));
    srv = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(srv >= 0 && !bind(srv, (struct sockaddr *)&a, len));
    char c = 0;
    CHECK(write(cl, "X", 1) == 1 && read(conn, &c, 1) == 1 && c == 'X');
    CHECK(!close(alt) && !close(srv) && !close(cl) && !close(conn));
    puts("abstract AF_UNIX OK");
}

int main(void)
{
    abstract_unix();
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    int tcp = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(udp >= 0 && tcp >= 0);
    priority(udp);
    priority(tcp);
    puts("TCP, UDP and AF_UNIX SO_PRIORITY OK");
    timeouts(udp);
    int mtu = 0;
    socklen_t size = sizeof mtu;
    CHECK(getsockopt(udp, IPPROTO_IP, IP_MTU, &mtu, &size) == -1 && errno == ENOTCONN);
    for (int mode = 0; mode <= 5; ++mode) {
        scalar(udp, IPPROTO_IP, IP_MTU_DISCOVER, mode);
        scalar(tcp, IPPROTO_IP, IP_MTU_DISCOVER, mode);
    }
    int invalid = 6;
    CHECK(setsockopt(udp, IPPROTO_IP, IP_MTU_DISCOVER, &invalid, sizeof invalid) == -1 &&
          errno == EINVAL);
    unsigned char probe = IP_PMTUDISC_PROBE;
    CHECK(!setsockopt(udp, IPPROTO_IP, IP_MTU_DISCOVER, &probe, 1));
    probe = 0;
    size = 1;
    CHECK(!getsockopt(udp, IPPROTO_IP, IP_MTU_DISCOVER, &probe, &size));
    CHECK(size == 1 && probe == IP_PMTUDISC_PROBE);
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(27015),
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(!connect(udp, (struct sockaddr *)&peer, sizeof peer));
    size = sizeof mtu;
    CHECK(!getsockopt(udp, IPPROTO_IP, IP_MTU, &mtu, &size) && mtu == 1500);
    puts("IPv4 path MTU options OK");
    /* glibc's getaddrinfo probes candidate routes with a zero port and
       uses AF_UNSPEC between candidates. No packet should be necessary. */
    struct sockaddr reset = {.sa_family = AF_UNSPEC};
    struct sockaddr_in local = {0};
    socklen_t local_size = sizeof local;
    CHECK(connect(udp, &reset, 1) == -1 && errno == EINVAL);
    CHECK(!getpeername(udp, (struct sockaddr *)&local, &local_size) &&
          local.sin_port == peer.sin_port);
    CHECK(!connect(udp, &reset, sizeof reset));
    CHECK(getsockopt(udp, IPPROTO_IP, IP_MTU, &mtu, &size) == -1 && errno == ENOTCONN);
    CHECK(getpeername(udp, (struct sockaddr *)&local, &local_size) == -1 && errno == ENOTCONN);
    CHECK(!getsockname(udp, (struct sockaddr *)&local, &local_size) &&
          !local.sin_port && !local.sin_addr.s_addr);
    peer.sin_port = 0;
    CHECK(!connect(udp, (struct sockaddr *)&peer, sizeof peer));
    CHECK(!getsockname(udp, (struct sockaddr *)&local, &local_size) &&
          local.sin_port && local.sin_addr.s_addr == peer.sin_addr.s_addr);
    CHECK(getpeername(udp, (struct sockaddr *)&local, &local_size) == -1 && errno == ENOTCONN);
    CHECK(!connect(udp, &reset, sizeof reset.sa_family));
    local = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(22172),
                                 .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(!bind(udp, (struct sockaddr *)&local, sizeof local));
    peer.sin_port = htons(27015);
    CHECK(!connect(udp, (struct sockaddr *)&peer, sizeof peer));
    CHECK(!connect(udp, &reset, sizeof reset));
    memset(&local, 0, sizeof local);
    CHECK(!getsockname(udp, (struct sockaddr *)&local, &local_size) &&
          local.sin_port == htons(22172) && local.sin_addr.s_addr == peer.sin_addr.s_addr);
    puts("UDP source selection, AF_UNSPEC and local bind OK");
    scalar(tcp, IPPROTO_TCP, TCP_NODELAY, 0);
    scalar(tcp, IPPROTO_TCP, TCP_NODELAY, 1);
    for (int name = SO_SNDBUF; name <= SO_RCVBUF; ++name) {
        int wanted = 8192, got;
        socklen_t len = sizeof got;
        CHECK(!setsockopt(tcp, SOL_SOCKET, name, &wanted, sizeof wanted));
        CHECK(!getsockopt(tcp, SOL_SOCKET, name, &got, &len) && got == 16384);
        wanted = 4 << 20;
        CHECK(!setsockopt(tcp, SOL_SOCKET, name, &wanted, sizeof wanted));
        CHECK(!getsockopt(tcp, SOL_SOCKET, name, &got, &len) && got == 65536);
    }
    scalar(tcp, SOL_SOCKET, SO_KEEPALIVE, 1);
    scalar(tcp, IPPROTO_TCP, TCP_KEEPIDLE, 13);
    scalar(tcp, IPPROTO_TCP, TCP_KEEPINTVL, 3);
    scalar(tcp, IPPROTO_TCP, TCP_KEEPCNT, 4);
    scalar(tcp, IPPROTO_TCP, TCP_USER_TIMEOUT, 13000);
    int bad = 0;
    CHECK(setsockopt(tcp, IPPROTO_TCP, TCP_KEEPIDLE, &bad, sizeof bad) < 0 && errno == EINVAL);
    bad = 128;
    CHECK(setsockopt(tcp, IPPROTO_TCP, TCP_KEEPCNT, &bad, sizeof bad) < 0 && errno == EINVAL);
    CHECK(setsockopt(udp, IPPROTO_TCP, TCP_KEEPIDLE, &bad, sizeof bad) < 0 && errno == ENOPROTOOPT);
    scalar(tcp, SOL_SOCKET, SO_KEEPALIVE, 0);
    CHECK(!close(udp) && !close(tcp));
    puts("sockopts OK");
    return 0;
}
