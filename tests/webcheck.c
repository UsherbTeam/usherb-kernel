/* SPDX-License-Identifier: GPL-2.0-only */
/* Native guest checks. The default request connects straight to the public
 * example domain via the guest resolver. No proxy or host certificate store. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include "../examples/guest_network.h"

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "webcheck failed line %d: %s (errno %d)\n", __LINE__, #test, errno); \
    exit(1); } } while (0)

static int dial(struct sockaddr_in a)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0);
    int rc = connect(fd, (struct sockaddr *)&a, sizeof a);
    CHECK(!rc || errno == EINPROGRESS);
    return fd;
}

static void connected(int fd)
{
    int err;
    socklen_t len = sizeof err;
    CHECK(!getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len));
    if (err) fprintf(stderr, "SO_ERROR=%d\n", err);
    CHECK(!err);
    struct sockaddr_in local, peer;
    len = sizeof local;
    CHECK(!getsockname(fd, (void *)&local, &len) && len == sizeof local);
    CHECK(local.sin_family == AF_INET && local.sin_addr.s_addr && local.sin_port);
    CHECK(!getpeername(fd, (void *)&peer, &len) && peer.sin_family == AF_INET);
    CHECK(peer.sin_port);
}

static void fixture(const char *arg)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(atoi(arg)) };
    CHECK(inet_pton(AF_INET, "10.0.2.2", &a.sin_addr) == 1);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    int fd[3];
    CHECK(ep >= 0);
    for (unsigned i = 0; i < 3; ++i) {
        fd[i] = dial(a);
        struct epoll_event event = {.events = EPOLLOUT, .data.u32 = i};
        CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd[i], &event));
    }
    for (int i = 0; i < 3; ++i) {
        struct epoll_event event;
        CHECK(epoll_wait(ep, &event, 1, 15000) == 1 && event.data.u32 < 3);
        int s = fd[event.data.u32];
        connected(s);
        CHECK(!epoll_ctl(ep, EPOLL_CTL_DEL, s, NULL));
        char id = 'A' + event.data.u32;
        struct iovec vec[] = {{"GET /",5}, {&id,1}, {" HTTP/1.0\r\n\r\n",13}};
        CHECK(writev(s, vec, 3) == 19);
    }
    close(ep);
    for (int i = 0; i < 3; ++i) {
        int s = fd[i];
        struct pollfd wait = {.fd = s, .events = POLLIN};
        CHECK(poll(&wait, 1, 15000) == 1);
        int bytes = 0;
        CHECK(!ioctl(s, FIONREAD, &bytes) && bytes > 0);
        char header[1024] = {0};
        CHECK(recv(s, header, 1, MSG_TRUNC | MSG_PEEK) == 1 && !*header);
        CHECK(recv(s, header, 1, MSG_PEEK) == 1 && *header == 'H');
        int blocking = 0;
        CHECK(!ioctl(s, FIONBIO, &blocking));
        for (size_t j = 0; !strstr(header, "\r\n\r\n"); ++j)
            CHECK(j + 1 < sizeof header && read(s, header + j, 1) == 1);
        CHECK(!strncmp(header, "HTTP/1.0 200", 12));
        size_t used = 0;
        char data[4096];
        for (;;) {
            ssize_t n = recv(s, data, sizeof data, 0);
            CHECK(n >= 0);
            if (!n) break;
            for (ssize_t k = 0; k < n; ++k)
                CHECK((unsigned char)data[k] == (unsigned char)('A' + i + (used + k) % 251));
            used += n;
        }
        CHECK(used == 131071);
        close(s);
    }
    puts("guest parallel TCP OK");
}

static void wait_ready(int fd, short events)
{
    struct pollfd p = {.fd = fd, .events = events};
    CHECK(poll(&p, 1, 20000) == 1);
}

static void tls_wait(SSL *ssl, int rc)
{
    int error = SSL_get_error(ssl, rc);
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
        wait_ready(SSL_get_fd(ssl), error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT);
    else {
        fprintf(stderr, "TLS error=%d peer=%ld errno=%d\n", error, SSL_get_verify_result(ssl), errno);
        ERR_print_errors_fp(stderr);
        exit(1);
    }
}

static int resolve(const char *name, struct sockaddr_in *address)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *list = NULL;
    int rc = getaddrinfo(name, "443", &hints, &list);
    if (rc) {
        fprintf(stderr, "DNS lookup failed: %s\n", gai_strerror(rc));
        return 0;
    }
    int ok = list && list->ai_addr && list->ai_addrlen == sizeof *address;
    if (ok) *address = *(struct sockaddr_in *)list->ai_addr;
    else fputs("DNS lookup returned no IPv4 address\n", stderr);
    if (list) freeaddrinfo(list);
    return ok;
}

static void https(void)
{
    int udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), on = 1;
    CHECK(udp >= 0 && !setsockopt(udp, IPPROTO_IP, IP_RECVERR, &on, sizeof on));
    int value = 0;
    socklen_t len = sizeof value;
    CHECK(!getsockopt(udp, IPPROTO_IP, IP_RECVERR, &value, &len) && value);
    struct msghdr m = {0};
    CHECK(recvmsg(udp, &m, MSG_ERRQUEUE | MSG_DONTWAIT) < 0 && errno == EAGAIN);
    close(udp);
    const char *name = "example.com";
    struct sockaddr_in addr;
    int rc;
    CHECK(resolve(name, &addr));
    puts("guest DNS OK");
    int fd = dial(addr);
    wait_ready(fd, POLLOUT);
    connected(fd);
    puts("guest TCP port 443 OK");
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    CHECK(ctx && SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION));
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    CHECK(SSL_CTX_load_verify_locations(ctx, "/etc/ssl/certs/ca-certificates.crt", NULL));
    SSL *s = SSL_new(ctx);
    CHECK(s && SSL_set_fd(s, fd) && SSL_set1_host(s, name) && SSL_set_tlsext_host_name(s, name));
    while ((rc = SSL_connect(s)) != 1) tls_wait(s, rc);
    CHECK(SSL_get_verify_result(s) == X509_V_OK && SSL_get0_peer_certificate(s));
    printf("guest verified %s example.com\n", SSL_get_version(s));
    static const char get[] = "GET / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n";
    while ((rc = SSL_write(s, get, sizeof get - 1)) <= 0) tls_wait(s, rc);
    CHECK(rc == sizeof get - 1);
    char body[32768] = {0};
    size_t n = 0;
    while (!strstr(body, "Example Domain")) {
        CHECK(n + 1 < sizeof body);
        rc = SSL_read(s, body + n, sizeof body - n - 1);
        if (rc <= 0) tls_wait(s, rc);
        else n += rc;
    }
    CHECK(!strncmp(body, "HTTP/1.1 200", 12) || !strncmp(body, "HTTP/1.0 200", 12));
    SSL_shutdown(s);
    SSL_free(s);
    SSL_CTX_free(ctx);
    close(fd);
    puts("guest HTTPS OK");
}

static int lookup(const char *name)
{
    struct sockaddr_in addr;
    char ip[INET_ADDRSTRLEN];
    if (!guest_network_ready() || !resolve(name, &addr)) return 1;
    CHECK(inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof ip));
    puts(ip);
    return 0;
}

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    if (argc == 3 && !strcmp(argv[1], "--dns")) return lookup(argv[2]);
    if (argc == 1) {
        if (!guest_network_ready()) return 1;
        https();
    }
    else if (argc == 3 && !strcmp(argv[1], "--fixture") && atoi(argv[2]) > 0)
        fixture(argv[2]);
    else return 2;
    return 0;
}
