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
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    puts("crossmsg OK");
    return 0;
}
#endif
