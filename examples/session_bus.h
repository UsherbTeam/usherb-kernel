/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_SESSION_BUS_H
#define USHERB_SESSION_BUS_H
/* The desktop launcher and Steam each own their daemon. No autolaunch,
 * activation of host services or fallback to a system bus. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "desktop_account.h"

#define SESSION_KEY "DBUS_SESSION_BUS_ADDRESS="

static void bus_guard(pid_t parent)
{
    /* The fork/exec path is not a privilege transition. Ensure there is
     * no orphan daemon if YDE closes the window during startup. */
    if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent)
        _exit(125);
}

static pid_t bus_wait(pid_t pid, int *status, int flags)
{
    pid_t rc;
    do rc = waitpid(pid, status, flags); while (rc < 0 && errno == EINTR);
    return rc;
}

/* Only stop a child that we still own. Never signal a reused PID. */
static int bus_stop(pid_t pid)
{
    if (pid <= 1) return 0;
    pid_t rc = bus_wait(pid, NULL, WNOHANG);
    if (rc) return rc == pid ? 0 : -1;
    if (!kill(pid, SIGTERM)) {
        for (int n = 0; n < 50; ++n) {
            usleep(10000);
            rc = bus_wait(pid, NULL, WNOHANG);
            if (rc) return rc == pid ? 0 : -1;
        }
    }
    if (kill(pid, SIGKILL) && errno != ESRCH) return -1;
    return bus_wait(pid, NULL, 0) == pid ? 0 : -1;
}

static pid_t bus_tool(char **args, char *env_address, int *reader)
{
    struct desktop_account account;
    if (desktop_account_read(&account)) return -1;
    int p[2];
    if (pipe2(p, O_CLOEXEC)) return -1;
    pid_t parent = getpid(), pid = fork();
    if (!pid) {
        bus_guard(parent);
        close(p[0]);
        if (dup2(p[1], STDOUT_FILENO) < 0) _exit(125);
        close(p[1]);
        int steam = syscall(USHERB_IS_STEAM) == 1;
        char *env[] = {
            "PATH=/usr/bin:/bin", steam ? "HOME=" STEAM_HOME : "HOME=" DESKTOP_HOME, "LANG=C",
            steam ? "XDG_RUNTIME_DIR=" STEAM_TMP : "XDG_RUNTIME_DIR=" DESKTOP_TMP,
            steam ? "TMPDIR=" STEAM_TMP : "TMPDIR=" DESKTOP_TMP,
            account.user, account.logname, env_address, NULL
        };
        execve(args[0], args, env);
        perror(args[0]);
        _exit(126);
    }
    close(p[1]);
    if (pid < 0) close(p[0]);
    else *reader = p[0];
    return pid;
}

/* Wait for dbus-daemon's address notification, or all of dbus-send's
 * method reply. Both pipes have bounded input and a startup deadline. */
static int bus_capture(int fd, char *out, size_t capacity, int line)
{
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start)) return -1;
    size_t n = 0;
    while (n + 1 < capacity) {
        if (clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
        long ms = 15000 - (now.tv_sec - start.tv_sec) * 1000 -
                  (now.tv_nsec - start.tv_nsec) / 1000000;
        if (ms <= 0) return -1;
        struct pollfd p = {fd, POLLIN, 0};
        int rc = poll(&p, 1, (int)ms);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) return -1;
        ssize_t got = read(fd, out + n, capacity - n - 1);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0 || memchr(out + n, 0, got)) return -1;
        n += got;
        out[n] = 0;
        if (line && n && out[n-1] == '\n') {
            out[n-1] = 0;
            return 0;
        }
        if (!got) return n && !line ? 0 : -1;
    }
    return -1;
}

static int bus_list_names(char *env_address)
{
    char *args[] = {
        "/usr/bin/dbus-send", "--session", "--print-reply", "--reply-timeout=5000",
        "--dest=org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus.ListNames", NULL
    };
    int fd, status;
    pid_t pid = bus_tool(args, env_address, &fd);
    if (pid < 0) return -1;
    char reply[4096];
    int rc = bus_capture(fd, reply, sizeof reply, 0);
    close(fd);
    if (rc) { bus_stop(pid); return -1; }
    if (bus_wait(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status))
        return -1;
    /* Require both the bus driver and the caller's assigned unique name. */
    return strstr(reply, "\"org.freedesktop.DBus\"") && strstr(reply, "\":1.") ? 0 : -1;
}

static int session_bus_run(int (*run)(char *, void *), void *data)
{
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID) {
        fputs("desktopbus: use desktopuser (UID 1000)\n", stderr);
        return 1;
    }
    umask(0077);
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGCHLD, &action, NULL)) return 1;

    /* AF_UNIX abstract names are scoped by kernel UID in Usherb, disappear
     * on final close, and cannot be redirected by a filesystem symlink.
     * EXTERNAL authentication and the UID policy still apply. */
    unsigned char entropy[16];
    if (getrandom(entropy, sizeof entropy, 0) != sizeof entropy) {
        perror("desktopbus: getrandom");
        return 1;
    }
    char option[96] = "--address=unix:abstract=usherb-";
    size_t prefix = strlen(option);
    for (size_t i = 0; i < sizeof entropy; ++i)
        snprintf(option + prefix + 2*i, 3, "%02x", entropy[i]);
    char *daemon[] = {
        "/usr/bin/dbus-daemon", "--config-file=/usr/share/usherb/session.conf",
        "--nofork", "--nopidfile", "--print-address=1", option, NULL
    };
    int fd, result = 1;
    pid_t server = bus_tool(daemon, NULL, &fd);
    if (server < 0) { perror("desktopbus: daemon"); return 1; }
    char env[256] = SESSION_KEY;
    char *address = env + strlen(SESSION_KEY);
    int rc = bus_capture(fd, address, sizeof env - strlen(SESSION_KEY), 1);
    close(fd);
    const char *expected = option + strlen("--address=");
    size_t len = strlen(expected);
    if (rc || strncmp(address, expected, len) || strncmp(address + len, ",guid=", 6) ||
        strlen(address + len + 6) != 32 ||
        strspn(address + len + 6, "0123456789abcdefABCDEF") != 32) {
        fputs("desktopbus: no matching private bus address\n", stderr);
        goto out;
    }
    if (bus_list_names(env)) {
        fputs("desktopbus: org.freedesktop.DBus.ListNames failed\n", stderr);
        goto out;
    }
    fputs("D-Bus session OK (UID 1000, ListNames)\n", stderr);
    if (!run) { result = 0; goto out; }
    pid_t parent = getpid(), app = fork();
    if (app < 0) { perror("desktopbus: application"); goto out; }
    if (!app) {
        bus_guard(parent);
        if (unsetenv("DBUS_STARTER_ADDRESS") || unsetenv("DBUS_STARTER_BUS_TYPE") ||
            setenv("DBUS_SESSION_BUS_ADDRESS", address, 1)) _exit(125);
        _exit(run(env, data));
    }
    int status;
    pid_t exited = bus_wait(-1, &status, 0);
    if (exited == app) {
        result = WIFEXITED(status) ? WEXITSTATUS(status) :
                 WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
    } else {
        if (exited == server) server = -1;
        fputs("desktopbus: session lost while application was running\n", stderr);
        bus_stop(app);
    }
out:
    if (bus_stop(server)) { perror("desktopbus: shutdown"); return 1; }
    if (!result) fputs("D-Bus session stopped\n", stderr);
    return result;
}
#endif
