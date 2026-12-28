/* SPDX-License-Identifier: GPL-2.0-only */
/* Native E1000 NAT. Run as desktopuser --lib32 /usr/bin/inet32. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

_Static_assert(sizeof(void *) == 4 && sizeof(struct mmsghdr) == 32, "Linux i386");
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "inet32 line %d: %s (errno %d)\n", __LINE__, #x, errno); \
    exit(1); } } while (0)

#include "loopback.inc"

static void batch(int local)
{
    /* AF_INET alone normally uses a single query in glibc. Exercise both
     * i386 sendmmsg entry points explicitly against the guest resolver.
     * Its answers are not used to select the TCP peer. */
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0);
    CHECK(syscall(345, fd, UINT32_MAX - 8, 1, 0) == -1 && errno == EFAULT);
    unsigned char header[12] = { 0x13, 0x21, 1, 0, 0, 1 };
    unsigned char question[] = "\004repo\014steampowered\003com\000\000\001\000\001";
    struct iovec vec[] = {
        { header, sizeof header }, { question, sizeof question - 1 }
    };
    struct mmsghdr msg[2] = {
        { .msg_hdr = { .msg_iov = vec, .msg_iovlen = 2 } },
        { .msg_hdr = { .msg_iov = NULL, .msg_iovlen = 1 }, .msg_len = UINT32_MAX }
    };
    uint32_t args[] = { fd, (uintptr_t)msg, 1, MSG_NOSIGNAL };
    CHECK(syscall(102, 20, args) == -1 && errno == EDESTADDRREQ);
    CHECK(syscall(345, fd, msg + 1, 1, 0) == -1 && errno == EFAULT);
    if (local) {
        CHECK(!close(fd));
        return;
    }
    struct sockaddr_in ns = { .sin_family = AF_INET, .sin_port = htons(53) };
    FILE *conf = fopen("/etc/resolv.conf", "r");
    CHECK(conf);
    char line[128];
    CHECK(fgets(line, sizeof line, conf) && !strncmp(line, "nameserver ", 11));
    CHECK(!fclose(conf));
    line[strcspn(line, "\r\n")] = 0;
    CHECK(inet_pton(AF_INET, line + 11, &ns.sin_addr) == 1);

    CHECK(!connect(fd, (struct sockaddr *)&ns, sizeof ns));
    CHECK(syscall(345, fd, msg, 2, 0) == 1);
    CHECK(msg[0].msg_len == sizeof header + sizeof question - 1);
    CHECK(msg[1].msg_len == UINT32_MAX);
    header[1]++;
    question[sizeof question - 4] = 28; /* QTYPE AAAA */
    msg[0].msg_len = 0;
    CHECK(syscall(102, 20, args) == 1);
    CHECK(msg[0].msg_len == sizeof header + sizeof question - 1);
    CHECK(!close(fd));
    puts("inet32 UDP OK");
}

static int connected(const struct addrinfo *ai)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    CHECK(fd >= 0);
    int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
    if (rc < 0 && errno == EINPROGRESS) {
        struct pollfd p = { .fd = fd, .events = POLLOUT };
        if (poll(&p, 1, 8000) == 1) {
            int error = -1;
            socklen_t len = sizeof error;
            CHECK(!getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) && len == sizeof error);
            rc = error ? -1 : 0;
        }
    }
    if (!rc) {
        struct sockaddr_in peer;
        socklen_t len = sizeof peer;
        CHECK(!getpeername(fd, (struct sockaddr *)&peer, &len) && len == sizeof peer);
        CHECK(peer.sin_family == AF_INET && peer.sin_port == htons(443));
        CHECK(peer.sin_addr.s_addr == ((struct sockaddr_in *)ai->ai_addr)->sin_addr.s_addr);
    }
    CHECK(!close(fd)); /* No TLS exchange, credentials or application bytes. */
    return rc == 0;
}

int main(int argc, char **argv)
{
    CHECK(getuid() == 1000 && geteuid() == 1000);
    int local = argc == 2 && !strcmp(argv[1], "--offline");
    CHECK(local || argc == 1);
    local_udp();
    local_tcp();
    batch(local);
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM,
                              .ai_protocol = IPPROTO_TCP, .ai_flags = AI_NUMERICSERV };
    struct addrinfo *list = NULL;
    int rc = getaddrinfo(local ? "localhost" : "repo.steampowered.com", "443", &hints, &list);
    if (rc) {
        fprintf(stderr, "inet32 getaddrinfo: %s (%d)\n", gai_strerror(rc), rc);
        return 1;
    }
    if (local) {
        CHECK(list && list->ai_family == AF_INET && list->ai_addrlen == sizeof(struct sockaddr_in));
        CHECK(((struct sockaddr_in *)list->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
        freeaddrinfo(list);
        puts("inet32 offline OK");
        return 0;
    }
    puts("inet32 DNS OK");
    int attempts = 0, ok = 0;
    for (struct addrinfo *ai = list; ai && !ok && attempts < 3; ai = ai->ai_next) {
        if (ai->ai_family != AF_INET || ai->ai_addrlen != sizeof(struct sockaddr_in)) continue;
        ++attempts;
        ok = connected(ai);
    }
    freeaddrinfo(list);
    CHECK(ok);
    puts("inet32 OK");
    return 0;
}
