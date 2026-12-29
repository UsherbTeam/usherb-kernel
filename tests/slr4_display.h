/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_SLR4_DISPLAY_H
#define USHERB_SLR4_DISPLAY_H
#include <signal.h>
#include <sys/prctl.h>
#include "../examples/x_private.h"

#define SLR4_DISPLAY ":8"

/* Run only after the irreversible transition to GAME. The server and
 * the runtime each have an independent lifetime tied to this process. */
static void slr4_guard(pid_t parent)
{
    if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent ||
        setsid() < 0) _exit(125);
}

static int slr4_ready(int fd, pid_t pid)
{
    char line[2];
    size_t n = 0;
    for (unsigned attempt = 0; attempt < 600 && n < sizeof line; ++attempt) {
        struct pollfd note = { fd, POLLIN, 0 };
        int rc = poll(&note, 1, 100);
        if (!rc || (rc < 0 && errno == EINTR)) continue;
        if (rc < 0) return 0;
        ssize_t got = read(fd, line + n, sizeof line - n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return 0;
        n += got;
    }
    return n == sizeof line && line[0] == SLR4_DISPLAY[1] && line[1] == '\n' &&
           private_display(SLR4_DISPLAY, pid);
}

static int slr4_display(const char *entry, const char *binary, int (*observer)(pid_t))
{
    CHECK(observer || (entry && binary));
    CHECK(!setenv("DISPLAY", SLR4_DISPLAY, 1) && !setenv("XDG_SESSION_TYPE", "x11", 1) &&
          !setenv("XMODIFIERS", "@im=local", 1) && !setenv("EGL_PLATFORM", "x11", 1) &&
          !setenv("GALLIUM_DRIVER", "softpipe", 1) &&
          !prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) && !create_authority(SLR4_DISPLAY));
    int ready[2];
    CHECK(!pipe2(ready, O_CLOEXEC));
    pid_t parent = getpid(), server = fork();
    CHECK(server >= 0);
    if (!server) {
        slr4_guard(parent);
        close(ready[0]);
        /* Xvfb must never hold a reference to the runtime transfer pipe. */
        if (observer) {
            int sink = open("/dev/null", O_RDONLY | O_CLOEXEC);
            if (sink < 3 || dup2(sink, STDIN_FILENO) < 0) _exit(125);
            close(sink);
        }
        char notify[32];
        snprintf(notify, sizeof notify, "%d", ready[1]);
        if (fcntl(ready[1], F_SETFD, 0)) _exit(125);
        execl("/usr/bin/Xvfb", "Xvfb", SLR4_DISPLAY, "-auth", auth_path, "-nolisten", "tcp",
              "-dumbSched", "-displayfd", notify, "-noreset", "-screen", "0", "800x600x24",
              "+extension", "MIT-SHM", "+extension", "GLX", (char *)NULL);
        perror("SLR4 Xvfb");
        _exit(126);
    }
    close(ready[1]);
    int ok = slr4_ready(ready[0], server);
    close(ready[0]);
    if (ok) puts("SLR4 private X11 peer and anonymous setup refusal OK");
    if (ok && observer) {
        ok = observer(server);
    } else if (ok) {
        pid_t client = fork();
        if (!client) {
            slr4_guard(parent);
            execl(entry, entry, "--", binary, "--graphics", (char *)NULL);
            perror("SLR4 graphical run");
            _exit(126);
        }
        int status = -1;
        pid_t done = -1;
        if (client > 0) {
            do done = waitpid(client, &status, 0); while (done < 0 && errno == EINTR);
        }
        printf("SLR4 graphical runtime wait %d\n", status);
        ok = client > 0 && done == client && WIFEXITED(status) && !WEXITSTATUS(status);
    } else {
        fputs("SLR4 X11 readiness or privacy check failed\n", stderr);
    }
    if (kill(server, SIGTERM) && errno != ESRCH) ok = 0;
    pid_t done = 0;
    for (unsigned i = 0; !done && i < 200; ++i) {
        do done = waitpid(server, NULL, WNOHANG); while (done < 0 && errno == EINTR);
        if (!done) usleep(10000);
    }
    if (!done) {
        if (kill(server, SIGKILL) && errno != ESRCH) ok = 0;
        do done = waitpid(server, NULL, 0); while (done < 0 && errno == EINTR);
    }
    CHECK(!remove_authority() && done == server && ok);
    return 0;
}
#endif
