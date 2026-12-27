/* SPDX-License-Identifier: GPL-2.0-only */
/* Test-only x86-64 ELF. Exercise the build host's Linux evdev UAPI in a VM
 * driven entirely over serial. No keyboard or mouse events are injected. */
#include <linux/input.h>
#include <sys/stat.h>
#include <time.h>
#include <asm/errno.h>
#include <asm/fcntl.h>
#include <asm/poll.h>
#include <asm/unistd.h>

_Static_assert(sizeof(struct input_event) == 24, "Linux x86-64 input_event");

static long sys(long nr, long a, long b, long c, long d, long e)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    long result;
    __asm__ volatile ("syscall" : "=a"(result) : "a"(nr), "D"(a), "S"(b), "d"(c),
                      "r"(r10), "r"(r8) : "rcx", "r11", "cc", "memory");
    return result;
}

#define call(n, a, b, c) sys(__NR_##n, (long)(a), (long)(b), (long)(c), 0, 0)
#define ppoll_pair(fds, ts) sys(__NR_ppoll, (long)(fds), 2, (long)(ts), 0, 8)
/* A failing child's exit status identifies the assertion in the CI log. */
#define CHECK(ok) do { if (!(ok)) call(exit, __LINE__, 0, 0); } while (0)

static int bit(const unsigned char *map, long bytes, unsigned code)
{
    return bytes > (long)(code / 8) && (map[code / 8] & (1u << (code % 8)));
}

static void capabilities(int fd, int mouse)
{
    int version;
    struct input_id id;
    CHECK(!call(ioctl, fd, EVIOCGVERSION, &version) && version == EV_VERSION);
    CHECK(!call(ioctl, fd, EVIOCGID, &id) && id.bustype == BUS_I8042);

    char name[128];
    long n = call(ioctl, fd, EVIOCGNAME(sizeof name), name);
    CHECK(n > 1 && n <= (long)sizeof name && name[0] && !name[n - 1]);

    unsigned char types[8], keys[(KEY_CNT + 7) / 8], axes[8];
    n = call(ioctl, fd, EVIOCGBIT(0, sizeof types), types);
    CHECK(n <= (long)sizeof types && bit(types, n, EV_SYN) && bit(types, n, EV_KEY));
    CHECK(bit(types, n, EV_REL) == mouse);

    n = call(ioctl, fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
    CHECK(n <= (long)sizeof keys && bit(keys, n, mouse ? BTN_LEFT : KEY_A));
    if (mouse) {
        n = call(ioctl, fd, EVIOCGBIT(EV_REL, sizeof axes), axes);
        CHECK(n <= (long)sizeof axes && bit(axes, n, REL_X) && bit(axes, n, REL_Y));
    }

    /* The length encoded in an ioctl can be smaller than a kernel bitmap. */
    unsigned char small[8] = {0, 0xa5};
    CHECK(call(ioctl, fd, EVIOCGBIT(0, 1), small) == 1);
    CHECK(bit(small, 1, EV_KEY) && small[1] == 0xa5);
    CHECK(call(ioctl, fd, EVIOCGVERSION, 0) == -EFAULT);
    CHECK(call(ioctl, fd, EVIOCGBIT(EV_KEY, sizeof keys), -1) == -EFAULT);
}

static int probe(const char *path, int index)
{
    const int flags = O_RDONLY | O_NONBLOCK;
    struct stat node, opened;
    CHECK(!call(stat, path, &node, 0) && S_ISCHR(node.st_mode));
    CHECK(node.st_rdev == (unsigned long)((13 << 8) | (64 + index)));
    int fd = call(open, path, flags, 0);
    CHECK(fd >= 0);
    CHECK(!call(fstat, fd, &opened, 0) && S_ISCHR(opened.st_mode));
    CHECK(opened.st_rdev == node.st_rdev && opened.st_ino == node.st_ino);

    int copy = call(dup, fd, 0, 0);
    CHECK(copy >= 0 && copy != fd);
    CHECK(!call(close, fd, 0, 0));
    CHECK(call(fstat, fd, &opened, 0) == -EBADF);
    /* Usherb currently allows one open description per input device. */
    CHECK(call(open, path, flags, 0) == -EBUSY);
    long mode = call(fcntl, copy, F_GETFL, 0);
    CHECK(mode >= 0 && (mode & O_NONBLOCK));
    capabilities(copy, index);

    struct input_event event;
    CHECK(call(read, copy, &event, sizeof event - 1) == -EINVAL);
    CHECK(call(read, copy, &event, sizeof event) == -EAGAIN);
    CHECK(!call(close, copy, 0, 0));
    fd = call(open, path, flags, 0);
    CHECK(fd >= 0);
    return fd;
}

static long monotonic_ns(void)
{
    struct timespec now;
    CHECK(!call(clock_gettime, CLOCK_MONOTONIC, &now, 0));
    return now.tv_sec * 1000000000L + now.tv_nsec;
}

void _start(void)
{
    int keyboard = probe("/dev/input/event0", 0);
    int mouse = probe("/dev/input/event1", 1);
    CHECK(keyboard != mouse);
    struct pollfd fds[] = {{keyboard, POLLIN, POLLERR}, {mouse, POLLIN, POLLERR}};
    CHECK(call(poll, 0, 2, 0) == -EFAULT);
    CHECK(call(poll, fds, 2, 0) == 0);
    CHECK(!fds[0].revents && !fds[1].revents);

    /* A finite wait must actually wait. Leave room for late QEMU wakeups. */
    long start = monotonic_ns();
    CHECK(call(poll, fds, 2, 2) == 0);
    CHECK(monotonic_ns() - start >= 2000000 && !fds[0].revents && !fds[1].revents);
    struct timespec timeout = {0, 2000000};
    start = monotonic_ns();
    CHECK(ppoll_pair(fds, &timeout) == 0);
    CHECK(monotonic_ns() - start >= 2000000 && !fds[0].revents && !fds[1].revents);

    timeout = (struct timespec){0, 0};
    CHECK(ppoll_pair(0, &timeout) == -EFAULT);
    CHECK(ppoll_pair(fds, -1) == -EFAULT);
    timeout = (struct timespec){-1, 0};
    CHECK(ppoll_pair(fds, &timeout) == -EINVAL);
    timeout = (struct timespec){0, -1};
    CHECK(ppoll_pair(fds, &timeout) == -EINVAL);
    timeout = (struct timespec){0, 1000000000};
    CHECK(ppoll_pair(fds, &timeout) == -EINVAL);

    /* Both descriptions intentionally remain live. A second invocation
     * must acquire both again after the kernel tears this process down. */
    call(exit, 0, 0, 0);
    __builtin_unreachable();
}
