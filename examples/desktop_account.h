/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_DESKTOP_ACCOUNT_H
#define USHERB_DESKTOP_ACCOUNT_H
#include <errno.h>
#include <pwd.h>
#include <string.h>
#include <unistd.h>
#include "../desktop.h"

/* Do not trust USER or LOGNAME from the launching shell. desktopuser,
 * X11, D-Bus and Steam must agree with the installed UID 1000 account. */
struct desktop_account {
    char user[sizeof "USER=" + 24], logname[sizeof "LOGNAME=" + 24];
};

static inline int desktop_account_read(struct desktop_account *out)
{
    char buffer[1024];
    struct passwd entry, *result = NULL;
    int error = getpwuid_r(DESKTOP_UID, &entry, buffer, sizeof buffer, &result);
    if (error || !result || entry.pw_uid != DESKTOP_UID || entry.pw_gid != DESKTOP_UID ||
        !entry.pw_dir || strcmp(entry.pw_dir, syscall(USHERB_IS_STEAM) == 1 ? STEAM_HOME :
                                syscall(USHERB_IS_GAME) == 1 ? GAME_HOME : DESKTOP_HOME) || !entry.pw_name ||
        entry.pw_name[0] < 'a' || entry.pw_name[0] > 'z' || strlen(entry.pw_name) > 24 ||
        entry.pw_name[strspn(entry.pw_name, "abcdefghijklmnopqrstuvwxyz0123456789_-")] ||
        !strcmp(entry.pw_name, "root") || !strcmp(entry.pw_name, "nobody")) {
        errno = error ? error : EINVAL;
        return -1;
    }
    strcpy(out->user, "USER=");
    strcat(out->user, entry.pw_name);
    strcpy(out->logname, "LOGNAME=");
    strcat(out->logname, entry.pw_name);
    return 0;
}

/* Return 1 to re-exec through desktopuser. Console users have UID 1000
 * but still own input devices. Only the kernel's irreversible handoff
 * may drop those rights and replace inherited descriptors. */
static inline int desktop_prepare_launch(void)
{
    if (!getuid()) return 1;
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID) {
        errno = EPERM;
        return -1;
    }
    if (!syscall(USHERB_PRIVATE_TMP)) return 0;
    return errno == EPERM ? 1 : -1;
}
#endif
