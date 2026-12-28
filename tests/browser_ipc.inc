/* SPDX-License-Identifier: GPL-2.0-only */
/* Pass a fresh stream over the zygote control socket after the worker
 * entered its empty root. Pass an unlinked shared region on the stream,
 * then wake the browser twice. Use CMSG_LEN without trailing padding. */
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>

enum { LINK_BYTES = 128 * 1024 };

static void send_right(int sock, int fd)
{
    char byte = 'm';
    struct iovec vec = {&byte, 1};
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof fd)]; } c = {0};
    struct msghdr m = {.msg_iov = &vec, .msg_iovlen = 1, .msg_control = c.data,
                       .msg_controllen = CMSG_LEN(sizeof fd)};
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    CHECK(h);
    h->cmsg_len = m.msg_controllen;
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(h), &fd, sizeof fd);
    CHECK(sendmsg(sock, &m, MSG_NOSIGNAL) == 1);
    CHECK(!close(fd));
}

static int receive_right(int sock)
{
    struct pollfd ready = {.fd = sock, .events = POLLIN};
    CHECK(poll(&ready, 1, 15000) == 1 && (ready.revents & POLLIN));
    int fd;
    char byte;
    struct iovec vec = {&byte, 1};
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof fd)]; } c;
    struct msghdr m = {.msg_iov = &vec, .msg_iovlen = 1, .msg_control = c.data,
                       .msg_controllen = sizeof c.data};
    CHECK(recvmsg(sock, &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC) == 1 && byte == 'm');
    CHECK(!(m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)));
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    CHECK(h && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS &&
          h->cmsg_len == CMSG_LEN(sizeof fd));
    memcpy(&fd, CMSG_DATA(h), sizeof fd);
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    return fd;
}

/* A Chromium zygote receives launch descriptors before the child exists.
   HistogramSharedMemory takes a writable region and FieldTrial takes an
   independently opened, strictly read-only file. Keep the creator's mapping
   but close its fds before the receiver forks. */
enum { HISTOGRAM = 2 << 20, FIELD_TRIAL = 256 << 10 };

static volatile unsigned char *create_region(int control, int bytes)
{
    const char name[] = "/dev/shm/.browser-startup";
    int writable = open(name, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    int readonly = open(name, O_RDONLY | O_CLOEXEC);
    CHECK(writable >= 0 && readonly >= 0 && !unlink(name));
    CHECK(!ftruncate(writable, bytes) && !fallocate(writable, 0, 0, bytes));
    struct stat w, r;
    CHECK(!syscall(SYS_fstat, writable, &w) && !syscall(SYS_fstat, readonly, &r));
    CHECK(w.st_dev == r.st_dev && w.st_ino == r.st_ino && r.st_size == bytes);
    volatile unsigned char *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                     MAP_SHARED, writable, 0);
    CHECK(p != MAP_FAILED);
    p[bytes-1] = bytes == HISTOGRAM ? 34 : 8;
    if (bytes == HISTOGRAM) {
        CHECK(!close(readonly));
        send_right(control, writable);
    } else {
        CHECK(!close(writable));
        send_right(control, readonly);
    }
    return p;
}

