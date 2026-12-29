/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_GAME_WINDOW_H
#define USHERB_GAME_WINDOW_H

#include <fcntl.h>
#include <limits.h>
#include <linux/magic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <unistd.h>
#include "../desktop.h"

/* Only these installed launchers may consume game requests. Never turn
 * a menu selection or the content of a profile into a shell command. */
#define BEACON_APP "beacon-lights"
#define BEACON_LAUNCHER "/usr/bin/winegditest"
#define PLAY_APP "steam-play"
#define PLAY_LAUNCHER "/usr/lib/usherb/steam-pe64/proton"
#define PLAY_TICKET_ENV "USHERB_PLAY_TICKET"
enum { US_WINDOW_BUSY = 206, US_PLAY_UNAVAILABLE = 207 };

/* The low word identifies the application. The high word identifies
 * this particular offer, including for the offline sample (AppID 0).
 * A stale selection must never silently claim a replacement offer. */
static inline int play_valid_ticket(long ticket)
{
    return ticket > (long)UINT32_MAX && (uint32_t)ticket != UINT32_MAX;
}

static inline int play_export_ticket(long ticket)
{
    char text[24];
    if (!play_valid_ticket(ticket)) return -1;
    int n = snprintf(text, sizeof text, "%ld", ticket);
    if (n <= 0 || (size_t)n >= sizeof text) return -1;
    return setenv(PLAY_TICKET_ENV, text, 1);
}

static inline long play_read_ticket(void)
{
    const char *s = getenv(PLAY_TICKET_ENV);
    if (!s || *s == '0') return 0;
    long value = 0;
    for (; *s; ++s) {
        unsigned digit = (unsigned)(*s - '0');
        if (digit > 9 || value > (LONG_MAX - digit) / 10) return 0;
        value = value * 10 + digit;
    }
    return play_valid_ticket(value) ? value : 0;
}

static inline int game_launcher_installed(const char *path)
{
    struct stat st;
    struct statfs fs;
    return !lstat(path, &st) && S_ISREG(st.st_mode) &&
           !statfs(path, &fs) && fs.f_type == 0x55534850 /* Desktop packages */ &&
           (fs.f_flags & ST_RDONLY) && !access(path, X_OK);
}

/* The window client has no console protocol. Keep both standard output
 * descriptors writable across exec without publishing the game's text
 * to the login console or the serial log. Only the child calls this. */
static inline int play_private_output(void)
{
    int fd = open("/dev/null", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    int ok = fd > STDERR_FILENO && !fstat(fd, &st) &&
             S_ISCHR(st.st_mode) && st.st_rdev == makedev(1, 3) &&
             dup2(fd, STDOUT_FILENO) == STDOUT_FILENO &&
             dup2(fd, STDERR_FILENO) == STDERR_FILENO;
    return close(fd) || !ok ? -1 : 0;
}

/* Kernel handoff ABI. The content is opaque to X11. The launcher gets
 * a read-only, immutable data descriptor, never a path back to Steam. */
static inline int play_image_ready(int fd)
{
    struct stat st;
    struct statfs fs;
    int flags = fcntl(fd, F_GETFL), seals = fcntl(fd, F_GET_SEALS);
    int required = F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | 0x20; /* EXEC */
    return flags >= 0 && (flags & (O_ACCMODE | O_PATH)) == O_RDONLY &&
           fcntl(fd, F_GETFD) == FD_CLOEXEC && seals >= 0 && (seals & required) == required &&
           !fstatfs(fd, &fs) && fs.f_type == TMPFS_MAGIC && (fs.f_flags & ST_NOEXEC) &&
           !fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_nlink &&
           st.st_size >= 256 && st.st_size <= USHERB_PLAY_MAX;
}
#endif
