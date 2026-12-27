/* SPDX-License-Identifier: GPL-2.0-only */
/* Connected UNIX records on Usherb. The byte and record bounds below are
   guest limits, not assumptions about a host Linux socket buffer. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "pairtest FAIL line %d: %s (errno %d)\n", \
                __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

static int readable(int fd)
{
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(poll(&p, 1, 0) >= 0);
    return !!(p.revents & POLLIN);
}

static ssize_t pass(int fd, int right)
{
    struct iovec vec[] = {{"AB", 2}, {"CDE", 3}};
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } buf = {0};
    struct msghdr m = { .msg_iov = vec, .msg_iovlen = 2,
                        .msg_control = buf.data, .msg_controllen = CMSG_LEN(sizeof right) };
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_len = m.msg_controllen;
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(c), &right, sizeof right);
    return sendmsg(fd, &m, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
}

static int receive(int fd, int flags)
{
    char bytes[4] = {0};
    struct iovec vec[] = {{bytes, 1}, {bytes + 1, 2}};
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } buf = {0};
    struct msghdr m = { .msg_iov = vec, .msg_iovlen = 2,
                        .msg_control = buf.data, .msg_controllen = sizeof buf.data };
    CHECK(recvmsg(fd, &m, flags) == ((flags & MSG_TRUNC) ? 5 : 3));
    CHECK(!strcmp(bytes, "ABC") && (m.msg_flags & MSG_TRUNC) && !(m.msg_flags & MSG_CTRUNC));
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
          c->cmsg_len == CMSG_LEN(sizeof(int)));
    int right;
    memcpy(&right, CMSG_DATA(c), sizeof right);
    CHECK(fcntl(right, F_GETFD) == ((flags & MSG_CMSG_CLOEXEC) ? FD_CLOEXEC : 0));
    return right;
}

static void rights(int a, int b)
{
    int data[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, data) == 0);
    CHECK(pass(a, data[1]) == 5);
    CHECK(close(data[1]) == 0);
    CHECK(write(a, "next", 4) == 4);
    int peek = receive(b, MSG_CMSG_CLOEXEC | MSG_PEEK | MSG_TRUNC);
    CHECK(close(peek) == 0);
    int copy = receive(b, 0);
    CHECK(write(copy, "s", 1) == 1);
    char bytes[16];
    CHECK(read(data[0], bytes, sizeof bytes) == 1 && bytes[0] == 's');
    CHECK(read(b, bytes, sizeof bytes) == 4 && !memcmp(bytes, "next", 4));

    /* Without a control buffer, consume and release the right on truncation. */
    CHECK(pass(a, copy) == 5 && close(copy) == 0);
    struct iovec vec = {bytes, sizeof bytes};
    struct msghdr m = { .msg_iov = &vec, .msg_iovlen = 1 };
    CHECK(recvmsg(b, &m, 0) == 5 && (m.msg_flags & MSG_CTRUNC));
    CHECK(recv(data[0], bytes, sizeof bytes, MSG_DONTWAIT) == 0);
    close(data[0]);

    /* A queued socket cannot retain itself, directly or transitively. */
    CHECK(pass(a, b) == -1 && errno == ELOOP);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, data) == 0);
    CHECK(pass(a, data[1]) == 5);
    CHECK(pass(data[0], b) == -1 && errno == ELOOP);
    CHECK(read(b, bytes, sizeof bytes) == 5);
    close(data[0]);
    close(data[1]);
}

static void bounds(int a, int b)
{
    static unsigned char payload[65537], out[32768];
    for (unsigned i = 0; i < sizeof payload; ++i) payload[i] = i * 19;
    CHECK(send(a, payload, sizeof payload, 0) == -1 && errno == EMSGSIZE);
    CHECK(!readable(b));
    CHECK(write(a, payload, 50000) == 50000);
    CHECK(send(a, payload, sizeof out, 0) == -1 && errno == EAGAIN);
    CHECK(recv(b, out, 3, MSG_TRUNC) == 50000 && !memcmp(out, payload, 3));
    CHECK(!readable(b));
    /* Wrap the byte ring. Failed writes must not have enqueued a fragment. */
    CHECK(write(a, payload, sizeof out) == (ssize_t)sizeof out);
    CHECK(read(b, out, sizeof out) == (ssize_t)sizeof out && !memcmp(out, payload, sizeof out));
}