static void region_worker(int rw, int ro)
{
    CHECK((fcntl(rw, F_GETFL) & O_ACCMODE) == O_RDWR);
    CHECK((fcntl(ro, F_GETFL) & O_ACCMODE) == O_RDONLY);
    volatile unsigned char *h = mmap(NULL, HISTOGRAM, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
    volatile unsigned char *t = mmap(NULL, FIELD_TRIAL, PROT_READ, MAP_SHARED, ro, 0);
    CHECK(h != MAP_FAILED && t != MAP_FAILED);
    CHECK(mmap(NULL, FIELD_TRIAL, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED);
    CHECK(!close(rw) && !close(ro));
    CHECK(h[HISTOGRAM-1] == 34 && t[FIELD_TRIAL-1] == 8);
    h[0] = h[HISTOGRAM-1] + t[FIELD_TRIAL-1];
    CHECK(!munmap((void *)h, HISTOGRAM) && !munmap((void *)t, FIELD_TRIAL));
}

static void browser_worker(int control)
{
    int stream = receive_right(control);
    CHECK(fcntl(stream, F_GETFL) & O_NONBLOCK);
    int rw = receive_right(stream), ro = receive_right(stream), wake = receive_right(stream);
    CHECK((fcntl(rw, F_GETFL) & O_ACCMODE) == O_RDWR);
    CHECK((fcntl(ro, F_GETFL) & O_ACCMODE) == O_RDONLY);
    CHECK(mmap(NULL, LINK_BYTES, PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED);
    volatile unsigned char *view = mmap(NULL, LINK_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
    volatile unsigned char *tail = mmap(NULL, 4096, PROT_READ, MAP_SHARED, ro, LINK_BYTES - 4096);
    CHECK(view != MAP_FAILED && tail != MAP_FAILED);
    void *slot = (void *)(2UL << 40);
    volatile unsigned char *alias = mmap(slot, 4096, PROT_READ,
        MAP_SHARED | MAP_FIXED_NOREPLACE, ro, LINK_BYTES - 4096);
    CHECK(alias == slot && !close(rw) && !close(ro));
    CHECK(mprotect(slot, 4096, PROT_READ | PROT_WRITE) < 0 && errno == EACCES);
    CHECK(view[0] == 17 && tail[4095] == 23);
    for (unsigned i = 0; i < 2; ++i) {
        view[LINK_BYTES - 1] = 24 + i;
        CHECK(tail[4095] == 24 + i && alias[4095] == tail[4095]);
        eventfd_t one = 1;
        CHECK(write(wake, &one, sizeof one) == sizeof one);
        struct pollfd p = {.fd = stream, .events = POLLIN};
        char ack;
        CHECK(poll(&p, 1, 15000) == 1 && read(stream, &ack, 1) == 1 && ack == 'y');
    }
    CHECK(!munmap(slot, 4096));
    CHECK(!munmap((void *)tail, 4096) && !munmap((void *)view, LINK_BYTES));
    CHECK(!close(wake) && !close(stream));
}

static void browser_ipc(int control)
{
    static const char name[] = "/dev/shm/.browser-ipc-test";
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    CHECK(!fcntl(pair[1], F_SETFL, O_NONBLOCK));
    int rw = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    int ro = open(name, O_RDONLY);
    CHECK(rw >= 0 && ro >= 0 && !ftruncate(rw, LINK_BYTES));
    CHECK(!fallocate(rw, 0, 0, LINK_BYTES));
    struct stat w, r;
    CHECK(!syscall(SYS_fstat, rw, &w) && !syscall(SYS_fstat, ro, &r));
    CHECK(w.st_dev == r.st_dev && w.st_ino == r.st_ino && w.st_size == LINK_BYTES);
    CHECK(!unlink(name) && access(name, F_OK) == -1 && errno == ENOENT);
    volatile unsigned char *buf = mmap(NULL, LINK_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
    CHECK(buf != MAP_FAILED);
    buf[0] = 17;
    buf[LINK_BYTES - 1] = 23;
    int ep = epoll_create1(0), wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    struct epoll_event ev = {.events = EPOLLIN | EPOLLONESHOT, .data.u64 = 123};
    CHECK(ep >= 0 && wake >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, wake, &ev));
    send_right(control, pair[1]);
    send_right(pair[0], rw);
    send_right(pair[0], ro);
    send_right(pair[0], dup(wake));
    for (unsigned i = 0; i < 2; ++i) {
        struct epoll_event got;
        eventfd_t value;
        CHECK(epoll_wait(ep, &got, 1, 15000) == 1 && got.data.u64 == 123 && (got.events & EPOLLIN));
        CHECK(!epoll_wait(ep, &got, 1, 0));
        CHECK(read(wake, &value, sizeof value) == sizeof value && value == 1);
        CHECK(buf[LINK_BYTES - 1] == 24 + i);
        CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, wake, &ev) && write(pair[0], "y", 1) == 1);
    }
    CHECK(!munmap((void *)buf, LINK_BYTES) && !close(pair[0]) && !close(ep) && !close(wake));
    static const char ok[] = "SteamRT 128 KiB shared IPC, descriptor passing and epoll OK\n";
    CHECK(write(1, ok, sizeof ok - 1) > 0);
}
