/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_STEAM_INSTALL_H
#define USHERB_STEAM_INSTALL_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { STEAM_STAGE_BYTES = 512 };

/* Use a fresh file next to the destination on every attempt. A previous
 * interrupted boot can leave a partial image behind. Never open, truncate
 * or remove that file, even if it has the old fixed staging name. */
static int steam_stage_open(const char *target, char temp[STEAM_STAGE_BYTES])
{
    static const char pattern[] = ".new-bootstrap-XXXXXX";
    const char *leaf = strrchr(target, '/');
    if (!leaf || !leaf[1]) { errno = EINVAL; return -1; }
    size_t dir = (size_t)(leaf + 1 - target);
    if (dir > STEAM_STAGE_BYTES - sizeof pattern) { errno = ENAMETOOLONG; return -1; }
    memcpy(temp, target, dir);
    memcpy(temp + dir, pattern, sizeof pattern);
    /* mkostemp creates with O_EXCL and mode 0600. */
    return mkostemp(temp, O_CLOEXEC | O_NOFOLLOW);
}

/* Caller supplies verified bytes and a fixed destination in the private
 * profile. Give execute permission only to the complete image. */
static int steam_install_bootstrap(const char *target, const unsigned char *data, size_t size)
{
    if (!data || !size) { errno = EINVAL; return -1; }
    char temp[STEAM_STAGE_BYTES];
    int fd = steam_stage_open(target, temp);
    if (fd < 0) return -1;
    int error = 0;
    for (size_t pos = 0; pos < size;) {
        ssize_t n = write(fd, data + pos, size - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = n ? errno : EIO; break; }
        pos += (size_t)n;
    }
    if (!error && (fchmod(fd, 0700) || fsync(fd))) error = errno;
    if (close(fd) && !error) error = errno;
    if (!error && !renameat2(AT_FDCWD, temp, AT_FDCWD, target, RENAME_NOREPLACE)) return 0;
    if (!error) error = errno;
    unlink(temp);
    errno = error;
    return -1;
}

#endif
