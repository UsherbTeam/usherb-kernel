/* SPDX-License-Identifier: GPL-2.0-only */
/* Connect one ordinary Wayland client to one private wlserver. The launcher
 * retains neither endpoint, so either program can detect peer shutdown. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Look up bare names in PATH, but always use execv. In particular, do not
 * reinterpret an unrecognized executable as a shell script on ENOEXEC. */
static const char *resolve(const char *name, char path[PATH_MAX])
{
    if (strchr(name, '/')) return access(name, X_OK) ? NULL : name;
    const char *dir = getenv("PATH");
    if (!dir) dir = "/bin:/usr/bin";
    int error = ENOENT;
    for (;;) {
        size_t n = strcspn(dir, ":");
        int len = snprintf(path, PATH_MAX, "%.*s%s%s", (int)n, dir, n ? "/" : "", name);
        if (len < 0 || len >= PATH_MAX) error = ENAMETOOLONG;
        else if (!access(path, X_OK)) return path;
        else if (errno != ENOENT && errno != ENOTDIR) error = errno;
        if (!dir[n]) break;
        dir += n + 1;
    }
    errno = error;
    return NULL;
}

static int reap(pid_t pid)
{
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        perror("wlrun: waitpid");
        return 1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
}

int main(int argc, char **argv)
{
    int gtk = argc > 1 && !strcmp(argv[1], "--gtk");
    if (gtk) {
        ++argv;
        --argc;
    }
    if (argc < 2 || !*argv[1]) {
        fprintf(stderr, "Usage: wlrun [--gtk] PROGRAM [ARGS...]\n");
        return 2;
    }
    struct stat st;
    if (stat("/dev/fb0", &st) || !S_ISCHR(st.st_mode)) {
        fprintf(stderr, "wlrun: Framebuffer unavailable\n");
        return 1;
    }
    char path[PATH_MAX];
    const char *program = resolve(argv[1], path);
    if (!program) {
        int missing = errno == ENOENT || errno == ENOTDIR;
        fprintf(stderr, "wlrun: %s: %s\n", argv[1], strerror(errno));
        return missing ? 127 : 126;
    }

    /* Both ends must survive exec. Keep them out of even closed stdio slots. */
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
        perror("wlrun: socketpair");
        return 1;
    }
    for (int i = 0; i < 2; ++i) {
        if (pair[i] >= 3) continue;
        int fd = fcntl(pair[i], F_DUPFD, 3);
        if (fd < 0) {
            perror("wlrun: duplicate socket");
            close(pair[0]);
            close(pair[1]);
            return 1;
        }
        close(pair[i]);
        pair[i] = fd;
    }

    pid_t server = fork();
    if (!server) {
        close(pair[0]);
        char fd[16];
        snprintf(fd, sizeof fd, "%d", pair[1]);
        if (gtk) unsetenv("LD_LIBRARY_PATH");
        execl("/usr/bin/wlserver", "wlserver", fd, gtk ? "--gtk" : NULL, (char *)NULL);
        perror("wlrun: /usr/bin/wlserver");
        _exit(126);
    }
    if (server < 0) perror("wlrun: fork server");
    close(pair[1]);
    if (server < 0) {
        close(pair[0]);
        return 1;
    }

    pid_t app = fork();
    if (!app) {
        char fd[16];
        snprintf(fd, sizeof fd, "%d", pair[0]);
        if (setenv("WAYLAND_SOCKET", fd, 1)) {
            perror("wlrun: WAYLAND_SOCKET");
            _exit(1);
        }
        if (gtk && (setenv("GDK_BACKEND", "wayland", 1) ||
                    setenv("MOZ_ENABLE_WAYLAND", "1", 1) ||
                    setenv("XDG_SESSION_TYPE", "wayland", 1) ||
                    setenv("WAYLAND_DISPLAY", "wayland-0", 1) ||
                    setenv("XDG_RUNTIME_DIR", "/tmp", 0) ||
                    setenv("GSETTINGS_BACKEND", "memory", 0))) {
            perror("wlrun: Wayland environment");
            _exit(1);
        }
        execv(program, argv + 1);
        perror("wlrun: cannot execute application");
        _exit(126);
    }
    if (app < 0) perror("wlrun: fork application");
    close(pair[0]);
    int result = app < 0 ? 1 : reap(app);
    /* A browser helper can inherit the connected endpoint before the
       toolkit sets close-on-exec. Retire our private compositor on exit. */
    if (gtk) {
        int status;
        for (int i = 0; i < 50; ++i) {
            pid_t done = waitpid(server, &status, WNOHANG);
            if (done == server)
                return result ? result : (!WIFEXITED(status) || WEXITSTATUS(status));
            if (done < 0 && errno != EINTR) return 1;
            usleep(10000);
        }
        kill(server, SIGKILL);
        reap(server);
        return result ? result : 1;
    }
    int server_result = reap(server);
    return result ? result : server_result;
}
