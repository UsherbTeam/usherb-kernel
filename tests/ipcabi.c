/* SPDX-License-Identifier: GPL-2.0-only */
/* These tests exercise the x86-64 ABI from a disposable package disk. */
#include <asm/unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/select.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>

static long sys(long nr, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile ("syscall" : "=a"(result) : "a"(nr), "D"(a), "S"(b),
                      "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "cc", "memory");
    return result;
}

#define call(n, a, b, c) sys(__NR_##n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define CHECK(ok) do { if (!(ok)) call(exit, __LINE__, 0, 0); } while (0)
#define closefd(fd) CHECK(!call(close, fd, 0, 0))

static void wait_ok(int child)
{
    int status;
    CHECK(call(wait4, child, &status, 0) == child);
    if (WIFEXITED(status) && WEXITSTATUS(status)) call(exit, WEXITSTATUS(status), 0, 0);
    CHECK(status == 0);
    CHECK(call(wait4, child, 0, WNOHANG) == -ECHILD);
}

/* Substantially larger than a pipe. EOF must follow the last writer. */
static void stream(void)
{
    int pipe[2];
    CHECK(!call(pipe2, pipe, O_CLOEXEC, 0));
    int ep = call(epoll_create1, EPOLL_CLOEXEC, 0, 0);
    CHECK(ep >= 0);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 0x1234aaaa55556666ULL};
    CHECK(!sys(__NR_epoll_ctl, ep, EPOLL_CTL_ADD, pipe[0], (long)&event, 0, 0));
    struct epoll_event out;
    CHECK(!sys(__NR_epoll_wait, ep, (long)&out, 1, 0, 0, 0));
    enum { length = 128*1024+57 };
    static unsigned char data[16384];
    int child = call(fork, 0, 0, 0);
    CHECK(child >= 0);
    if (!child) {
        closefd(ep);
        closefd(pipe[0]);
        for (int done = 0; done < length;) {
            int amount = length-done;
            if (amount > (int)sizeof data) amount = sizeof data;
            for (int i = 0; i < amount; ++i) data[i] = (done+i)%251;
            long n = call(write, pipe[1], data, amount);
            CHECK(n > 0 && n <= amount);
            done += n;
        }
        call(exit, 0, 0, 0);
    }
    closefd(pipe[1]);
    CHECK(sys(__NR_epoll_wait, ep, (long)&out, 1, 5000, 0, 0) == 1);
    CHECK((out.events & EPOLLIN) && out.data.u64 == event.data.u64);
    CHECK(sys(__NR_epoll_wait, ep, (long)&out, 1, 0, 0, 0) == 1);
    CHECK(!sys(__NR_epoll_ctl, ep, EPOLL_CTL_DEL, pipe[0], 0, 0, 0));
    closefd(ep);
    unsigned long rd = 1UL << pipe[0];
    CHECK(call(select, pipe[0]+1, &rd, 0) == 1 && (rd & (1UL << pipe[0])));
    int done = 0;
    for (;;) {
        long n = call(read, pipe[0], data, 3007);
        CHECK(n >= 0 && n <= 3007);
        if (!n) break;
        for (int i = 0; i < n; ++i) CHECK(data[i] == (done+i)%251);
        done += n;
    }
    CHECK(done == length);
    /* EOF here means the child exited and is waiting to be reaped. */
    CHECK(call(poll, 0, 0, 2) == 0);
    closefd(pipe[0]);
    wait_ok(child);
}

