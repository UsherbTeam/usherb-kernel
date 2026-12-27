/* SPDX-License-Identifier: GPL-2.0-only */
/* A private connected endpoint by default. GTK gets a separate runtime
 * directory and a named listener for the application and its helpers. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "desktop_surface.h"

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

/* Closed stdio must stay closed across exec. */
static int above_stdio(int fd)
{
    if (fd < 0 || fd >= 3) return fd;
    int copy = fcntl(fd, F_DUPFD, 3);
    close(fd);
    return copy;
}

struct session {
    struct sockaddr_un address;
    char directory[sizeof(((struct sockaddr_un *)0)->sun_path)];
    struct stat identity;
    int listener;
};

static int private_dir(const char *p, struct stat *st)
{
    if (lstat(p, st)) return -1;
    if (!S_ISDIR(st->st_mode) || (st->st_mode & 0777) != 0700 || st->st_uid != geteuid()) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

/* Never reuse or remove a name at startup. Bind before forking so even an
 * early probe can connect. Only the server inherits the listening socket. */
static int start_session(struct session *s)
{
    const char *base = getenv("XDG_RUNTIME_DIR");
    if (!base || base[0] != '/') { errno = EINVAL; return -1; }
    if (private_dir(base, &s->identity)) return -1;
    int n = snprintf(s->directory, sizeof s->directory, "%s/wl-XXXXXX", base);
    /* Leave room for Firefox's own wayland-proxy-PID path too. */
    if (n < 0 || (size_t)n + 26 > sizeof s->address.sun_path) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (!mkdtemp(s->directory)) return -1;
    s->address.sun_family = AF_UNIX;
    memcpy(s->address.sun_path, s->directory, n);
    strcpy(s->address.sun_path + n, "/wayland-0");

    if (private_dir(s->directory, &s->identity) ||
        setenv("XDG_RUNTIME_DIR", s->directory, 1) ||
        setenv("WAYLAND_DISPLAY", "wayland-0", 1) ||
        unsetenv("WAYLAND_SOCKET") || unsetenv("WAYLAND_DISPLAY_COMPOSITOR"))
        goto fail;
    s->listener = above_stdio(socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0));
    if (s->listener < 0 ||
        bind(s->listener, (struct sockaddr *)&s->address, sizeof s->address))
        goto fail;
    if (!listen(s->listener, 8)) return 0;
    unlink(s->address.sun_path);
fail: {
        int error = errno;
        if (s->listener >= 0) close(s->listener);
        rmdir(s->directory);
        errno = error;
        return -1;
    }
}

/* Usherb socket inode numbers are pathname-based. Verify the actual listener
 * PID while we still hold the socket. Never recursively remove client files. */
static void end_session(struct session *s)
{
    struct stat st;
    if (!private_dir(s->directory, &st) &&
        st.st_dev == s->identity.st_dev && st.st_ino == s->identity.st_ino) {
        /* Clear pending probes before verifying the name. The listener is
         * nonblocking and the backlog is eight. */
        for (int i = 0; i < 8; ++i) {
            int pending = accept4(s->listener, NULL, NULL, SOCK_CLOEXEC);
            if (pending < 0) break;
            close(pending);
        }
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            struct ucred owner;
            socklen_t len = sizeof owner;
            if (!connect(fd, (struct sockaddr *)&s->address, sizeof s->address) &&
                !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &owner, &len) &&
                len == sizeof owner && owner.pid == getpid() && owner.uid == geteuid())
                unlink(s->address.sun_path);
            close(fd);
        }
        if (rmdir(s->directory) && errno != ENOENT)
            perror("wlrun: cannot remove private Wayland directory");
    }
    close(s->listener);
}

/* The control connection is held only by launcher and compositor. The
 * browser may create many short-lived connections, including empty probes.
 * A compositor error must not strand an app waiting for a first roundtrip. */