static void records(int type)
{
    int p[2];
    CHECK(socketpair(AF_UNIX, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, p) == 0);
    int a = p[0], b = p[1], value;
    socklen_t len = sizeof value;
    CHECK(getsockopt(a, SOL_SOCKET, SO_TYPE, &value, &len) == 0 && value == type);
    CHECK(fcntl(b, F_GETFD) == FD_CLOEXEC && (fcntl(b, F_GETFL) & O_NONBLOCK));
    char bytes[16];
    CHECK(recv(b, bytes, sizeof bytes, 0) == -1 && errno == EAGAIN);
    struct iovec vec[] = {{"foo", 3}, {"bar", 3}};
    CHECK(writev(a, vec, 2) == 6);
    CHECK(send(a, "second", 6, 0) == 6);
    CHECK(ioctl(b, FIONREAD, &value) == 0 && value == 6);
    CHECK(recv(b, bytes, 2, MSG_PEEK) == 2 && !memcmp(bytes, "fo", 2));
    CHECK(read(b, bytes, sizeof bytes) == 6 && !memcmp(bytes, "foobar", 6));
    CHECK(read(b, bytes, 2) == 2 && !memcmp(bytes, "se", 2));
    CHECK(!readable(b));
    CHECK(send(a, "", 0, 0) == 0 && readable(b));
    CHECK(write(a, "Z", 1) == 1);
    CHECK(recv(b, bytes, sizeof bytes, 0) == 0 && readable(b));
    CHECK(read(b, bytes, sizeof bytes) == 1 && bytes[0] == 'Z');
    bounds(a, b);
    rights(b, a);
    CHECK(close(a) == 0);
    if (type == SOCK_SEQPACKET) CHECK(read(b, bytes, 1) == 0);
    close(b);
}

static ssize_t send_identity(int fd, struct ucred identity)
{
    char byte = 'P';
    struct iovec vec = { &byte, 1 };
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof identity)]; } buf = {0};
    struct msghdr m = { .msg_iov = &vec, .msg_iovlen = 1,
                        .msg_control = buf.data, .msg_controllen = sizeof buf.data };
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_CREDENTIALS;
    c->cmsg_len = CMSG_LEN(sizeof identity);
    memcpy(CMSG_DATA(c), &identity, sizeof identity);
    return sendmsg(fd, &m, MSG_NOSIGNAL);
}

static int receive_identity(int fd, pid_t pid, const char *expected, int flags)
{
    char bytes[8];
    struct iovec vec = {bytes, sizeof bytes};
    union { struct cmsghdr align;
            char data[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof(int))]; } buf;
    struct msghdr m = { .msg_iov = &vec, .msg_iovlen = 1,
                        .msg_control = buf.data, .msg_controllen = sizeof buf.data };
    if (!strcmp(expected, "AB")) vec.iov_len = 2;
    CHECK(recvmsg(fd, &m, flags | MSG_CMSG_CLOEXEC) == (ssize_t)strlen(expected));
    CHECK(!(m.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) && !memcmp(bytes, expected, strlen(expected)));
    int right = -1, found = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        CHECK(c->cmsg_level == SOL_SOCKET);
        if (c->cmsg_type == SCM_CREDENTIALS) {
            struct ucred cred;
            CHECK(!found && c->cmsg_len == CMSG_LEN(sizeof cred));
            memcpy(&cred, CMSG_DATA(c), sizeof cred);
            CHECK(cred.pid == pid && cred.uid == getuid() && cred.gid == getgid());
            found = 1;
        } else {
            CHECK(right == -1 && c->cmsg_type == SCM_RIGHTS &&
                  c->cmsg_len == CMSG_LEN(sizeof right));
            memcpy(&right, CMSG_DATA(c), sizeof right);
            CHECK(fcntl(right, F_GETFD) == FD_CLOEXEC);
        }
    }
    CHECK(found);
    return right;
}

/* Same channel as Firefox's crash reporter. The sender exits before the
   receiver reads, so SO_PEERCRED alone cannot identify the message writer. */
