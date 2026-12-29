/* SPDX-License-Identifier: GPL-2.0-only */
/* Host-side YDE producer checks. No desktop, X client or account needed. */
#define _GNU_SOURCE
#ifndef NATIVE_DESKTOP
#define NATIVE_DESKTOP
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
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

static void check_retirement(int code)
{
    /* A second mapping observes the final state after linux_close.
     * A child blocked on its pipe models a live, hidden compositor. */
    const int i = NATIVE_X;
    struct native_window *w = &native[i];
    int image = memfd_create("retire", MFD_CLOEXEC);
    size_t bytes = native_window_bytes(i);
    assert(image >= 0 && !ftruncate(image, (off_t)bytes));
    unsigned char *view = mmap(NULL, bytes, PROT_READ, MAP_SHARED, image, 0);
    w->surface = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, image, 0);
    assert(view != MAP_FAILED && w->surface != MAP_FAILED);
    close(image);
    memset(w->surface, 0x5a, bytes);
    int p[2];
    assert(!pipe2(p, O_CLOEXEC));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(p[1]);
        if (code >= 0) _exit(code);
        char c;
        _exit(read(p[0], &c, 1) == 0 ? 0 : 1);
    }
    close(p[0]);
    w->tx = p[1];
    w->pid = pid;
    if (code >= 0) {
        siginfo_t info;
        assert(!waitid(P_PID, pid, &info, WEXITED | WNOWAIT));
        assert(linux_tick(i) == (code ? -1 : 2) && w->reaped);
    } else {
        assert(waitpid(pid, NULL, WNOHANG) == 0 && !w->reaped);
    }
    memset(w->pending, 0x35, sizeof w->pending);
    w->count = 1;
    assert(view[0] == 0x5a && view[bytes-1] == 0x5a);
    linux_close(i);
    assert(!linux_pixels(i) && !w->count);
    for (size_t j = 0; j < sizeof w->pending; ++j)
        assert(((unsigned char *)w->pending)[j] == 0);
    for (size_t j = 0; j < bytes; ++j) assert(view[j] == (code < 0 ? 0x5a : 0));
    assert(!munmap(view, bytes));
    if (code < 0) {
        int status;
        assert(waitpid(pid, &status, 0) == pid && status == 0);
    }
}

static void check_repeat(void)
{
    enum { CLIENT = 6, MENU = 41 };
    assert(!native_key_current(KEY_A, 2, CLIENT));
    assert(native_key_current(KEY_A, 1, CLIENT));
    assert(native_key_current(KEY_A, 2, CLIENT));
    native_focus_lost();
    assert(!native_key_current(KEY_A, 2, MENU));
    assert(!native_key_current(KEY_A, 2, CLIENT));
    assert(native_key_current(KEY_A, 0, MENU));
    assert(native_key_current(KEY_A, 1, MENU));
    assert(native_key_current(KEY_A, 2, MENU));
    assert(!native_key_current(KEY_A, 2, CLIENT));
    assert(native_key_current(KEY_A, 0, CLIENT));
    assert(!native_key_current(KEY_A, 2, MENU));
}

static void check_play_output(void)
{
    /* A synthetic console receives no bytes. Both redirected descriptors
     * remain usable after exec and the sealed image slot is unchanged. */
    int console[2];
    assert(!pipe2(console, O_CLOEXEC));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(console[0]);
        if (dup2(console[1], STDOUT_FILENO) != STDOUT_FILENO ||
            dup2(console[1], STDERR_FILENO) != STDERR_FILENO || close(console[1])) _exit(1);
        int image = memfd_create("play-test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (image < 0 || write(image, "X", 1) != 1 ||
            fcntl(image, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL))
            _exit(2);
        if (image != USHERB_PLAY_PAYLOAD &&
            (dup3(image, USHERB_PLAY_PAYLOAD, O_CLOEXEC) < 0 || close(image))) _exit(3);
        if (play_private_output()) _exit(4);
        if (fcntl(USHERB_PLAY_PAYLOAD, F_GETFD) != FD_CLOEXEC ||
            fcntl(USHERB_PLAY_PAYLOAD, F_SETFD, 0)) _exit(5);
        execl("/proc/self/exe", "x-focus-test", "--play-output-test", (char *)NULL);
        _exit(6);
    }
    close(console[1]);
    int status;
    char byte;
    assert(waitpid(pid, &status, 0) == pid && status == 0);
    assert(read(console[0], &byte, 1) == 0);
    close(console[0]);
}

static void check_ticket(void)
{
    long sample = 1L << 32;
    assert(!play_export_ticket(sample) && play_read_ticket() == sample);
    assert(!play_export_ticket(sample + 42) && play_read_ticket() == sample + 42);
    assert(!play_export_ticket(LONG_MAX-1) && play_read_ticket() == LONG_MAX-1);
    assert(play_export_ticket(-1) && play_export_ticket(42) && play_export_ticket(LONG_MAX));
    static const char *const invalid[] = {
        "", "0", "42", "4294967295", "04294967296", "+4294967296",
        "-4294967296", "4294967296x", "9223372036854775807", "9223372036854775808"
    };
    for (size_t j = 0; j < sizeof invalid / sizeof *invalid; ++j)
        assert(!setenv(PLAY_TICKET_ENV, invalid[j], 1) && !play_read_ticket());
    assert(!unsetenv(PLAY_TICKET_ENV) && !play_read_ticket());
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--play-output-test")) {
        for (int fd = STDOUT_FILENO; fd <= STDERR_FILENO; ++fd) {
            struct stat st;
            if (fcntl(fd, F_GETFD) || fstat(fd, &st) || !S_ISCHR(st.st_mode) ||
                st.st_rdev != makedev(1, 3) || write(fd, "test", 4) != 4) return 7;
        }
        char byte;
        return pread(USHERB_PLAY_PAYLOAD, &byte, 1, 0) == 1 && byte == 'X' ? 0 : 8;
    }
    /* No application discovery or graphical client is needed. */
    (void)linux_open;
    (void)linux_status;
    (void)linux_installed;
    (void)linux_find;
    check_repeat();
    check_ticket();
    check_play_output();
    check_retirement(-1);
    check_retirement(0);
    check_retirement(7);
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
