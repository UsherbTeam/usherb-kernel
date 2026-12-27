/* SPDX-License-Identifier: GPL-2.0-only */
/* Usherb shell on /dev/fb0 and evdev. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "ushell_ui.h"

enum { BYTES = W * H * 4 };
static struct ui u;
static uint32_t *front;
static int keyboard = -1, mouse = -1;
static int dropped[2];

static void release(void)
{
    if (keyboard >= 0) close(keyboard);
    if (mouse >= 0) close(mouse);
    if (front) munmap(front, BYTES);
    keyboard = mouse = -1;
    front = NULL;
}

static int acquire(void)
{
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) return -1;
    struct fb_fix_screeninfo f;
    struct fb_var_screeninfo v;
    void *p = MAP_FAILED;
    if (!ioctl(fd, FBIOGET_FSCREENINFO, &f) && !ioctl(fd, FBIOGET_VSCREENINFO, &v) &&
        v.xres == W && v.yres == H && v.bits_per_pixel == 32 && f.line_length == W * 4)
        p = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return -1;
    front = p;
    dropped[0] = dropped[1] = 0;
    keyboard = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    mouse = open("/dev/input/event1", O_RDONLY | O_NONBLOCK);
    return keyboard < 0 || mouse < 0 ? -1 : 0;
}

static void show(void)
{
    ui_draw(&u);
    for (int y = 0; y < H; ++y)
        if (memcmp(front + y * W, u.pix + y * W, W * 4))
            memcpy(front + y * W, u.pix + y * W, W * 4);
}

/* Give the screen and input to another program, then take them back. */
static int launch(char *const argv[])
{
    release();
    pid_t pid = fork();
    if (!pid) {
        execv(argv[0], argv);
        perror(argv[0]);
        _exit(127);
    }
    if (pid > 0) {
        int status;
        pid_t rc;
        do rc = waitpid(pid, &status, 0); while (rc < 0 && errno == EINTR);
        if (rc < 0) perror("ushell: waitpid");
        else if (!WIFEXITED(status) || WEXITSTATUS(status))
            fprintf(stderr, "ushell: %s exited unexpectedly (status %d)\n", argv[1], status);
    } else perror("ushell: fork");
    u.drag = -1;
    u.shift = 0;
    ui_key(&u, KEY_LEFTSHIFT, 0);
    ui_key(&u, KEY_RIGHTSHIFT, 0);
    return acquire();
}

static int drain(int fd)
{
    int *lost = &dropped[fd == mouse];
    struct input_event e[32];
    ssize_t n;
    while ((n = read(fd, e, sizeof e)) > 0)
        for (int i = 0; i < (int)(n / sizeof e[0]); ++i) {
            int action = ACT_NONE;
            if (e[i].type == EV_SYN && e[i].code == SYN_DROPPED) {
                *lost = 1;
                if (fd == mouse) u.drag = -1;
                else {
                    ui_key(&u, KEY_LEFTSHIFT, 0);
                    ui_key(&u, KEY_RIGHTSHIFT, 0);
                }
            } else if (*lost) {
                *lost = !(e[i].type == EV_SYN && e[i].code == SYN_REPORT);
            } else if (e[i].type == EV_REL) {
                if (e[i].code == REL_X) ui_move(&u, e[i].value, 0);
                if (e[i].code == REL_Y) ui_move(&u, 0, e[i].value);
            } else if (e[i].type == EV_KEY) {
                action = ui_key(&u, e[i].code, e[i].value);
            }
            if (action != ACT_NONE) return action;
        }
    return ACT_NONE;
}

static void tick(void)
{
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    if (t) strftime(u.clock, sizeof u.clock, "%H:%M", t);
}

int main(void)
{
    static char *const windows[] = { "/usr/bin/wlrun", "xdgtest", NULL };
    static char *const plot[] = { "/usr/bin/wlrun", "qtplot", "3", NULL };
    ui_init(&u);
    struct utsname os = {0};
    uname(&os);
    snprintf(u.about[0], 64, "Usherb");
    snprintf(u.about[1], 64, "Kernel %.40s", os.release);
    snprintf(u.about[2], 64, "Arch %.40s", os.machine);
    snprintf(u.about[3], 64, "Screen 800x600, software rendering");
    if (acquire()) {
        release();
        fputs("ushell: Framebuffer or input unavailable\n", stderr);
        return 1;
    }
    tick();
    show();
    puts("ushell ready. Enter in the serial console returns.");
    fflush(stdout);
    int running = 1, result = 0;
    while (running) {
        struct pollfd p[3] = {
            { keyboard, POLLIN, 0 }, { mouse, POLLIN, 0 }, { STDIN_FILENO, POLLIN, 0 }
        };
        if (poll(p, 3, 1000) < 0) {
            if (errno == EINTR) continue;
            result = 1;
            break;
        }
        if (p[2].revents) {
            char c;
            if (read(STDIN_FILENO, &c, 1) <= 0 || c == '\r' || c == '\n') break;
        }
        for (int i = 0; i < 2 && running; ++i) {
            if (!p[i].revents) continue;
            int action = drain(p[i].fd);
            if (action == ACT_NONE) continue;
            if (action == ACT_EXIT) running = 0;
            else if (launch(action == ACT_WINDOWS ? windows : plot)) running = 0, result = 1;
            break;                      /* descriptors changed */
        }
        if (running) { tick(); show(); }
    }
    release();
    return result;
}
