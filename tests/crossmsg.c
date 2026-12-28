/* SPDX-License-Identifier: GPL-2.0-only */
/* One x86-64 process, one i386 process. Send a live fd through both
 * control layouts. A truncated second message must release its last fd. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "crossmsg %zub FAIL line %d errno %d\n", sizeof(void *)*8, __LINE__, errno); \
    exit(1); } } while (0)

static void send_fd(int sock, int fd)
{
    struct iovec vec[] = {{"AB", 2}, {"C", 1}};
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } buf = {0};
    struct msghdr m = { .msg_iov = vec, .msg_iovlen = 2,
                        .msg_control = buf.data, .msg_controllen = sizeof buf };
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_len = CMSG_LEN(sizeof fd);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
#ifdef __i386__
    c->cmsg_len = 0;
    CHECK(syscall(SYS_sendmsg, sock, &m, 0) == -1 && errno == EINVAL);
    c->cmsg_len = CMSG_LEN(sizeof fd);
    CHECK(syscall(SYS_sendmsg, sock, &m, 0) == 3);
#else
    CHECK(sendmsg(sock, &m, 0) == 3);
#endif
}

static int receive_fd(int sock, pid_t pid, int truncate)
{
    char bytes[4] = {0};
    struct iovec vec[] = {{bytes, 1}, {bytes + 1, 2}};
    union { struct cmsghdr align;
            char data[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof(int))]; } buf = {0};
    struct msghdr m = { .msg_iov = vec, .msg_iovlen = 2, .msg_control = buf.data,
        .msg_controllen = truncate ? CMSG_SPACE(sizeof(struct ucred)) : sizeof buf };
#ifdef __i386__
    unsigned long args[] = {sock, (unsigned long)&m, MSG_CMSG_CLOEXEC};
    CHECK(syscall(SYS_recvmsg, sock, 1UL, MSG_DONTWAIT) == -1 && errno == EFAULT);
    CHECK(syscall(SYS_socketcall, 17, args) == 3);
#else
    CHECK(recvmsg(sock, &m, MSG_CMSG_CLOEXEC) == 3);
#endif
    CHECK(!strcmp(bytes, "ABC") && !!(m.msg_flags & MSG_CTRUNC) == truncate);
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS &&
          c->cmsg_len == CMSG_LEN(sizeof(struct ucred)));
    struct ucred who;
    memcpy(&who, CMSG_DATA(c), sizeof who);
    CHECK(who.pid == pid && who.uid == getuid() && who.gid == getgid());
    c = CMSG_NXTHDR(&m, c);
    if (truncate) { CHECK(!c); return -1; }
    CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
          c->cmsg_len == CMSG_LEN(sizeof(int)) && !CMSG_NXTHDR(&m, c));
    int fd;
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    return fd;
}

/* Linux limits the sum over all SCM_RIGHTS headers to 253. Use an odd
   count so the final CMSG_LEN and CMSG_SPACE differ on x86-64. */
enum { RIGHTS = 253 };

static ssize_t send_batch(int sock, int first, int last, int count, int split)
{
    int ids[RIGHTS + 1];
    for (int i = 0; i < count - 1; ++i) ids[i] = first;
    ids[count - 1] = last;
    union {
        struct cmsghdr align;
        char data[CMSG_SPACE(sizeof(int)) + CMSG_SPACE(sizeof ids)];
    } control = {0};
    struct iovec vec = {"B", 1};
    struct msghdr m = { .msg_iov = &vec, .msg_iovlen = 1, .msg_control = control.data };
    size_t off = 0;
    if (split) {
        struct cmsghdr *c = (struct cmsghdr *)control.data;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_level = SOL_SOCKET;
        memcpy(CMSG_DATA(c), ids, sizeof(int));
        off = CMSG_SPACE(sizeof(int));
    }
    size_t bytes = (count - split) * sizeof(int);
    struct cmsghdr *c = (struct cmsghdr *)(control.data + off);
    c->cmsg_len = CMSG_LEN(bytes);
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_level = SOL_SOCKET;
    memcpy(CMSG_DATA(c), ids + split, bytes);
    m.msg_controllen = off + c->cmsg_len;
    return sendmsg(sock, &m, MSG_DONTWAIT);
}

static void receive_batch(int sock, pid_t pid, int count, int flags, const char *reply)
{
    char byte;
    struct iovec vec = {&byte, 1};
    int ids[RIGHTS];
    union {
        struct cmsghdr align;
        char data[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof ids)];
    } buf = {0};
    size_t bytes = count * sizeof(int);
    struct msghdr m = { .msg_iov = &vec, .msg_iovlen = 1, .msg_control = buf.data,
        .msg_controllen = CMSG_SPACE(sizeof(struct ucred)) + CMSG_LEN(bytes) };
    CHECK(recvmsg(sock, &m, flags | MSG_CMSG_CLOEXEC | MSG_DONTWAIT) == 1 && byte == 'B');
    CHECK(!!(m.msg_flags & MSG_CTRUNC) == (count < RIGHTS));
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS &&
          c->cmsg_len == CMSG_LEN(sizeof(struct ucred)));
    struct ucred who;
    memcpy(&who, CMSG_DATA(c), sizeof who);
    CHECK(who.pid == pid);
    c = CMSG_NXTHDR(&m, c);
    CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
          c->cmsg_len == CMSG_LEN(bytes) && !CMSG_NXTHDR(&m, c));
    memcpy(ids, CMSG_DATA(c), bytes);
    CHECK(write(ids[0], reply, 1) == 1);
    if (count == RIGHTS) CHECK(write(ids[count - 1], reply + 1, 1) == 1);
    for (int i = 0; i < count; ++i)
        CHECK(fcntl(ids[i], F_GETFD) == FD_CLOEXEC && !close(ids[i]));
}

