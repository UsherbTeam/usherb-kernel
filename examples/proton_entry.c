/* SPDX-License-Identifier: GPL-2.0-only */
/* Steam's custom tool runs in the same unprivileged guest profile as
 * its client. Do not mix the client's runtime linker or Wine session
 * with the system Python, Proton and Wine binaries. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../desktop.h"
#include "play_tool.h"
#include "session_filter.h"

int main(int argc, char **argv)
{
    if (argc && argv[0] && (!strcmp(argv[0], PLAY_BINARY) || !strcmp(argv[0], "steam-game")))
        return seat_command(argc, argv);
    int window = argc == 3 && !strcmp(argv[1], "--play-window");
    char auth[X_AUTH_ENV_SIZE];
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID ||
        (window ? !play_window(argv[2], auth) :
         (syscall(USHERB_IS_STEAM) != 1 || syscall(USHERB_PRIVATE_TMP)))) {
        fputs("Usherb PE64 requires the private Steam desktop session.\n", stderr);
        return 126;
    }
    /* The first pass resolves a specific approved PE in the library.
       The second runs a fresh interpreter after the irrevocable game
       handoff. Do not retain client-side file descriptors or credentials. */
    if (!window && argc == 3 && !strcmp(argv[1], "--offer")) return play_send(argv[2]);
    int game = window || (argc > 1 && !strcmp(argv[1], "--isolated-game"));
    if (game && !window) {
        if (syscall(USHERB_ENTER_GAME) || syscall(USHERB_IS_GAME) != 1 ||
            syscall(USHERB_IS_STEAM) != 0 || syscall(USHERB_PRIVATE_TMP)) {
            perror("Usherb PE64 game profile");
            return 126;
        }
        struct stat st;
        if (!stat(STEAM_HOME, &st) || errno != EACCES ||
            !stat(DESKTOP_HOME, &st) || errno != EACCES) {
            fputs("Usherb PE64 unexpected home access\n", stderr);
            return 126;
        }
    }
    if (game && session_filter()) {
        fputs("Usherb PE64 game filter unavailable\n", stderr);
        return 126;
    }
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)) {
        perror("Usherb PE64 subreaper");
        return 126;
    }
    umask(0077);
    /* All entries refer to the initial execve environment on the stack. */
    const char *data = game ? NULL : getenv("STEAM_COMPAT_DATA_PATH");
    const char *client = game ? NULL : getenv("STEAM_COMPAT_CLIENT_INSTALL_PATH");
    const char *app = game ? NULL : getenv("SteamAppId");
    const char *compat_id = game ? NULL : getenv("STEAM_COMPAT_APP_ID");
    const char *install = game ? NULL : getenv("STEAM_COMPAT_INSTALL_PATH");
    unsigned id;
    int folder = 0;
    if (data) {
        const char *leaf = strrchr(data, '/');
        if (leaf && !play_id(leaf + 1, &id) && id)
            folder = syscall(USHERB_PLAY_IS_FOLDER, (unsigned long)id) == 1;
    }
    if (clearenv() || setenv("HOME", game ? GAME_HOME : STEAM_HOME, 1) ||
        setenv("TMPDIR", game ? GAME_TMP : STEAM_TMP, 1) || setenv("PATH", "/usr/bin:/bin", 1) ||
        setenv("LC_ALL", "en_US.UTF-8", 1) || setenv("HOST_LC_ALL", "en_US.UTF-8", 1) ||
        (window && (setenv("DISPLAY", ":7", 1) ||
                    setenv("XAUTHORITY", auth + sizeof X_AUTH_KEY - 1, 1))) ||
        (folder && setenv("USHERB_PLAY_FOLDER", "1", 1)) ||
        (data && setenv("STEAM_COMPAT_DATA_PATH", data, 1)) ||
        (client && setenv("STEAM_COMPAT_CLIENT_INSTALL_PATH", client, 1)) ||
        (compat_id && setenv("STEAM_COMPAT_APP_ID", compat_id, 1)) ||
        (install && setenv("STEAM_COMPAT_INSTALL_PATH", install, 1)) ||
        (app && setenv("SteamAppId", app, 1))) {
        perror("Usherb PE64 environment");
        return 126;
    }

    /* Forward the argument vector literally. In particular, neither
     * spaces nor empty arguments are interpreted by a command shell. */
    char **args = calloc((size_t)argc + 6, sizeof *args);
    if (!args) return 126;
    args[0] = "/usr/bin/python3.12";
    args[1] = "-I";
    args[2] = "-B";
    args[3] = "-S";
    args[4] = "/usr/share/usherb/proton_steam.py";
    for (int i = 1; i < argc; ++i) args[4 + i] = argv[i];
    execv(args[0], args);
    perror(args[0]);
    return 126;
}
