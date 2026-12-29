/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_X_AUTHORITY_H
#define USHERB_X_AUTHORITY_H

#include <fcntl.h>
#include <linux/magic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <unistd.h>
#include "../desktop.h"

/* Only the generated pathname crosses the exec boundary. The cookie
 * lives in one RAM object per X server. The kernel grants readers by
 * process lineage, since mode 0600 cannot isolate clients of one UID. */
#define X_AUTH_PREFIX DESKTOP_RUN "/.Xauthority-"
#define X_AUTH_HEX "0123456789abcdef"
#define X_AUTH_KEY "XAUTHORITY="
#define X_AUTH_CREATE (O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW)
enum {
    X_AUTH_NONCE = 16,
    X_AUTH_PATH_SIZE = sizeof X_AUTH_PREFIX + 2 * X_AUTH_NONCE,
    X_AUTH_ENV_SIZE = sizeof X_AUTH_KEY - 1 + X_AUTH_PATH_SIZE
};

/* Check the open object before generating any cookie. A kernel without
 * the RAM namespace must never receive the record in a Home file. */
static inline int x_authority_file(int fd, int published)
{
    struct stat st;
    struct statfs fs;
    int seals = fcntl(fd, F_GET_SEALS);
    int required = F_SEAL_SEAL | 0x20; /* F_SEAL_EXEC on newer libc */
    if (published) required |= F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
    return seals >= 0 && (seals & required) == required &&
           !fstatfs(fd, &fs) && fs.f_type == TMPFS_MAGIC && (fs.f_flags & ST_NOEXEC) &&
           !fstat(fd, &st) && S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0600 &&
           st.st_uid == DESKTOP_UID && st.st_nlink == 1 &&
           (published ? st.st_size > 0 : !st.st_size);
}

/* The Steam wrapper rebuilds envp instead of passing through launcher
 * settings. Reject inherited paths outside the private runtime directory. */
static inline int x_authority_environment(char env[X_AUTH_ENV_SIZE])
{
    const char *path = getenv("XAUTHORITY");
    if (!path || strncmp(path, X_AUTH_PREFIX, sizeof X_AUTH_PREFIX - 1) ||
        strlen(path) != X_AUTH_PATH_SIZE - 1 ||
        strspn(path + sizeof X_AUTH_PREFIX - 1, X_AUTH_HEX) != 2 * X_AUTH_NONCE) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    int valid = x_authority_file(fd, 1);
    if (close(fd) || !valid) return -1;
    memcpy(env, X_AUTH_KEY, sizeof X_AUTH_KEY - 1);
    memcpy(env + sizeof X_AUTH_KEY - 1, path, X_AUTH_PATH_SIZE);
    return 0;
}
#endif