static void send_many(int control)
{
    int stream[2], a[2], b[2], one = 1;
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, stream));
    CHECK(!setsockopt(stream[1], SOL_SOCKET, SO_PASSCRED, &one, sizeof one));

    /* Force open-file table indices beyond 255, then leave many holes. */
    int hold[256];
    for (int i = 0; i < 256; ++i) CHECK((hold[i] = open("/dev/null", O_RDONLY)) >= 0);
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, a));
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, b));
    for (int i = 0; i < 256; ++i) CHECK(!close(hold[i]));

    CHECK(send_batch(stream[0], a[1], b[1], RIGHTS + 1, 0) == -1 && errno == EINVAL);
    CHECK(send_batch(stream[0], a[1], b[1], RIGHTS + 1, 1) == -1 && errno == EINVAL);
    CHECK(send_batch(stream[0], a[1], -1, RIGHTS, 1) == -1 && errno == EBADF);
    CHECK(send_batch(stream[0], a[1], stream[1], RIGHTS, 0) == -1 && errno == ELOOP);
    char mark;
    CHECK(recv(stream[1], &mark, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(send_batch(stream[0], a[1], b[1], RIGHTS, 1) == 1);
    CHECK(send_batch(stream[0], a[1], b[1], RIGHTS, 0) == 1);
    CHECK(send_batch(stream[0], a[1], b[1], RIGHTS, 0) == 1);
    /* Reuse both sender descriptor numbers before passing the whole stream
       to the other ABI. Its queued records must still pin the original ends. */
    CHECK(!close(a[1]) && !close(b[1]));
    CHECK(dup2(a[0], a[1]) == a[1] && dup2(b[0], b[1]) == b[1]);
    send_fd(control, stream[1]);
    CHECK(!close(stream[1]));
    CHECK(read(control, &mark, 1) == 1 && mark == 'D');
    char bytes[4];
    CHECK(read(a[0], bytes, sizeof bytes) == 3 && !memcmp(bytes, "PAT", 3));
    CHECK(read(b[0], bytes, sizeof bytes) == 2 && !memcmp(bytes, "QB", 2));
    /* A leaked reference on a failed send, peek, truncation or unread
       message would leave the peer open and return EAGAIN instead of EOF. */
    CHECK(read(a[0], bytes, 1) == 0 && read(b[0], bytes, 1) == 0);
    CHECK(!close(stream[0]) && !close(a[0]) && !close(a[1]) && !close(b[0]) && !close(b[1]));
}

static void receive_many(int control, pid_t pid)
{
    int stream = receive_fd(control, pid, 0);
    receive_batch(stream, pid, RIGHTS, MSG_PEEK, "PQ");
    receive_batch(stream, pid, RIGHTS, 0, "AB");
    receive_batch(stream, pid, 1, 0, "T");
    CHECK(!close(stream)); /* drop the third queued batch */
    CHECK(write(control, "D", 1) == 1);
}

#ifdef __i386__
int main(int argc, char **argv)
{
    CHECK(argc == 2);
    int sock = atoi(argv[1]);
    int fd = receive_fd(sock, getppid(), 0);
    CHECK(write(fd, "S", 1) == 1);
    send_fd(sock, fd);
    CHECK(close(fd) == 0);
    receive_fd(sock, getppid(), 1);
    CHECK(write(sock, "T", 1) == 1);
    receive_many(sock, getppid());
    send_many(sock);
    return 0;
}
#else
int main(void)
{
    int s[2], one = 1;
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s) == 0);
    for (int i = 0; i < 2; ++i)
        CHECK(setsockopt(s[i], SOL_SOCKET, SO_PASSCRED, &one, sizeof one) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        char number[16];
        snprintf(number, sizeof number, "%d", s[1]);
        close(s[0]);
        execle("/usr/bin/crossmsg32", "crossmsg32", number, (char *)0,
               (char *[]){"LC_ALL=C", "LD_LIBRARY_PATH=/lib32", NULL});
        _exit(127);
    }
    close(s[1]);
    int data[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, data) == 0);
    send_fd(s[0], data[1]);
    close(data[1]);
    int back = receive_fd(s[0], pid, 0);
    char mark;
    CHECK(read(data[0], &mark, 1) == 1 && mark == 'S');
    CHECK(write(back, "W", 1) == 1 && read(data[0], &mark, 1) == 1 && mark == 'W');
    send_fd(s[0], back);
    close(back);
    CHECK(read(s[0], &mark, 1) == 1 && mark == 'T');
    CHECK(read(data[0], &mark, 1) == 0);
    CHECK(!close(data[0]));
    send_many(s[0]);
    receive_many(s[0], pid);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    puts("crossmsg OK");
    return 0;
}
#endif
