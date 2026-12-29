/* SPDX-License-Identifier: GPL-2.0-only */
/* Included only by the static compatibility entry point. The kernel
 * checks local seat authority on every operation. No command strings
 * or file names are interpreted by the desktop broker. */
#ifndef USHERB_PLAY_TOOL_H
#define USHERB_PLAY_TOOL_H
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include "x_authority.h"

#define PLAY_TOOL "/usr/lib/usherb/steam-pe64/proton"
#define PLAY_BINARY "/usr/bin/steam-game"

static int play_id(const char *s, unsigned *out)
{
    if (!*s || (s[0] == '0' && s[1]) || strlen(s) > 10 || s[strspn(s, "0123456789")])
        return -1;
    unsigned long id = strtoul(s, NULL, 10);
    if (id >= UINT_MAX) return -1;
    *out = (unsigned)id;
    return 0;
}

static int play_collect(pid_t child, int options)
{
    int status;
    pid_t rc;
    do rc = waitpid(child, &status, options); while (rc < 0 && errno == EINTR);
    if (rc < 0) return 126;
    if (!rc) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 126;
}

#include "play_runtime.h"

static void play_client(const char *verb, const char *path)
{
    execl("/usr/bin/desktopuser", "desktopuser", "--steam", PLAY_TOOL, verb, path,
          (char *)NULL);
    perror("steam-game: desktopuser");
    _exit(126);
}

/* A local launch by explicit path uses no Steam SDK, appmanifest or login.
 * Only the exact immutable Beacon Lights binary is accepted with ID zero. */
static int play_local(const char *app, const char *path)
{
    unsigned expected = 0;
    if (app && (play_id(app, &expected) || !expected || (path && (!*path || *path == '/'))))
        return 2;
    if ((!app && access("/usr/lib/wine/x86_64-windows/gdi.exe", R_OK)) ||
        access("/usr/lib/wine/x86_64-windows/winex11.drv", R_OK) ||
        access("/usr/lib/wine/x86_64-windows/explorer.exe", R_OK) ||
        access("/usr/lib/wine/i386-unix/wine64", X_OK)) {
        fputs("steam-game needs a Native image with Wine graphics installed.\n", stderr);
        return 126;
    }
    pid_t parent = getpid(), sender = fork();
    if (sender < 0) return 126;
    if (!sender) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent) _exit(126);
        if (!app) play_client("--sample", NULL);
        execl("/usr/bin/desktopuser", "desktopuser", "--steam", PLAY_TOOL,
              "--local", app, path, (char *)NULL);
        _exit(126);
    }
    int result = 126;
    for (unsigned tick = 0; tick < 6000; ++tick) {
        if (play_collect(sender, WNOHANG) >= 0) return 126;
        long shown = syscall(USHERB_PLAY_PREVIEW);
        if (shown > 0 && (unsigned)shown == expected) {
            puts("Steam Play queued. In F3 select steam-play, then press Enter.");
            fflush(stdout);
            pid_t desktop = fork();
            if (!desktop) {
                if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent) _exit(126);
                execl("/usr/bin/ushell2", "ushell2", "1280x720", (char *)NULL);
                _exit(126);
            }
            if (desktop > 0) result = play_collect(desktop, 0);
            break;
        }
        usleep(10000);
    }
    for (unsigned tick = 0; tick < 500; ++tick) {
        int sent = play_collect(sender, WNOHANG);
        if (sent >= 0) {
            if (result || sent) return 126;
            puts(app ? "Usherb Steam Play local game OK" : "Usherb Steam Play sample OK");
            return 0;
        }
        usleep(10000);
    }
    kill(sender, SIGKILL);
    play_collect(sender, 0);
    return 126;
}

