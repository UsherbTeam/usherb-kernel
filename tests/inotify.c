/* SPDX-License-Identifier: GPL-2.0-only */
/* Native guest test. Both Linux ABIs use the system's inotify headers. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "inotify failed line %d: %s errno=%d\n", __LINE__, #x, errno); \
    exit(1); } } while (0)
#define CONFIG "/usr/share/usherb/session.conf"
_Static_assert(sizeof(struct inotify_event) == 16, "Linux wire size");

static uint32_t event(int fd, int wd, uint32_t mask, const char *name)
{
    _Alignas(struct inotify_event) unsigned char bytes[272];
    struct inotify_event *e = (void *)bytes;
    size_t tail = name ? (strlen(name) + 16) & ~15u : 0;
    ssize_t n = read(fd, bytes, sizeof *e + tail);
    CHECK(n == (ssize_t)(sizeof *e + tail));
    CHECK(e->wd == wd && e->mask == mask && e->len == tail);
    if (name) {
        CHECK(!memcmp(e->name, name, strlen(name)));
        for (size_t i = strlen(name); i < tail; ++i) CHECK(!e->name[i]);
    }
    return e->cookie;
}

int main(void)
{
    char dir[] = DESKTOP_TMP "/notify-XXXXXX";
    CHECK(getuid() == DESKTOP_UID && mkdtemp(dir) && !chdir(dir));
    CHECK(inotify_init1(1) < 0 && errno == EINVAL);
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int alias = dup(fd), ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(fd >= 0 && alias >= 0 && ep >= 0);
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC && (fcntl(alias, F_GETFL) & O_NONBLOCK));
    CHECK(inotify_add_watch(ep, ".", IN_CREATE) < 0 && errno == EINVAL);
    CHECK(inotify_add_watch(fd, ".", 0) < 0 && errno == EINVAL);
    CHECK(inotify_add_watch(fd, "/proc/self/status", IN_ACCESS) < 0);
    CHECK(inotify_add_watch(fd, "/etc/shadow", IN_ACCESS) < 0);
    CHECK(inotify_add_watch(fd, "absent", IN_CREATE) < 0 && errno == ENOENT);

    struct epoll_event edge = {.events = EPOLLIN | EPOLLET, .data.u64 = 731};
    struct pollfd p = {fd, POLLIN | POLLOUT, 0};
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &edge));
    CHECK(!poll(&p, 1, 0) && !epoll_wait(ep, &edge, 1, 0));
    uint32_t dbus = IN_CLOSE_WRITE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM;
    int wd = inotify_add_watch(fd, dir, dbus | IN_ONLYDIR);
    CHECK(wd > 0 && inotify_add_watch(alias, ".", IN_CREATE | IN_MASK_ADD) == wd);
    CHECK(inotify_add_watch(fd, ".", IN_OPEN | IN_MASK_CREATE) < 0 && errno == EEXIST);
    int f = open("a", O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(f >= 0);
    int other = dup(f);
    CHECK(other >= 0 && !close(f));
    int available;
    CHECK(!ioctl(fd, FIONREAD, &available) && available == 32);
    CHECK(write(other, "ab", 2) == 2 && !close(other));
    CHECK(!ioctl(fd, FIONREAD, &available) && available == 64);
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
    CHECK(epoll_wait(ep, &edge, 1, 0) == 1 && edge.data.u64 == 731 && edge.events == EPOLLIN);
    CHECK(!epoll_wait(ep, &edge, 1, 0));
    _Alignas(struct inotify_event) unsigned char record[32];
    CHECK(read(fd, record, 31) < 0 && errno == EINVAL);
    CHECK(syscall(SYS_read, fd, (void *)1, 32) < 0 && errno == EFAULT);
    struct iovec vec[] = {{record, 7}, {record + 7, 25}};
    CHECK(readv(alias, vec, 2) == 32);
    struct inotify_event *e = (void *)record;
    CHECK(e->wd == wd && e->mask == IN_CREATE && e->len == 16 && !memcmp(e->name, "a", 2));
    CHECK(!event(fd, wd, IN_CLOSE_WRITE, "a"));
    CHECK(read(fd, record, sizeof record) < 0 && errno == EAGAIN);

    CHECK(inotify_add_watch(fd, "a", IN_ACCESS | IN_ONLYDIR) < 0 && errno == ENOTDIR);
    int file = inotify_add_watch(fd, "a", IN_MOVE_SELF | IN_ATTRIB | IN_MODIFY);
    CHECK(file > 0 && file != wd && !rename("a", "b"));
    CHECK(epoll_wait(ep, &edge, 1, 0) == 1);
    uint32_t cookie = event(fd, wd, IN_MOVED_FROM, "a");
    CHECK(cookie && event(fd, wd, IN_MOVED_TO, "b") == cookie);
    CHECK(!event(fd, file, IN_MOVE_SELF, NULL));
    CHECK(!chmod("b", 0640));
    CHECK(!event(fd, file, IN_ATTRIB, NULL));
    f = open("b", O_WRONLY);
    CHECK(f >= 0 && write(f, "c", 1) == 1 && write(f, "d", 1) == 1 && !close(f));
    CHECK(!event(fd, file, IN_MODIFY, NULL)); /* adjacent identical events merge */
    CHECK(!event(fd, wd, IN_CLOSE_WRITE, "b"));
    CHECK(inotify_add_watch(fd, "b", IN_DELETE_SELF) == file);
    CHECK(!unlink("b"));
    CHECK(!event(fd, wd, IN_DELETE, "b"));
    CHECK(!event(fd, file, IN_DELETE_SELF, NULL));
    CHECK(!event(fd, file, IN_IGNORED, NULL));
    CHECK(inotify_rm_watch(fd, file) < 0 && errno == EINVAL);
    CHECK(!inotify_rm_watch(alias, wd));
    CHECK(!event(fd, wd, IN_IGNORED, NULL));
    CHECK(!close(fd) && !close(ep));

    /* Real reads on the signed configuration file and bounded overflow. */
    wd = inotify_add_watch(alias, CONFIG, IN_OPEN | IN_ACCESS | IN_CLOSE_NOWRITE);
    f = open(CONFIG, O_RDONLY);
    CHECK(wd > 0 && f >= 0 && read(f, record, 1) == 1 && !close(f));
    CHECK(!event(alias, wd, IN_OPEN, NULL));
    CHECK(!event(alias, wd, IN_ACCESS, NULL));
    CHECK(!event(alias, wd, IN_CLOSE_NOWRITE, NULL));
    for (int i = 0; i < 80; ++i) {
        f = open(CONFIG, O_RDONLY);
        CHECK(f >= 0 && !close(f));
    }
    for (int i = 0; i < 64; ++i) {
        CHECK(!event(alias, wd, IN_OPEN, NULL));
        CHECK(!event(alias, wd, IN_CLOSE_NOWRITE, NULL));
    }
    CHECK(!event(alias, -1, IN_Q_OVERFLOW, NULL));
    CHECK(read(alias, record, sizeof record) < 0 && errno == EAGAIN);
    CHECK(!close(alias));

    /* Legacy syscall, inherited watch, single-use mark and directory bit. */
    fd = syscall(SYS_inotify_init);
    CHECK(fd >= 0 && !fcntl(fd, F_GETFD) && !(fcntl(fd, F_GETFL) & O_NONBLOCK));
    wd = inotify_add_watch(fd, ".", IN_CREATE | IN_ONLYDIR | IN_ONESHOT);
    CHECK(wd > 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(close(fd) || mkdir("sub", 0700));
    p = (struct pollfd){fd, POLLIN, 0};
    CHECK(poll(&p, 1, 5000) == 1 && p.revents == POLLIN);
    CHECK(!event(fd, wd, IN_CREATE | IN_ISDIR, "sub"));
    CHECK(!event(fd, wd, IN_IGNORED, NULL));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!rmdir("sub") && !poll(&p, 1, 0) && !close(fd));
    CHECK(!chdir(DESKTOP_HOME) && !rmdir(dir));
    puts("inotify OK");
    return 0;
}