static int wait_session(pid_t server, pid_t app, int control)
{
    int result = 1, status;
    if (app > 0) {
        if (send(control, &app, sizeof app, MSG_NOSIGNAL) != (ssize_t)sizeof app) {
            perror("wlrun: compositor startup");
            kill(app, SIGKILL);
            reap(app);
        } else {
            pid_t done;
            do done = waitpid(-1, &status, 0); while (done < 0 && errno == EINTR);
            if (done == server) {
                close(control);
                kill(app, SIGKILL);
                reap(app);
                return 1;
            }
            if (done == app)
                result = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        }
    }
    close(control);
    for (int i = 0; i < 100; ++i) {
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

    int channel = getenv(DESKTOP_SURFACE_FD) || getenv(DESKTOP_INPUT_FD);
    int surface = channel ? desktop_fd(DESKTOP_SURFACE_FD) : -1;
    int input = channel ? desktop_fd(DESKTOP_INPUT_FD) : -1;
    if (channel && (surface == input || fcntl(surface, F_GETFD) < 0 ||
                    fcntl(input, F_GETFD) < 0)) {
        fputs("wlrun: invalid desktop channel\n", stderr);
        return 1;
    }

    /* Both ends must survive exec. Keep them out of even closed stdio slots. */
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
        perror("wlrun: socketpair");
        return 1;
    }
    for (int i = 0; i < 2; ++i) {
        if ((pair[i] = above_stdio(pair[i])) < 0) {
            perror("wlrun: duplicate socket");
            return 1;
        }
    }
    struct session session = { .listener = -1 };
    if (gtk && start_session(&session)) {
        perror("wlrun: private Wayland session");
        return 1;
    }

    pid_t server = fork();
    if (!server) {
        close(pair[0]);
        char fd[16];
        snprintf(fd, sizeof fd, "%d", pair[1]);
        if (gtk) {
            char listener[16];
            snprintf(listener, sizeof listener, "%d", session.listener);
            unsetenv("LD_LIBRARY_PATH");
            execl("/usr/bin/wlserver", "wlserver", fd, "--gtk", listener, (char *)NULL);
        } else if (channel) {
            /* A single connected Wayland peer still needs the desktop seat
             * for input and xdg_toplevel.close. No listener or GTK env. */
            execl("/usr/bin/wlserver", "wlserver", fd, "--gtk", (char *)NULL);
        } else execl("/usr/bin/wlserver", "wlserver", fd, (char *)NULL);
        perror("wlrun: /usr/bin/wlserver");
        _exit(126);
    }
    if (server < 0) perror("wlrun: fork server");
    close(pair[1]);
    if (server < 0) {
        if (gtk) end_session(&session);
        close(pair[0]);
        return 1;
    }

    /* The private desktop channel belongs exclusively to wlserver.
     * Do not give the client or its helpers access to these descriptors. */
    if (channel) {
        close(surface);
        close(input);
        desktop_forget();
    }
    pid_t app = fork();
    if (!app) {
        if (gtk) {
            close(pair[0]);
            close(session.listener);
            /* SO_PEERCRED plus this new session separates same-uid launches. */
            if (setsid() < 0 ||
                setenv("GDK_BACKEND", "wayland", 1) ||
                setenv("MOZ_ENABLE_WAYLAND", "1", 1) ||
                setenv("XDG_SESSION_TYPE", "wayland", 1) ||
                setenv("GSETTINGS_BACKEND", "memory", 0)) {
                perror("wlrun: Wayland environment");
                _exit(1);
            }
        } else {
            char fd[16];
            snprintf(fd, sizeof fd, "%d", pair[0]);
            if (setenv("WAYLAND_SOCKET", fd, 1)) {
                perror("wlrun: WAYLAND_SOCKET");
                _exit(1);
            }
        }
        execv(program, argv + 1);
        perror("wlrun: cannot execute application");
        _exit(126);
    }
    if (app < 0) perror("wlrun: fork application");
    if (gtk) {
        int result = wait_session(server, app, pair[0]);
        end_session(&session);
        return result;
    }
    close(pair[0]);
    int result = app < 0 ? 1 : reap(app);
    int server_result = reap(server);
    return result ? result : server_result;
}
