/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional diagnostic only. The observer remains outside pressure-vessel
 * in the same private GAME session as its Xvfb. No external X listener,
 * application path, display number, cookie or client IPC is accepted. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"
#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "SLR4 X11 check failed at line %d, errno %d\n", __LINE__, errno); \
    return 1; } } while (0)
#include "slr4_display.h"
#include "wine_frames.h"

static int observe(pid_t server)
{
    char authority[X_AUTH_ENV_SIZE];
    if (x_authority_environment(authority)) return 0;
    pid_t parent = getpid(), child = fork();
    if (child < 0) return 0;
    if (!child) {
        slr4_guard(parent);
        execl("/usr/bin/python3.12", "/usr/bin/python3.12", "-I", "-B", "-S",
              "/usr/share/usherb/slr4_local.py", "--receive-window", (char *)NULL);
        perror("SLR4 window importer");
        _exit(126);
    }
    /* No other process holds the read end if verification fails. Open
     * the observer connection only after fork. */
    close(STDIN_FILENO);
    int status = -1, step = 0, ok = 0, a, b, major, minor;
    Display *d = NULL;
    if (open("/dev/null", O_RDONLY | O_CLOEXEC) != STDIN_FILENO) goto finish;
    d = XOpenDisplay(SLR4_DISPLAY);
    if (!d || !display_peer(ConnectionNumber(d), server) ||
        !XTestQueryExtension(d, &a, &b, &major, &minor) ||
        DisplayWidth(d, DefaultScreen(d)) != 800 ||
        DisplayHeight(d, DefaultScreen(d)) != 600) goto finish;
    puts("SLR4 X11 private GAME window observer OK");
    /* This includes the verified installation and the runtime pivot.
     * Only the exact visible board can receive a click. */
    for (unsigned tick = 0; tick < 24000; ++tick) {
        pid_t ended = waitpid(child, &status, WNOHANG);
        if (ended == child) {
            child = -1;
            ok = step == 3 && WIFEXITED(status) && WEXITSTATUS(status) == 89;
            break;
        }
        if (ended < 0 && errno != EINTR) break;
        if (step < 3 && !(tick % (step ? 2 : 8))) {
            previous_error = XSetErrorHandler(stale_window);
            int sent = click_if_ready(d, step, "Usherb Beacon Lights");
            XSetErrorHandler(previous_error);
            if (sent < 0) break;
            if (sent) {
                ++step;
                printf("SLR4 X11 Beacon Lights frame %d pixels and click OK\n", step);
            }
        }
        usleep(25000);
    }
finish:
    if (d) XCloseDisplay(d);
    if (child > 1) {
        kill(-child, SIGKILL);
        kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    }
    if (!ok) fprintf(stderr, "SLR4 X11 observer frames %d wait %d\n", step, status);
    return ok;
}

int main(int argc, char **argv)
{
    (void)argv;
    setbuf(stdout, NULL);
    umask(0077);
    struct stat input;
    char cwd[512], exe[512] = {0};
    CHECK(argc == 1 && getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID &&
          getgid() == DESKTOP_UID && getegid() == DESKTOP_UID &&
          syscall(USHERB_IS_STEAM) == 0 && syscall(USHERB_IS_GAME) == 1 &&
          !syscall(USHERB_PRIVATE_TMP) && prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1 &&
          prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == SECCOMP_MODE_FILTER &&
          readlink("/proc/self/exe", exe, sizeof exe - 1) > 0 && !strcmp(exe, "/usr/bin/slr4-x11"));
    CHECK(getcwd(cwd, sizeof cwd) && !strcmp(cwd, GAME_HOME) &&
          getenv("HOME") && !strcmp(getenv("HOME"), GAME_HOME) &&
          access(STEAM_HOME, F_OK) && access(DESKTOP_HOME, F_OK) &&
          !getenv("DISPLAY") && !getenv("XAUTHORITY") && !getenv("WAYLAND_DISPLAY") &&
          !getenv("LD_LIBRARY_PATH") && !getenv("LD_PRELOAD") &&
          !getenv("DBUS_SESSION_BUS_ADDRESS") && !getenv("STEAM_COMPAT_CLIENT_INSTALL_PATH") &&
          !fstat(0, &input) && S_ISFIFO(input.st_mode) &&
          (fcntl(0, F_GETFL) & O_ACCMODE) == O_RDONLY);
    if (slr4_display(NULL, NULL, observe)) return 126;
    puts("SLR4 private X11 three frames, exit 89 and teardown OK");
    return 89;
}