static void credentials(int type)
{
    int p[2], data[2], on = 1, value = 0;
    socklen_t len = sizeof value;
    CHECK(socketpair(AF_UNIX, type, 0, p) == 0);
    CHECK(setsockopt(p[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof on) == 0);
    CHECK(fcntl(p[1], F_SETFL, O_NONBLOCK) == 0);
    CHECK(!getsockopt(p[1], SOL_SOCKET, SO_PASSCRED, &value, &len) && value == 1);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, data) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(pass(p[0], data[1]) == 5 ? 0 : 1);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!close(data[1]));
    struct ucred peer;
    len = sizeof peer;
    CHECK(!getsockopt(p[1], SOL_SOCKET, SO_PEERCRED, &peer, &len) && peer.pid == getpid());
    struct ucred me = {getpid(), getuid(), getgid()};
    CHECK(send_identity(p[0], me) == 1);
    const char *part = type == SOCK_STREAM ? "AB" : "ABCDE";
    int peek = receive_identity(p[1], pid, part, MSG_PEEK);
    CHECK(peek >= 0 && !close(peek));
    int copy = receive_identity(p[1], pid, part, 0);
    CHECK(copy >= 0 && write(copy, "!", 1) == 1 && !close(copy));
    char byte;
    CHECK(read(data[0], &byte, 1) == 1 && byte == '!');
    CHECK(!close(data[0]));
    if (type == SOCK_STREAM) CHECK(receive_identity(p[1], pid, "CDE", 0) == -1);
    CHECK(receive_identity(p[1], getpid(), "P", 0) == -1);

    me.pid = pid;
    CHECK(send_identity(p[0], me) == -1 && errno == EPERM && !readable(p[1]));
    struct iovec vec = {&byte, 1};
    struct msghdr m = { .msg_iov = &vec, .msg_iovlen = 1 };
    CHECK(write(p[0], "T", 1) == 1);
    CHECK(recvmsg(p[1], &m, 0) == 1 && (m.msg_flags & MSG_CTRUNC));
    on = 0;
    CHECK(!setsockopt(p[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof on));
    CHECK(write(p[0], "N", 1) == 1);
    CHECK(recvmsg(p[1], &m, 0) == 1 && !(m.msg_flags & MSG_CTRUNC));
    close(p[0]);
    close(p[1]);
}

/* QLocalServer and QLocalSocket pass a full sockaddr_un, with only the
   pathname initialized. Different padding must still name the same socket. */
static void local_paths(void)
{
    int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int client = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    CHECK(server >= 0 && client >= 0);
    struct sockaddr_un address, observed;
    memset(&address, 'x', sizeof address);
    address.sun_family = AF_UNIX;
    CHECK(bind(server, (struct sockaddr *)&address, sizeof address) == -1 &&
          errno == ENAMETOOLONG);
    snprintf(address.sun_path, sizeof address.sun_path, "/tmp/pairtest-%d.sock", (int)getpid());
    address.sun_path[sizeof address.sun_path - 1] = 'x';
    CHECK(bind(server, (struct sockaddr *)&address, sizeof address) == 0);
    socklen_t len = sizeof observed;
    CHECK(getsockname(server, (struct sockaddr *)&observed, &len) == 0);
    CHECK(len == sizeof observed.sun_family + strlen(address.sun_path) + 1 &&
          !memcmp(observed.sun_path, address.sun_path, strlen(address.sun_path) + 1));
    CHECK(listen(server, 4) == 0);
    address.sun_path[sizeof address.sun_path - 1] = 'y';
    CHECK(connect(client, (struct sockaddr *)&address, sizeof address) == 0);
    CHECK(readable(server));
    int peer = accept4(server, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    CHECK(peer >= 0);
    char c;
    CHECK(write(client, "k", 1) == 1 && read(peer, &c, 1) == 1 && c == 'k');
    CHECK(unlink(address.sun_path) == 0);
    CHECK(close(peer) == 0 && close(client) == 0 && close(server) == 0);
}

int main(void)
{
    local_paths();
    credentials(SOCK_SEQPACKET);
    credentials(SOCK_DGRAM);
    credentials(SOCK_STREAM);
    records(SOCK_DGRAM);
    records(SOCK_SEQPACKET);
    int stream[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, stream) == 0);
    CHECK(write(stream[0], "abc", 3) == 3 && write(stream[0], "def", 3) == 3);
    char bytes[8];
    CHECK(read(stream[1], bytes, 2) == 2 && !memcmp(bytes, "ab", 2));
    CHECK(read(stream[1], bytes, sizeof bytes) == 4 && !memcmp(bytes, "cdef", 4));
    close(stream[0]);
    close(stream[1]);
    puts("pairtest OK");
    return 0;
}