static void transfer(void)
{
    int pair[2];
    CHECK(!sys(__NR_socketpair, AF_UNIX, SOCK_STREAM|SOCK_CLOEXEC, 0, (long)pair, 0, 0));
    int child = call(fork, 0, 0, 0);
    CHECK(child >= 0);
    unsigned char byte = 0;
    struct iovec vec = { &byte, 1 };
    union { struct cmsghdr align; unsigned char data[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr msg = { .msg_iov = &vec, .msg_iovlen = 1, .msg_control = control.data,
                          .msg_controllen = sizeof control.data };
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (!child) {
        closefd(pair[0]);
        int fd = call(memfd_create, "transit", 1, 0);
        CHECK(fd >= 0 && !call(ftruncate, fd, 4096, 0));
        CHECK(call(write, fd, "X", 1) == 1);
        byte = 42;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        *(int *)CMSG_DATA(c) = fd;
        CHECK(call(sendmsg, pair[1], &msg, 0) == 1);
        closefd(fd);
        closefd(pair[1]);
        call(exit, 0, 0, 0);
    }
    closefd(pair[1]);
    /* Sender and its last reference must be gone before dequeue. */
    wait_ok(child);
    CHECK(call(recvmsg, pair[0], &msg, MSG_CMSG_CLOEXEC) == 1 && byte == 42);
    CHECK(!(msg.msg_flags & MSG_CTRUNC) && c->cmsg_level == SOL_SOCKET &&
          c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int)));
    int fd = *(int *)CMSG_DATA(c);
    CHECK(call(fcntl, fd, F_GETFD, 0) == FD_CLOEXEC);
    long addr = sys(__NR_mmap, 0, 4096, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(addr > 0);
    closefd(fd);
    CHECK(*(unsigned char *)addr == 'X');
    CHECK(!call(munmap, addr, 4096, 0));
    CHECK(!call(read, pair[0], &byte, 1));
    closefd(pair[0]);
}

static void named(void)
{
    static const struct sockaddr_un path = {.sun_family = AF_UNIX, .sun_path="/tmp/usherb.sock"};
    int listen_fd = call(socket, AF_UNIX, SOCK_STREAM, 0);
    CHECK(listen_fd >= 0);
    CHECK(!call(bind, listen_fd, &path, sizeof path));
    CHECK(!call(listen, listen_fd, 2, 0));
    int child = call(fork, 0, 0, 0);
    CHECK(child >= 0);
    char value;
    if (!child) {
        closefd(listen_fd);
        int fd = call(socket, AF_UNIX, SOCK_STREAM, 0);
        CHECK(fd >= 0 && !call(connect, fd, &path, sizeof path));
        CHECK(call(write, fd, "x", 1) == 1);
        CHECK(call(read, fd, &value, 1) == 1 && value == 'y');
        call(exit, 0, 0, 0);
    }
    int fd = sys(__NR_accept4, listen_fd, 0, 0, SOCK_CLOEXEC, 0, 0);
    CHECK(fd >= 0);
    CHECK(!call(unlink, path.sun_path, 0, 0));
    closefd(listen_fd);
    CHECK(call(read, fd, &value, 1) == 1 && value == 'x');
    CHECK(call(write, fd, "y", 1) == 1);
    closefd(fd);
    wait_ok(child);
}

static void notify(void)
{
    int fd = call(eventfd2, 0, EFD_NONBLOCK | EFD_CLOEXEC, 0);
    CHECK(fd >= 0);
    unsigned long count = 0;
    CHECK(call(read, fd, &count, sizeof count) == -EAGAIN);
    CHECK(call(read, fd, &count, 1) == -EINVAL);
    int ep = call(epoll_create1, 0, 0, 0);
    CHECK(ep >= 0);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 123};
    CHECK(!sys(__NR_epoll_ctl, ep, EPOLL_CTL_ADD, fd, (long)&event, 0, 0));
    CHECK(!sys(__NR_epoll_wait, ep, (long)&event, 1, 1, 0, 0));
    int child = call(fork, 0, 0, 0);
    CHECK(child >= 0);
    if (!child) {
        count = 42;
        CHECK(call(write, fd, &count, sizeof count) == sizeof count);
        call(exit, 0, 0, 0);
    }
    CHECK(sys(__NR_epoll_wait, ep, (long)&event, 1, 2000, 0, 0) == 1);
    CHECK(event.data.u64 == 123 && (event.events & EPOLLIN));
    CHECK(call(read, fd, &count, sizeof count) == sizeof count && count == 42);
    wait_ok(child);
    CHECK(!sys(__NR_epoll_wait, ep, (long)&event, 1, 0, 0, 0));
    closefd(fd);
    closefd(ep);
}

static void signals(void)
{
    int child = call(fork, 0, 0, 0);
    CHECK(child >= 0);
    if (!child) for (;;) __asm__ volatile ("pause");
    int status;
    CHECK(!call(kill, child, SIGSTOP, 0));
    CHECK(call(wait4, child, &status, WUNTRACED) == child && WIFSTOPPED(status));
    CHECK(!call(kill, child, SIGCONT, 0));
    CHECK(call(wait4, child, &status, WCONTINUED) == child && WIFCONTINUED(status));
    CHECK(!call(kill, child, SIGKILL, 0));
    CHECK(call(wait4, child, &status, 0) == child && WTERMSIG(status) == SIGKILL);
    child = call(fork, 0, 0, 0);
    CHECK(child >= 0);
    if (!child) for (;;) __asm__ volatile ("pause");
    CHECK(!call(kill, child, SIGTERM, 0));
    CHECK(call(wait4, child, &status, 0) == child && WTERMSIG(status) == SIGTERM);

    unsigned long ignore[4] = {1, 0, 0, 0};
    CHECK(!sys(__NR_rt_sigaction, SIGCHLD, (long)ignore, 0, 8, 0, 0));
    for (int i = 0; i < 9; ++i) {
        child = call(fork, 0, 0, 0);
        CHECK(child >= 0);
        if (!child) call(exit, 0, 0, 0);
        CHECK(call(wait4, child, &status, 0) == -ECHILD);
    }
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void)
{
    stream();
    for (int i = 0; i < 6; ++i) transfer();
    named();
    notify();
    signals();
    call(exit, 0, 0, 0);
    __builtin_unreachable();
}
