/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by both i386 and x86-64 guest probes. Run without a NIC. */
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/wait.h>

static void local_udp(void)
{
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    struct sockaddr_in peer, name;
    int a = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    int b = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    CHECK(a >= 0 && b >= 0 && !bind(a, (struct sockaddr *)&local, sizeof local));
    socklen_t len = sizeof local;
    CHECK(!getsockname(a, (struct sockaddr *)&local, &len) && local.sin_port);
    CHECK(!connect(b, (struct sockaddr *)&local, sizeof local));
    len = sizeof name;
    CHECK(!getsockname(b, (struct sockaddr *)&name, &len));
    CHECK(name.sin_port && name.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.fd = a};
    CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, a, &event));
    CHECK(send(b, "packet", 6, 0) == 6);
    CHECK(epoll_wait(ep, &event, 1, 0) == 1 && event.data.fd == a);
    CHECK(!epoll_wait(ep, &event, 1, 0));
    CHECK(send(b, "", 0, 0) == 0 && epoll_wait(ep, &event, 1, 0) == 1);
    char data[8];
    len = sizeof peer;
    CHECK(recvfrom(a, data, 2, MSG_PEEK | MSG_TRUNC, (struct sockaddr *)&peer, &len) == 6);
    CHECK(!memcmp(data, "pa", 2) && peer.sin_port == name.sin_port &&
          peer.sin_addr.s_addr == name.sin_addr.s_addr && len == sizeof peer);
    CHECK(recv(a, data, 3, 0) == 3 && !memcmp(data, "pac", 3));
    CHECK(!recv(a, data, sizeof data, 0) && recv(a, data, sizeof data, 0) == -1 && errno == EAGAIN);
    CHECK(sendto(a, "reply", 5, 0, (struct sockaddr *)&peer, len) == 5);
    CHECK(recv(b, data, sizeof data, 0) == 5 && !memcmp(data, "reply", 5));
    CHECK(!close(ep) && !close(a));
    CHECK(send(b, "!", 1, 0) == 1);
    CHECK(recv(b, data, sizeof data, 0) == -1 && errno == ECONNREFUSED);
    CHECK(!close(b));
    puts("UDP loopback, peer address, edge-triggered packets and truncation OK");
}

static void local_linger(int listener, const struct sockaddr_in *address)
{
    struct linger value = {1, 3}, got = {0, 0};
    socklen_t len = sizeof got;
    CHECK(!getsockopt(listener, SOL_SOCKET, SO_LINGER, &got, &len) &&
          len == sizeof got && !got.l_onoff && !got.l_linger);
    CHECK(setsockopt(listener, SOL_SOCKET, SO_LINGER, &value, sizeof(int)) == -1 && errno == EINVAL);
    CHECK(!setsockopt(listener, SOL_SOCKET, SO_LINGER, &value, sizeof value));
    int a = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(a >= 0 && !connect(a, (const struct sockaddr *)address, sizeof *address));
    int b = accept(listener, NULL, NULL);
    CHECK(b >= 0 && !getsockopt(b, SOL_SOCKET, SO_LINGER, &got, &len));
    CHECK(got.l_onoff == 1 && got.l_linger == 3);
    value.l_onoff = 0;
    CHECK(!setsockopt(listener, SOL_SOCKET, SO_LINGER, &value, sizeof value));
    value = (struct linger){1, 0};
    int copy = dup(b);
    CHECK(copy >= 0 && !setsockopt(b, SOL_SOCKET, SO_LINGER, &value, sizeof value));
    len = sizeof(int);
    got.l_onoff = 0;
    CHECK(!getsockopt(copy, SOL_SOCKET, SO_LINGER, &got, &len) &&
          len == sizeof(int) && got.l_onoff && got.l_linger == 3);
    CHECK(!close(b) && write(copy, "Q", 1) == 1 && !close(copy));
    char c = 0;
    CHECK(read(a, &c, 1) == 1 && c == 'Q');
    CHECK(read(a, &c, 1) == -1 && errno == ECONNRESET);
    CHECK(!read(a, &c, 1) && !close(a));
    puts("Linux SO_LINGER inheritance, dup and reset after data OK");
}

