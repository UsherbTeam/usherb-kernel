/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_GAME_WINDOW_H
#define USHERB_GAME_WINDOW_H

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <unistd.h>

/* Fixed catalog entry and executable. No PE path, command line or Wine
 * prefix comes from the menu, environment or a writable profile. */
#define BEACON_APP "beacon-lights"
#define BEACON_LAUNCHER "/usr/bin/winegditest"
enum { US_WINDOW_BUSY = 206 };

static inline int beacon_available(void)
{
    struct stat st;
    struct statfs fs;
    return !lstat(BEACON_LAUNCHER, &st) && S_ISREG(st.st_mode) &&
           !statfs(BEACON_LAUNCHER, &fs) && fs.f_type == 0x55534850 /* Desktop packages */ &&
           (fs.f_flags & ST_RDONLY) && !access(BEACON_LAUNCHER, X_OK);
}
#endif
