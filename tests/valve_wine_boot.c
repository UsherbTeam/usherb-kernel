/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional diagnostic only. This static front end accepts no filenames.
 * Start Python only after losing access to the Steam and desktop profiles. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../desktop.h"

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "--preloader") && strcmp(argv[1], "--prefix") &&
                      strcmp(argv[1], "--helper"))) {
        fputs("usage: wineboottest --preloader | --prefix | --helper\n", stderr);
        return 2;
    }
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID ||
        syscall(USHERB_IS_STEAM) != 1 || syscall(USHERB_PRIVATE_TMP) ||
        syscall(USHERB_ENTER_GAME) || syscall(USHERB_IS_GAME) != 1 ||
        syscall(USHERB_IS_STEAM) != 0 || syscall(USHERB_PRIVATE_TMP)) return 1;
    struct stat st;
    if (!stat(STEAM_HOME, &st) || errno != EACCES ||
        !stat(DESKTOP_HOME, &st) || errno != EACCES) return 1;
    umask(0077);
    if (chdir(GAME_TMP) || prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)) return 1;
    char *const env[] = {
        "HOME=" GAME_HOME, "TMPDIR=" GAME_TMP, "PATH=/usr/bin:/bin",
        "LC_ALL=en_US.UTF-8", "HOST_LC_ALL=en_US.UTF-8", NULL
    };
    char *const args[] = {
        "/usr/bin/python3.12", "-I", "-B", "-S",
        "/usr/lib/usherb/wineboot/test.py", argv[1], NULL
    };
    execve(args[0], args, env);
    perror("wineboottest");
    return 1;
}