static void local_tcp(void)
{
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    struct sockaddr_in remote, name;
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), yes = 1;
    CHECK(listener >= 0);
    CHECK(!setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes));
    CHECK(!bind(listener, (struct sockaddr *)&local, sizeof local));
    socklen_t len = sizeof local;
    CHECK(!getsockname(listener, (struct sockaddr *)&local, &len) && len == sizeof local);
    CHECK(local.sin_port && local.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    CHECK(!listen(listener, 4));
    struct tcp_info info;
    len = sizeof info;
    memset(&info, 0x7d, sizeof info);
    CHECK(!getsockopt(listener, IPPROTO_TCP, TCP_INFO, &info, &len) && len == 104);
    CHECK(info.tcpi_state == TCP_LISTEN && !info.tcpi_unacked && info.tcpi_sacked == 4);
    unsigned char short_info[2] = {0, 0x42};
    len = 1;
    CHECK(!getsockopt(listener, IPPROTO_TCP, TCP_INFO, short_info, &len) && len == 1);
    CHECK(short_info[0] == TCP_LISTEN && short_info[1] == 0x42);
    len = 0;
    CHECK(!getsockopt(listener, IPPROTO_TCP, TCP_INFO, NULL, &len) && !len);
    int value = 0;
    len = sizeof value;
    CHECK(!getsockopt(listener, SOL_SOCKET, SO_ACCEPTCONN, &value, &len) && value);
    value = 0;
    CHECK(!getsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &value, &len) && value);
    CHECK(accept(listener, NULL, NULL) == -1 && errno == EAGAIN);
    int conflict = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(conflict >= 0 && !setsockopt(conflict, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes));
    CHECK(bind(conflict, (struct sockaddr *)&local, sizeof local) == -1 && errno == EADDRINUSE);
    CHECK(!close(conflict));
    local_linger(listener, &local);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.u64 = 123};
    CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, listener, &event));
    CHECK(epoll_wait(ep, &event, 1, 0) == 0);
    for (unsigned i = 0; i < 3; ++i) {
        int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        CHECK(fd >= 0 && !connect(fd, (struct sockaddr *)&local, sizeof local));
        len = sizeof info;
        CHECK(!getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len) &&
              info.tcpi_state == TCP_ESTABLISHED);
        CHECK(!getsockopt(listener, IPPROTO_TCP, TCP_INFO, &info, &len) &&
              info.tcpi_state == TCP_LISTEN && info.tcpi_unacked == 1);
        CHECK(write(fd, "abcd", 4) == 4);
        CHECK(epoll_wait(ep, &event, 1, 1000) == 1 && event.data.u64 == 123);
        CHECK(epoll_wait(ep, &event, 1, 0) == 0);
        CHECK(accept4(listener, NULL, NULL, 1) == -1 && errno == EINVAL);
        len = sizeof remote;
        int child = accept4(listener, (struct sockaddr *)&remote, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
        CHECK(child >= 0 && len == sizeof remote && remote.sin_family == AF_INET);
        CHECK(fcntl(child, F_GETFD) == FD_CLOEXEC && (fcntl(child, F_GETFL) & O_NONBLOCK));
        CHECK(!getsockname(fd, (struct sockaddr *)&name, &len));
        CHECK(remote.sin_port == name.sin_port && remote.sin_addr.s_addr == name.sin_addr.s_addr);
        CHECK(!getpeername(child, (struct sockaddr *)&name, &len) && name.sin_port == remote.sin_port);
        CHECK(!getsockname(child, (struct sockaddr *)&name, &len) && name.sin_port == local.sin_port);
        char buf[8] = {0};
        CHECK(recv(child, buf, 2, MSG_PEEK) == 2 && !memcmp(buf, "ab", 2));
        CHECK(read(child, buf, sizeof buf) == 4 && !memcmp(buf, "abcd", 4));
        CHECK(read(child, buf, 1) == -1 && errno == EAGAIN);
        CHECK(!shutdown(fd, SHUT_WR) && read(child, buf, 1) == 0);
        len = sizeof info;
        CHECK(!getsockopt(child, IPPROTO_TCP, TCP_INFO, &info, &len) &&
              info.tcpi_state == TCP_CLOSE_WAIT);
        CHECK(!getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len) &&
              info.tcpi_state == TCP_FIN_WAIT2);
        int copy = dup(child);
        CHECK(copy >= 0 && !close(child) && write(copy, "ok", 2) == 2);
        CHECK(!close(copy));
        CHECK(read(fd, buf, 2) == 2 && !memcmp(buf, "ok", 2));
        CHECK(read(fd, buf, 1) == 0 && !close(fd));
        /* Refill without polling the empty listener between accepts. */
    }
    int pending = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(pending >= 0 && !connect(pending, (struct sockaddr *)&local, sizeof local));
    CHECK(!close(listener) && !close(ep));
    char c;
    CHECK(read(pending, &c, 1) == -1 && errno == ECONNRESET);
    CHECK(!close(pending));

    listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0 && !setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes));
    name = local;
    name.sin_addr.s_addr = htonl(INADDR_ANY);
    CHECK(!bind(listener, (struct sockaddr *)&name, sizeof name) && !listen(listener, 1));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!close(listener));
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(fd >= 0 && !connect(fd, (struct sockaddr *)&local, sizeof local));
        CHECK(write(fd, "!", 1) == 1 && read(fd, &c, 1) == 1 && c == '?');
        _exit(0);
    }
    int fd = accept(listener, NULL, NULL);
    CHECK(fd >= 0 && !(fcntl(fd, F_GETFL) & O_NONBLOCK) && !close(listener));
    CHECK(read(fd, &c, 1) == 1 && c == '!');
    CHECK(write(fd, "?", 1) == 1 && !close(fd));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    puts("TCP loopback, accept4, edge-triggered readiness, fork and EOF OK");
}
