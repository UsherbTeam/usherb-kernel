/* SPDX-License-Identifier: GPL-2.0-only */
/* Separate read-only files/bin/wine for the test distribution. All paths
 * refer to packaged guest files as seen inside pressure-vessel's pivot. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../desktop.h"

#define ROOT "/run/host/usr"
#define DIST ROOT "/lib/usherb/slr4-proton11"
#define WINE ROOT "/lib/wine/x86_64-unix/wine"
#define BEACON "\\\\?\\unix\\run\\host\\usr\\lib\\wine\\x86_64-windows\\beacon.exe"

static int private_prefix(void)
{
    const char *compat = getenv("STEAM_COMPAT_DATA_PATH");
    const char *prefix = getenv("WINEPREFIX");
    const char *base = GAME_HOME "/.slr4-beacon-";
    if (!compat || !prefix || strncmp(compat, base, strlen(base))) return 0;
    const char *suffix = compat + strlen(base);
    size_t n = strspn(suffix, "abcdef0123456789");
    if (n != 16 || suffix[n] || strncmp(prefix, compat, strlen(compat))) return 0;
    const char *rest = prefix + strlen(compat);
    return !strcmp(rest, "/pfx/") || !strcmp(rest, "/pfx");
}

int main(int argc, char **argv)
{
    char exe[512] = {0};
    if (argc != 2 || getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID ||
        syscall(USHERB_IS_GAME) != 1 || syscall(USHERB_IS_STEAM) != 0 ||
        !getenv("HOME") || strcmp(getenv("HOME"), GAME_HOME) ||
        !access(STEAM_HOME, F_OK) || !access(DESKTOP_HOME, F_OK) ||
        !access("/run/host" STEAM_HOME, F_OK) || !access("/run/host" DESKTOP_HOME, F_OK) ||
        getenv("SteamAppId") || getenv("STEAM_COMPAT_APP_ID") ||
        getenv("STEAM_COMPAT_CLIENT_INSTALL_PATH") || getenv("DBUS_SESSION_BUS_ADDRESS") ||
        readlink("/proc/self/exe", exe, sizeof exe - 1) <= 0 ||
        strcmp(exe, DIST "/files/bin/wine") ||
        access("/usr/lib/pressure-vessel/from-host/libexec/steam-runtime-tools-0/pv-adverb", R_OK))
        return 125;
    int approved = !strcmp(argv[1], "--approved");
    if (approved || !strcmp(argv[1], "--probe")) {
        /* No client, display cookie, user Python paths or inherited loader overrides. */
        char *const env[] = {"HOME=" GAME_HOME, "PATH=/usr/bin:/bin", "TMPDIR=/tmp",
                             "LC_ALL=C.UTF-8", "LD_LIBRARY_PATH=" DIST "/python-libs", NULL};
        char *const args[] = {ROOT "/bin/python3.12", "-I", "-B", "-S", DIST "/beacon.py",
                              approved ? "--approved" : NULL, NULL};
        execve(args[0], args, env);
        perror("SLR4 Python");
    } else {
        if (strcmp(argv[1], BEACON) || !private_prefix()) return 125;
        execl(WINE, WINE, BEACON, (char *)NULL);
        perror("SLR4 Wine");
    }
    return 126;
}
