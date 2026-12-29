/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional per-application Linux surfaces for YDE. The desktop remains in
 * the guest and owns input focus, z-order, composition and the cursor. */
#ifndef USHERB_LINUXAPPS_H
#define USHERB_LINUXAPPS_H
#ifdef NATIVE_DESKTOP
#include "steam_status.h"
#include "game_window.h"
/* Keep the original application slots. The F3 catalog appends the SVGA
 * windows after X11, while the original plot still launches through wlrun. */
enum { NATIVE_STEAM = 4, NATIVE_X = 5, NATIVE_PLOT = 6, NATIVE_SVGA = 7, NATIVE_GAME = 8,
       NATIVE_SHIFT = 9, NATIVE_SHIFT_RT = 10, NATIVE_BEACON = 11,
       NATIVE_PLAY = 12, LINUX_BUILTINS = NATIVE_PLAY + 1,
       LINUX_APPS = 32, LINUX_NAME = 24 };
/* Snapshot once per catalog refresh. Never replace the selection on Enter. */
static long play_preview;
static int qt_available(const char *name);
static char linux_names[LINUX_APPS][LINUX_NAME + 1] = {
    "dolphin", "kate", "konsole", "firefox", "steam", "xclock", "qtplot", "svga-window", "svga-game",
    "shift-lane", "shift-lane-rt", BEACON_APP, PLAY_APP
};
#else
enum { LINUX_BUILTINS = 9, LINUX_APPS = LINUX_BUILTINS + 23, LINUX_NAME = 20 };
#include "../online.h"
#include <zlib.h>
enum { APP_WIDTH = 704, APP_HEIGHT = 456, APP_BYTES = APP_WIDTH*APP_HEIGHT*4 };
static char linux_names[LINUX_APPS][LINUX_NAME + 1] = {
    "dolphin", "kate", "konsole", "firefox", "qt6widgets",
    "mousepad", "galculator", "xterm", "geany"
};
struct linux_surface {
    uint32_t *pixels;
    const char *status;
    unsigned long next;
    unsigned short events[48][3];
    int count, running, valid;
};
static struct linux_surface lx[LINUX_APPS];
static unsigned char *lx_reply;

/* Markers only identify packages. No commands or options come from a file. */
#define LX_SUFFIX ".lxapp"
static int linux_marker_name(const char *file, char *name)
{
    size_t n = strlen(file);
    if (n <= sizeof LX_SUFFIX - 1) return 0;
    n -= sizeof LX_SUFFIX - 1;
    if (n > LINUX_NAME || strcmp(file+n, LX_SUFFIX)) return 0;
    for (size_t j = 0; j < n; ++j) {
        char c = file[j];
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) continue;
        if (!j || !strchr("+._-", c)) return 0;
    }
    memcpy(name, file, n);
    name[n] = 0;
    return 1;
}
#endif

static int linux_find(const char *name)
{
    for (int i = 0; i < LINUX_APPS; ++i)
        if (linux_names[i][0] && !strcmp(linux_names[i], name)) return i;
    return -1;
}

static int linux_installed(int i)
{
#ifdef NATIVE_DESKTOP
    if (i < 0 || i >= LINUX_APPS) return 0;
    if (i >= LINUX_BUILTINS) return qt_available(linux_names[i]);
    if (i == NATIVE_BEACON) return game_launcher_installed(BEACON_LAUNCHER);
    if (i == NATIVE_PLAY)
        return play_valid_ticket(play_preview) && game_launcher_installed(PLAY_LAUNCHER);
    if (i == NATIVE_SHIFT_RT) {
        /* Only the entry point is in Home. The game itself must always
           come from the read-only Desktop disk. */
        return syscall(USHERB_STEAMRT_INSTALLED) == 1 && !access("/usr/bin/shift-lane", X_OK);
    }
    char binary[80];
    snprintf(binary, sizeof binary, "/usr/bin/%.*s", LINUX_NAME, linux_names[i]);
    return access(binary, X_OK) == 0;
#else
    if (!linux_names[i][0]) return 0;
    char path[80], data[9];
    snprintf(path, sizeof path, "/usr/bin/%.*s" LX_SUFFIX, LINUX_NAME, linux_names[i]);
    struct stat st;
    if (lstat(path, &st) || !S_ISREG(st.st_mode) || st.st_size != 8) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int good = read(fd, data, sizeof data) == 8 && !memcmp(data, "linux-1\n", 8);
    close(fd);
    return good;
#endif
}

