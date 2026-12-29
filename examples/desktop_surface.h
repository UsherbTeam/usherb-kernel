/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional, private display channel between YDE and a guest compositor.
 * One writer per sealed-size memfd. Only the desktop reads physical evdev.
 * The return pipe carries input_event records, ABS_X/Y in client pixels,
 * SYN_REPORT at each position and SYN_CONFIG to request a normal close. */
#ifndef USHERB_DESKTOP_SURFACE_H
#define USHERB_DESKTOP_SURFACE_H

#include <fcntl.h>
#include <linux/input.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define DESKTOP_SURFACE_FD "USHERB_SURFACE_FD"
#define DESKTOP_INPUT_FD "USHERB_INPUT_FD"
enum { DESKTOP_MAGIC = 0x59444502, DESKTOP_W = 800, DESKTOP_H = 600 };
struct desktop_surface {
    uint32_t magic, sequence;
    /* A client can withdraw its final window during ordinary teardown.
     * This bit only controls visibility. Process lifetime belongs to waitpid. */
    union {
        uint32_t withdrawn;
        /* X11 uses an extended surface and never withdraws it. Only YDE
         * writes this field. A focus change invalidates queued input even
         * if the nonblocking pipe is full. Keep the existing wire size. */
        uint32_t input_epoch;
    };
    uint32_t pixels[DESKTOP_H * DESKTOP_W];
};

/* XFixes uses premultiplied ARGB and a hotspot within the sprite.
 * Keep shape changes independent of damage to the application frame.
 * No cursor coordinates cross this channel. Only YDE can position it. */
enum { X_POINTER_MAX = 64 };
struct x_pointer_image {
    uint32_t width, height, hot_x, hot_y;
    uint32_t pixels[X_POINTER_MAX * X_POINTER_MAX];
};
struct desktop_xwindow {
    struct desktop_surface surface;
    uint32_t cursor_sequence;
    struct x_pointer_image cursor;
};

/* Odd while drawing. The consumer never waits for a stalled writer. */
static inline void desktop_begin(struct desktop_surface *s)
{
    __atomic_add_fetch(&s->sequence, 1, __ATOMIC_ACQ_REL);
}

static inline void desktop_end(struct desktop_surface *s)
{
    __atomic_add_fetch(&s->sequence, 1, __ATOMIC_RELEASE);
}

static inline int desktop_fd(const char *name)
{
    const char *p = getenv(name);
    if (!p) return -1;
    int fd = 0;
    for (; *p; ++p) {
        if (*p < '0' || *p > '9' || fd > 6553) return -1;
        fd = fd * 10 + *p - '0';
    }
    return fd >= 3 ? fd : -1;
}

static inline void desktop_forget(void)
{
    unsetenv(DESKTOP_SURFACE_FD);
    unsetenv(DESKTOP_INPUT_FD);
}

/* No channel means direct, standalone operation. Never fall back to
 * physical input when a supplied channel is broken. */
static inline int desktop_attach_size(struct desktop_surface **out, int *input, size_t bytes)
{
    if (bytes != sizeof(struct desktop_surface) && bytes != sizeof(struct desktop_xwindow)) return -1;
    if (!getenv(DESKTOP_SURFACE_FD) && !getenv(DESKTOP_INPUT_FD)) return 0;
    int fd = desktop_fd(DESKTOP_SURFACE_FD), rd = desktop_fd(DESKTOP_INPUT_FD);
    desktop_forget();
    struct stat st;
    int seals = fcntl(fd, F_GET_SEALS);
    int flags = fcntl(rd, F_GETFL);
    if (fd < 0 || rd < 0 || rd == fd || seals < 0 || flags < 0 ||
        !(seals & F_SEAL_SHRINK) || !(seals & F_SEAL_GROW) ||
        !(flags & O_NONBLOCK) || fcntl(rd, F_SETFD, FD_CLOEXEC) ||
        fstat(fd, &st) || st.st_size != (off_t)bytes) return -1;
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return -1;
    struct desktop_surface *s = (struct desktop_surface *)p;
    if (s->magic != DESKTOP_MAGIC) {
        munmap(p, bytes);
        return -1;
    }
    *out = s;
    *input = rd;
    return 1;
}

static inline int desktop_attach(struct desktop_surface **out, int *input)
{
    return desktop_attach_size(out, input, sizeof(struct desktop_surface));
}
#endif
