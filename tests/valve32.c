/* SPDX-License-Identifier: GPL-2.0-only */
/* Compile as an i386 PIE and run as desktopuser --lib32 /usr/bin/valve32. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/sem.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

_Static_assert(sizeof(void *) == 4 && sizeof(struct epoll_event) == 12, "i386 ABI");
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "valve32 line %d: %s (errno %d)\n", __LINE__, #x, errno); \
    exit(1); } } while (0)

static void reaped(pid_t pid)
{
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void semaphores(void)
{
    /* Use both the legacy i386 ipc multiplexer and direct Linux syscalls. */
    int id = syscall(117, 2, IPC_PRIVATE, 2, 0600, 0, 0);
    CHECK(id >= 0);
    unsigned arg = 2;
    CHECK(!syscall(117, 3, id, 0, SETVAL | 0x100, &arg, 0));
    CHECK(syscall(394, id, 0, GETVAL, 0) == 2);
    struct sembuf ops[] = {{0, -1, 0}, {1, -1, IPC_NOWAIT}};
    CHECK(syscall(117, 1, id, 2, 0, ops, 0) == -1 && errno == EAGAIN);
    CHECK(semctl(id, 0, GETVAL) == 2); /* failed batch rolled back */
    CHECK(!syscall(117, 1, id, 1, 0, ops, 0));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        struct sembuf step = {0, -1, SEM_UNDO};
        _exit(semop(id, &step, 1) || semctl(id, 0, GETVAL) != 0);
    }
    reaped(pid);
    CHECK(semctl(id, 0, GETVAL) == 1);
    struct sembuf wait = {1, -1, 0};
    int32_t now[2] = {0, 0};
    int64_t delay[2] = {0, 1000000};
    CHECK(syscall(117, 4, id, 1, 0, &wait, now) == -1 && errno == EAGAIN);
    CHECK(syscall(420, id, &wait, 1, delay) == -1 && errno == EAGAIN);
    CHECK(!semctl(id, 0, IPC_RMID));
    CHECK(semctl(id, 0, GETVAL) == -1 && errno == EINVAL);
    id = syscall(393, IPC_PRIVATE, 2, 0600);
    CHECK(id >= 0);
    unsigned short pair[] = {7, 9}, copy[2] = {0};
    CHECK(!syscall(394, id, 0, SETALL, pair));
    CHECK(!syscall(394, id, 0, GETALL, copy));
    CHECK(copy[0] == 7 && copy[1] == 9);
    CHECK(!syscall(117, 3, id, 0, IPC_RMID, &arg, 0));
}

static void events(void)
{
    int ep = epoll_create(1), fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(ep >= 0 && fd >= 0);
    struct epoll_event watch = { .events = EPOLLIN, .data.u64 = UINT64_C(0x1234567887654321) };
    struct epoll_event out;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &watch));
    CHECK(!epoll_wait(ep, &out, 1, 1));
    eventfd_t n;
    CHECK(!eventfd_write(fd, 7));
    CHECK(epoll_pwait(ep, &out, 1, 2000, NULL) == 1);
    CHECK(out.events == EPOLLIN && out.data.u64 == watch.data.u64);
    CHECK(!eventfd_read(fd, &n) && n == 7);
    CHECK(eventfd_read(fd, &n) == -1 && errno == EAGAIN);
    watch.events = EPOLLOUT;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, fd, &watch));
    CHECK(epoll_wait(ep, &out, 1, 0) == 1 && out.events == EPOLLOUT);
    CHECK(!epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL));
    CHECK(!close(fd) && !close(ep));
}

static void fifo(void)
{
    char path[96];
    snprintf(path, sizeof path, "/tmp/guest/valve32-%d", (int)getpid());
    CHECK(!syscall(297, AT_FDCWD, path, S_IFIFO | 0600, 0));
    CHECK(mkfifo(path, 0600) == -1 && errno == EEXIST);
    struct stat64 st;
    CHECK(!stat64(path, &st) && S_ISFIFO(st.st_mode) && st.st_uid == getuid());
    CHECK(open(path, O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    int rd = open(path, O_RDONLY | O_NONBLOCK);
    struct epoll_event ev = { .events = EPOLLIN };
    CHECK(ep >= 0 && rd >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, rd, &ev));
    CHECK(!epoll_wait(ep, &ev, 1, 0));
    int wr = open(path, O_WRONLY | O_NONBLOCK);
    char c;
    CHECK(wr >= 0 && read(rd, &c, 1) == -1 && errno == EAGAIN);
    CHECK(!unlink(path) && !mkfifo(path, 0600));
    CHECK(write(wr, "A", 1) == 1);
    CHECK(epoll_wait(ep, &ev, 1, 500) == 1 && (ev.events & EPOLLIN));
    CHECK(read(rd, &c, 1) == 1 && c == 'A');
    CHECK(!close(wr));
    CHECK(epoll_wait(ep, &ev, 1, 500) == 1 && (ev.events & EPOLLHUP));
    CHECK(!read(rd, &c, 1) && !close(rd) && !close(ep));
    int both = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    CHECK(both >= 0 && write(both, "B", 1) == 1);
    CHECK(read(both, &c, 1) == 1 && c == 'B' && !close(both));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        wr = open(path, O_WRONLY);
        _exit(wr < 0 || write(wr, "C", 1) != 1);
    }
    rd = open(path, O_RDONLY);
    CHECK(rd >= 0 && read(rd, &c, 1) == 1 && c == 'C');
    reaped(pid);
    CHECK(!close(rd) && !unlink(path));
}

int main(void)
{
    CHECK(getuid() == 1000);
    semaphores();
    events();
    fifo();
    puts("valve32 OK");
    return 0;
}