static int seat_command(int argc, char **argv)
{
    long pending = syscall(USHERB_PLAY_PENDING);
    if (pending < 0) {
        fputs("steam-game requires the local login console.\n", stderr);
        return 126;
    }
    if (argc == 2 && !strcmp(argv[1], "list")) play_client("--list", NULL);
    if (argc == 2 && !strcmp(argv[1], "demo")) return pending ? 126 : play_local(NULL, NULL);
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "run"))
        return pending ? 126 : play_local(argv[2], argc == 4 ? argv[3] : NULL);
    if (argc == 3 && !strcmp(argv[1], "inspect")) play_client("--inspect", argv[2]);
    if (argc == 3 && !strcmp(argv[1], "inspect-folder")) play_client("--inspect-folder", argv[2]);
    unsigned id;
    if (argc == 3 && (!strcmp(argv[1], "prepare-runtime") || !strcmp(argv[1], "check-runtime"))) {
        if (play_id(argv[2], &id) || !id) return 2;
        return pending ? 126 : runtime_command(id, !strcmp(argv[1], "check-runtime"));
    }
    int network = argc == 5 && !strcmp(argv[4], "--network");
    int granting = argc == 4 || network;
    int folder = granting && !strcmp(argv[1], "allow-folder");
    if (folder || (granting && !strcmp(argv[1], "allow")) ||
        (argc == 3 && !strcmp(argv[1], "revoke"))) {
        if (play_id(argv[2], &id) || !id) return 2;
        unsigned char digest[32];
        if (granting) {
            if (strlen(argv[3]) != 64) return 2;
            static const char digits[] = "0123456789abcdef";
            for (int i = 0; i < 32; ++i) {
                unsigned char byte = 0;
                for (int j = 0; j < 2; ++j) {
                    char c = argv[3][i * 2 + j];
                    if (c >= 'A' && c <= 'F') c += 'a' - 'A';
                    const char *v = strchr(digits, c);
                    if (!v) return 2;
                    byte = (unsigned char)((byte << 4) | (v - digits));
                }
                digest[i] = byte;
            }
        }
        long op = network ? USHERB_PLAY_APPROVE_NET :
                  folder ? USHERB_PLAY_APPROVE_FOLDER : USHERB_PLAY_APPROVE;
        if (syscall(op, (unsigned long)id, granting ? digest : NULL, (unsigned long)folder)) {
            perror("steam-game: approval");
            return 126;
        }
        printf("Steam AppID %u %s%s%s.\n", id, folder ? "folder " : "",
               granting ? "approved until reboot for this exact digest" : "approval removed for future launches",
               !granting ? "" : network ? " (network enabled)" : " (offline, local only)");
        return 0;
    }
    fputs("usage: steam-game list | demo | prepare-runtime APPID | check-runtime APPID | inspect[-folder] APPID-or-path | allow[-folder] APPID SHA256 [--network] | run APPID ['directory/file.exe'] | revoke APPID\n", stderr);
    return 2;
}

static int play_send(const char *id)
{
    unsigned app;
    if (play_id(id, &app)) return 126;
    if (syscall(USHERB_PLAY_OFFER, (unsigned long)app, USHERB_PLAY_PAYLOAD)) {
        perror("Steam Play: unapproved or busy");
        return 126;
    }
    close(USHERB_PLAY_PAYLOAD);
    puts("Steam Play pending. Select steam-play from F3.");
    fflush(stdout);
    /* A queued game cannot steal focus while a user types in Steam.
       Wait for an explicit desktop selection. Once running there is no
       play time limit. Closing this process cancels an unclaimed offer. */
    unsigned ticks = 0;
    for (;;) {
        long status = syscall(USHERB_PLAY_STATUS);
        if (status < 0) return 126;
        if (status >= USHERB_PLAY_DONE) return (int)(status - USHERB_PLAY_DONE);
        if (!status && ++ticks >= 1800) return 124;
        usleep(100000);
    }
}

static int play_window(const char *name, char auth[X_AUTH_ENV_SIZE])
{
    unsigned id;
    const char *display = getenv("DISPLAY");
    int fd = USHERB_PLAY_PAYLOAD;
    int seals = fcntl(fd, F_GET_SEALS);
    struct stat st;
    return !play_id(name, &id) && syscall(USHERB_IS_GAME) == 1 &&
           syscall(USHERB_IS_STEAM) == 0 && !syscall(USHERB_PRIVATE_TMP) &&
           display && !strcmp(display, ":7") && !x_authority_environment(auth) &&
           seals >= 0 && (seals & 47) == 47 && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY &&
           fcntl(fd, F_GETFD) == 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
           !st.st_nlink && st.st_size >= 256 && st.st_size <= USHERB_PLAY_MAX;
}
#endif
