/* SPDX-License-Identifier: GPL-2.0-only */
/* Linux CI only. Never accept an application path or a target window. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "wine_frames.h"

/* xvfb-run is the parent of both this program and Xvfb. Check its
 * private lock before opening DISPLAY and verify the actual socket peer
 * before reading the tree, starting Wine or injecting any input. */
static Display *private_display(void)
{
    const char *name = getenv("DISPLAY"), *auth = getenv("XAUTHORITY");
    char path[80];
    struct stat secret, expected, actual;
    if (!name || name[0] != ':' || !name[1] || strlen(name) > 6 ||
        name[1 + strspn(name + 1, "0123456789")] || !auth ||
        lstat(".Xauthority", &expected) || lstat(auth, &secret) ||
        secret.st_dev != expected.st_dev || secret.st_ino != expected.st_ino ||
        !S_ISREG(secret.st_mode) || !secret.st_size ||
        secret.st_uid != getuid() || secret.st_nlink != 1 || (secret.st_mode & 077))
        return NULL;
    snprintf(path, sizeof path, "/tmp/.X%s-lock", name + 1);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat lock;
    char data[32] = {0};
    int ok = !fstat(fd, &lock) && S_ISREG(lock.st_mode) && lock.st_uid == getuid() &&
             read(fd, data, sizeof data - 1) > 0;
    close(fd);
    char *end;
    long pid = strtol(data, &end, 10);
    if (!ok || pid <= 1 || pid > INT_MAX || (*end && strcmp(end, "\n"))) return NULL;
    snprintf(path, sizeof path, "/proc/%ld/exe", pid);
    if (stat("/usr/bin/Xvfb", &expected) || stat(path, &actual) ||
        actual.st_ino != expected.st_ino || actual.st_dev != expected.st_dev) return NULL;
    snprintf(path, sizeof path, "/proc/%ld/stat", pid);
    FILE *proc = fopen(path, "re");
    if (!proc) return NULL;
    int parent;
    ok = fscanf(proc, "%*d %*s %*c %d", &parent) == 1 && parent == getppid();
    fclose(proc);
    if (!ok) return NULL;
    Display *d = XOpenDisplay(name);
    if (!d) return NULL;
    struct ucred peer;
    socklen_t len = sizeof peer;
    int a, b, major, minor;
    if (getsockopt(ConnectionNumber(d), SOL_SOCKET, SO_PEERCRED, &peer, &len) ||
        len != sizeof peer || peer.pid != pid || peer.uid != getuid() ||
        DisplayWidth(d, 0) != 800 || DisplayHeight(d, 0) != 600 ||
        !XTestQueryExtension(d, &a, &b, &major, &minor)) {
        XCloseDisplay(d);
        return NULL;
    }
    return d;
}

int main(int argc, char **argv)
{
    if (getuid() == 0 || getuid() != geteuid() || argc != 2 ||
        (strcmp(argv[1], "direct") && strcmp(argv[1], "drive"))) return 2;
    int drive = !strcmp(argv[1], "drive");
    static const char device[] = "\\\\?\\unix";
    char wine[PATH_MAX], program[PATH_MAX + sizeof device];
    strcpy(program, device);
    char *file = program + sizeof device - 1;
    if (!realpath("../usr/lib/wine/x86_64-windows/gdi.exe", file) ||
        !realpath("../usr/lib/wine/x86_64-unix/wine", wine)) return 3;
    for (char *p = file; *p; ++p) if (*p == '/') *p = '\\';
    Display *d = private_display();
    if (!d) return 4;
    pid_t parent = getpid(), child = fork();
    if (!child) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent ||
            close(ConnectionNumber(d))) _exit(125);
        int fd = open("gdi.out", O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 3 || dup2(fd, STDOUT_FILENO) != STDOUT_FILENO || close(fd) ||
            chdir(drive ? "game" : "pfx/drive_c")) _exit(125);
        execl(wine, wine, drive ? "G:\\game.exe" : program, "--window", (char *)NULL);
        _exit(126);
    }
    if (child < 0) return 5;
    int status = 0, frames = 0, done = 0;
    previous_error = XSetErrorHandler(stale_window);
    for (int tick = 0; tick < 1800; ++tick) {
        pid_t rc = waitpid(child, &status, WNOHANG);
        if (rc == child) { done = 1; break; }
        if (rc < 0 && errno != EINTR) break;
        if (frames < 3 && !(tick % 4)) {
            int sent = click_if_ready(d, frames, "Usherb Beacon Lights");
            if (sent < 0) break;
            frames += sent;
        }
        usleep(25000);
    }
    XSetErrorHandler(previous_error);
    if (!done) {
        kill(child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    }
    XCloseDisplay(d);
    printf("Linux GDI %s frames=%d wait=%d exit=%d\n", argv[1], frames, status,
           WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return !(done && frames == 3 && WIFEXITED(status) && WEXITSTATUS(status) == 89);
}