#ifdef NATIVE_DESKTOP
#include "native_windows.h"
#else
static int lx_send(int i, const char *action, int count)
{
    char path[96];
    int off = snprintf(path, sizeof path, "/gui/%.*s/%s/", LINUX_NAME, linux_names[i], action);
    if (off < 0 || count < 0 || count > 5 || off + count * 12 >= (int)sizeof path) return -1;
    for (int j = 0; j < count; ++j) {
        const unsigned short *ev = lx[i].events[j];
        off += snprintf(path + off, sizeof path - off, "%04x%04x%04x", ev[0], ev[1], ev[2]);
    }
    if (!lx_reply) lx_reply = malloc(GUI_CAPACITY);
    if (!lx_reply) return -1;
    return syscall(SYS_ONLINE, GUI_REQUEST, path, lx_reply);
}

static const char *linux_status(int i) { return lx[i].status; }
static const uint32_t *linux_pixels(int i) { return lx[i].valid ? lx[i].pixels : NULL; }

static void linux_close(int i)
{
    if (lx[i].running) lx_send(i, "close", 0);
    free(lx[i].pixels);
    lx[i] = (struct linux_surface){0};
}

static int linux_open(int i)
{
    struct linux_surface *w = &lx[i];
    if (w->running) return 0;
    linux_close(i);
    if (!linux_installed(i)) {
        w->status = "Install this package first with pacman -S";
        return -1;
    }
    if (lx_send(i, "open", 0) != 1 || lx_reply[0] != 'P') {
        w->status = "Cannot open app. Check --linux-apps and the 5-window limit.";
        return -1;
    }
    w->running = 1;
    w->pixels = malloc(APP_BYTES);
    if (!w->pixels) {
        linux_close(i);
        w->status = "Not enough memory";
        return -1;
    }
    w->status = "Starting Linux application...";
    return 0;
}

static void linux_input(int i, int type, int code, int value, int x, int y)
{
    struct linux_surface *w = &lx[i];
    if (!w->running) return;
    unsigned op;
    if (type == EV_REL && code == REL_X) {
        op = 0x3000;
        if (w->count && w->events[w->count-1][0] == op) --w->count;
    } else if (type == EV_REL && code == REL_WHEEL && value)
        op = 0x6000 | (value > 0 ? 4 : 5);
    else if (type == EV_KEY && (code == BTN_LEFT || code == BTN_RIGHT || code == BTN_MIDDLE))
        op = (value ? 0x4000 : 0x5000) | (code == BTN_LEFT ? 1 : code == BTN_RIGHT ? 3 : 2);
    else if (type == EV_KEY && code > 0 && code <= 247)
        op = (value ? 0x1000 : 0x2000) | code;
    else return;
    if (w->count >= 48) return;
    unsigned short *ev = w->events[w->count++];
    ev[0] = op;
    ev[1] = x < 0 ? 0 : x >= APP_WIDTH ? APP_WIDTH-1 : x;
    ev[2] = y < 0 ? 0 : y >= APP_HEIGHT ? APP_HEIGHT-1 : y;
}

static int linux_tick(int i)
{
    struct linux_surface *w = &lx[i];
    struct timespec tv = {0};
    if (!w->running) return 0;
    clock_gettime(CLOCK_MONOTONIC, &tv);
    unsigned long now = tv.tv_sec * 1000UL + tv.tv_nsec / 1000000;
    if (!w->count && now && now < w->next) return 0;
    w->next = now + (w->valid ? 65 : 160);
    int queued = w->count > 5 ? 5 : w->count;
    int n = lx_send(i, "frame", queued);
    w->count -= queued;
    memmove(w->events, w->events + queued, w->count * sizeof w->events[0]);
    if (n == 1 && (lx_reply[0] == '=' || lx_reply[0] == 'P')) return 0;
    if (n > 1 && lx_reply[0] == 'F') {
        uLongf bytes = APP_BYTES;
        if (uncompress((unsigned char *)w->pixels, &bytes, lx_reply + 1, n-1) == Z_OK &&
            bytes == APP_BYTES) {
            w->status = NULL;
            w->valid = 1;
            return 1;
        }
    }
    w->status = n < 0 ? "Disconnected. Check the Linux applications service." :
                        "Application exited or is unavailable. Check the host log.";
    w->valid = 0;
    w->running = 0;
    return -1;
}
#endif
#endif
