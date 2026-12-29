/* SPDX-License-Identifier: GPL-2.0-only */
/* Host-side YDE producer checks. No desktop, X client or account needed. */
#define _GNU_SOURCE
#ifndef NATIVE_DESKTOP
#define NATIVE_DESKTOP
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { W = 1280 };
#include "../examples/linuxapps.h"

static int qt_available(const char *name)
{
    (void)name;
    return 0;
}

static void check_empty(int fd)
{
    char byte;
    assert(read(fd, &byte, 1) == -1 && errno == EAGAIN);
}

static void check_reset(const struct input_event *p, uint32_t epoch)
{
    assert(p[0].type == EV_SYN && p[0].code == SYN_DROPPED && (uint32_t)p[0].value == epoch);
    assert(p[1].type == EV_SYN && p[1].code == SYN_REPORT);
}

static void check_window(int i)
{
    struct native_window *w = &native[i];
    int p[2];
    assert(!pipe2(p, O_NONBLOCK | O_CLOEXEC));
    w->tx = p[1];
    w->surface = mmap(NULL, native_window_bytes(i), PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(w->surface != MAP_FAILED && linux_pixels(i) == w->surface->pixels);
    const struct input_event press = {.type = EV_KEY, .code = KEY_LEFTSHIFT, .value = 1};
    struct input_event events[4];
    native_key(i, &press);
    linux_input(i, EV_KEY, BTN_LEFT, 1, 30, 40);
    assert(!w->count);
    check_empty(p[0]); /* no input before the first frame */

    w->sequence = 2;
    native_key(i, &press);
    assert(w->count == 1);
    native_focus_lost();
    assert(!w->count && w->surface->input_epoch == 1 && !w->withdrawn);
    assert(read(p[0], events, sizeof events) == (ssize_t)(2 * sizeof *events));
    check_reset(events, 1);
    check_empty(p[0]);

    linux_input(i, EV_KEY, BTN_LEFT, 1, 30, 40);
    assert(read(p[0], events, sizeof events) == (ssize_t)sizeof events);
    assert(events[0].code == ABS_X && events[0].value == 30);
    assert(events[1].code == ABS_Y && events[1].value == 40);
    assert(events[2].code == SYN_REPORT && events[3].code == BTN_LEFT);

    /* Fill the pipe to prevent even a two-record reset from being sent. */
    char block[4096] = {0};
    int capacity = fcntl(p[1], F_GETPIPE_SZ);
    assert(capacity > 0 && capacity % sizeof block == 0);
    for (int filled = 0; filled < capacity; filled += sizeof block)
        assert(write(p[1], block, sizeof block) == (ssize_t)sizeof block);
    native_focus_lost();
    assert(w->surface->input_epoch == 2 && w->count == 2);
    for (int j = 0; j < 100; ++j) native_key(i, &press);
    check_reset(w->pending, 2); /* overflow recovery retains the generation */
    native_focus_lost();
    assert(w->surface->input_epoch == 3 && w->count == 2);
    check_reset(w->pending, 3);

    native_request_close(i);
    native_focus_lost();
    native_key(i, &press);
    linux_input(i, EV_KEY, BTN_LEFT, 1, 30, 40);
    assert(w->x_closing && w->count == 3);
    for (int drained = 0; drained < capacity; drained += sizeof block)
        assert(read(p[0], block, sizeof block) == (ssize_t)sizeof block);
    native_flush(w);
    assert(read(p[0], events, sizeof events) == (ssize_t)(3 * sizeof *events));
    check_reset(events, 3);
    assert(events[2].type == EV_SYN && events[2].code == SYN_CONFIG);
    check_empty(p[0]);
    linux_close(i);
    close(p[0]);
}

int main(void)
{
    /* The host test bypasses process creation, app discovery and waitpid. */
    (void)linux_open;
    (void)linux_status;
    (void)linux_installed;
    (void)linux_find;
    (void)linux_tick;
    static struct desktop_surface other = {.withdrawn = 1};
    native[NATIVE_SVGA].surface = &other;
    check_window(NATIVE_X);
    check_window(NATIVE_STEAM);
    check_window(NATIVE_SHIFT);
    check_window(NATIVE_SHIFT_RT);
    check_window(NATIVE_BEACON);
    check_window(NATIVE_PLAY);
    assert(!play_image_ready(-1));
    int image = memfd_create("unsealed", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    assert(image >= 0 && !ftruncate(image, 4096) && !play_image_ready(image));
    char path[64];
    snprintf(path, sizeof path, "/proc/self/fd/%d", image);
    int reader = open(path, O_RDONLY | O_CLOEXEC);
    assert(reader >= 0 && !play_image_ready(reader));
    close(reader);
    close(image);
    assert(other.withdrawn == 1 && !native[NATIVE_SVGA].count);
    puts("X11 input generation, overload and close OK");
    return 0;
}
