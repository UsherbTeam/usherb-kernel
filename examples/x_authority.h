/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_X_AUTHORITY_H
#define USHERB_X_AUTHORITY_H

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "../desktop.h"

/* Only the generated pathname crosses the exec boundary. The cookie
 * lives in one file per X server, never in argv, the environment or HOME.
 * Mode 0600 alone does not isolate other processes of the same UID. */
#define X_AUTH_PREFIX DESKTOP_RUN "/.Xauthority-"
#define X_AUTH_HEX "0123456789abcdef"
#define X_AUTH_KEY "XAUTHORITY="
enum {
    X_AUTH_NONCE = 16,
    X_AUTH_PATH_SIZE = sizeof X_AUTH_PREFIX + 2 * X_AUTH_NONCE,
    X_AUTH_ENV_SIZE = sizeof X_AUTH_KEY - 1 + X_AUTH_PATH_SIZE
};

static inline int x_authority_private(const struct stat *st)
{
    return S_ISREG(st->st_mode) && (st->st_mode & 07777) == 0600 &&
           st->st_uid == DESKTOP_UID && st->st_nlink == 1;
}

/* The Steam wrapper rebuilds envp instead of passing through launcher
 * settings. Reject inherited paths outside the private runtime directory. */
static inline int x_authority_environment(char env[X_AUTH_ENV_SIZE])
{
    const char *path = getenv("XAUTHORITY");
    struct stat st;
    if (!path || strncmp(path, X_AUTH_PREFIX, sizeof X_AUTH_PREFIX - 1) ||
        strlen(path) != X_AUTH_PATH_SIZE - 1 ||
        strspn(path + sizeof X_AUTH_PREFIX - 1, X_AUTH_HEX) != 2 * X_AUTH_NONCE ||
        lstat(path, &st) || !x_authority_private(&st) || st.st_size <= 0) return -1;
    memcpy(env, X_AUTH_KEY, sizeof X_AUTH_KEY - 1);
    memcpy(env + sizeof X_AUTH_KEY - 1, path, X_AUTH_PATH_SIZE);
    return 0;
}
#endif
