/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional, bounded guest run of our own fixed Windows console executable.
 * A version string, a launched loader or a running server cannot pass it. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

#define LOADER "/usr/lib/wine/x86_64-unix/wine"
#define PROGRAM "/usr/share/usherb/hello.exe"

static void cleanup(const char *prefix)
{
    /* A freshly started Wine server may still be saving its registry.
     * Never delete any prefix while its server socket is still present. */
    struct stat st;
    char socket[104];
    if (lstat(prefix, &st) || !S_ISDIR(st.st_mode) || st.st_uid != DESKTOP_UID) return;
    snprintf(socket, sizeof socket, "/tmp/.wine-1000/server-%llx-%llx/socket",
             (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
    int i;
    for (i = 0; i < 250; ++i) {
        if (lstat(socket, &st) && errno == ENOENT) break;
        usleep(20000);
    }
    if (i == 250) {
        fprintf(stderr, "Wine server busy, retained test prefix %s\n", prefix);
        return;
    }
    /* A Wine prefix can contain symlinks back to the filesystem root.
     * Remove only files we know, never traverse links or recurse. */
    int base = open(prefix, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (base == -1) return;
    int devices = openat(base, "dosdevices", O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (devices != -1) {
        unlinkat(devices, "c:", 0);
        unlinkat(devices, "z:", 0);
        close(devices);
    }
    unlinkat(base, "dosdevices", AT_REMOVEDIR);
    unlinkat(base, "drive_c", AT_REMOVEDIR);
    unlinkat(base, "system.reg", 0);
    unlinkat(base, "user.reg", 0);
    unlinkat(base, "userdef.reg", 0);
    close(base);
    if (rmdir(prefix) && errno != ENOENT)
        fprintf(stderr, "Wine PE retained test prefix %s\n", prefix);
}

int main(void)
{
    char prefix[] = DESKTOP_TMP "/wine-pe-XXXXXX";
    char variable[sizeof prefix + sizeof "WINEPREFIX="];
    int output[2], status = 0, rc = 1;
    struct stat st;
    umask(0077);
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID ||
        syscall(USHERB_PRIVATE_TMP) || !mkdtemp(prefix)) return 1;
    if (lstat(prefix, &st) || !S_ISDIR(st.st_mode) || st.st_uid != DESKTOP_UID ||
        (st.st_mode & 0077) || pipe2(output, O_CLOEXEC)) goto done;
    snprintf(variable, sizeof variable, "WINEPREFIX=%s", prefix);
    pid_t parent = getpid(), child = fork();
    if (!child) {
        char *const env[] = {
            variable, "WINEARCH=win64", "HOME=" DESKTOP_HOME, "PATH=/usr/bin:/bin",
            "TMPDIR=" DESKTOP_TMP, "LC_ALL=C.UTF-8", NULL
        };
        char *const argv[] = {LOADER, PROGRAM, NULL};
        close(output[0]);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent ||
            setsid() < 0 || dup2(output[1], STDOUT_FILENO) < 0) _exit(125);
        close(output[1]);
        execve(LOADER, argv, env);
        perror(LOADER);
        _exit(126);
    }
    close(output[1]);
    if (child < 0) { close(output[0]); goto done; }
    fprintf(stderr, "Valve Wine starting original PE64 console test\n");
    char data[256] = {0};
    size_t n = 0;
    int flags = fcntl(output[0], F_GETFL);
    int reading = flags >= 0 && !fcntl(output[0], F_SETFL, flags | O_NONBLOCK);
    for (int i = 0; reading && i < 1800; ++i) {
        pid_t w = waitpid(child, &status, WNOHANG);
        if (w == child || (w < 0 && errno != EINTR)) child = -1;
        if (w < 0 && errno != EINTR) break;
        ssize_t got = read(output[0], data + n, sizeof data - 1 - n);
        if (got > 0) n += got;
        if (w > 0) {
            static const char expected[] = "Hello from Usherb PE64\r\n";
            if (WIFEXITED(status) && WEXITSTATUS(status) == 73 &&
                n == sizeof expected - 1 && !memcmp(data, expected, n)) {
                fwrite(data, 1, n, stdout);
                puts("Valve Wine PE console OK");
                rc = 0;
            } else fprintf(stderr, "Wine PE incomplete: wait status %d, %zu bytes\n", status, n);
            break;
        }
        usleep(25000);
    }
    close(output[0]);
    if (child > 1) {
        fprintf(stderr, "Wine PE did not finish within its time limit\n");
        kill(-child, SIGKILL);
        kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    }
done:
    cleanup(prefix);
    return rc;
}
