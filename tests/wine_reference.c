/* SPDX-License-Identifier: GPL-2.0-only */
/* Linux CI only. Never accept an application path or a target window. */
#define _GNU_SOURCE
#include <GL/glx.h>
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
#include "beacon_mock.h"

/* xvfb-run is the parent of both the observer and Xvfb. Check its
 * private lock before opening DISPLAY and verify the actual socket peer
 * before reading the tree, starting Wine or injecting any input. */
static Display *reference_display(pid_t xvfb_parent)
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
    ok = fscanf(proc, "%*d %*s %*c %d", &parent) == 1 && parent == xvfb_parent;
    fclose(proc);
    if (!ok) return NULL;
    Display *d = XOpenDisplay(name);
    if (!d) return NULL;
    struct ucred peer;
    socklen_t len = sizeof peer;
    int a, b, major, minor;
    if (getsockopt(ConnectionNumber(d), SOL_SOCKET, SO_PEERCRED, &peer, &len) ||
        len != sizeof peer || peer.pid != pid || peer.uid != getuid() ||
        ScreenCount(d) != 1 || DefaultDepth(d, 0) != 24 ||
        DisplayWidth(d, 0) != 800 || DisplayHeight(d, 0) != 600 ||
        !XTestQueryExtension(d, &a, &b, &major, &minor)) {
        XCloseDisplay(d);
        return NULL;
    }
    return d;
}

/* Check the actual server before starting the renderer. A missing GLX
 * visual is a host setup failure, distinct from a Win32 rendering bug. */
static int graphics_display(Display *d)
{
    static const char *const required[] = {"RENDER", "XFIXES", "RANDR"};
    int op, event, error, major, minor;
    for (unsigned i = 0; i < sizeof required / sizeof *required; ++i) {
        if (!XQueryExtension(d, required[i], &op, &event, &error)) {
            printf("Linux Wine X11 missing %s\n", required[i]);
            return 0;
        }
    }
    if (!glXQueryExtension(d, &error, &event) || !glXQueryVersion(d, &major, &minor) ||
        major < 1 || (major == 1 && minor < 3)) {
        puts("Linux Wine requires GLX 1.3 or later");
        return 0;
    }
    int attrs[] = {GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
                   GLX_BLUE_SIZE, 8, None};
    XVisualInfo *visual = glXChooseVisual(d, DefaultScreen(d), attrs);
    if (!visual) {
        puts("Linux Wine missing double-buffered GLX RGB8 visual");
        return 0;
    }
    XFree(visual);
    printf("Linux Wine XTEST, RENDER, XFIXES, RANDR and GLX %d.%d RGB8 double buffer OK\n",
           major, minor);
    fflush(stdout);
    return 1;
}

/* Mirror the launcher's two private pipes, including its copy of the
 * write end until Wine exits. The model never opens a graphics device. */
static int model_game(const char *wine, pid_t xvfb_parent)
{
    int from_pe[2], to_pe[2];
    if (pipe2(from_pe, O_CLOEXEC) || pipe2(to_pe, O_CLOEXEC)) return 120;
    pid_t owner = getpid(), renderer = fork();
    if (renderer < 0) return 121;
    if (!renderer) {
        guard(owner, 0);
        close(from_pe[1]);
        close(to_pe[0]);
        Display *d = reference_display(xvfb_parent);
        if (!d || signal(SIGPIPE, SIG_IGN) == SIG_ERR) _exit(122);
        previous_error = XSetErrorHandler(stale_window);
        int rc = demo_serve(d, MOCK_FD, from_pe[0], to_pe[1]);
        XCloseDisplay(d);
        _exit(rc || sequence != 3);
    }
    close(from_pe[0]);
    close(to_pe[1]);
    struct pollfd note = {to_pe[0], POLLIN, 0};
    char ready;
    int pe_status = -1, service_status = -1;
    if (poll(&note, 1, 5000) > 0 && read(note.fd, &ready, 1) == 1 && ready == 'R') {
        pid_t pe = fork();
        if (!pe) {
            guard(owner, 0);
            if (dup2(to_pe[0], 0) != 0 || dup2(from_pe[1], 1) != 1 || chdir("game"))
                _exit(125);
            execl(wine, wine, "G:\\game.exe", "--play-svga", (char *)NULL);
            _exit(126);
        }
        if (pe > 0)
            while (waitpid(pe, &pe_status, 0) < 0 && errno == EINTR) {}
    }
    close(from_pe[1]);
    close(to_pe[0]);
    for (int tick = 0; tick < 320; ++tick) {
        pid_t got = waitpid(renderer, &service_status, WNOHANG);
        if (got == renderer) {
            printf("Linux mock SVGA3D PE wait=%d renderer wait=%d\n", pe_status, service_status);
            fflush(stdout);
            return pe_status >= 0 && WIFEXITED(pe_status) && WEXITSTATUS(pe_status) == 89 &&
                   WIFEXITED(service_status) && !WEXITSTATUS(service_status) ? 89 : 123;
        }
        if (got < 0 && errno != EINTR) return 123;
        usleep(25000);
    }
    kill(renderer, SIGKILL);
    while (waitpid(renderer, NULL, 0) < 0 && errno == EINTR) {}
    return 124;
}

static int click_model(Display *d, int step)
{
    if (!beacon_visible(d, step)) return 0;
    Window root = DefaultRootWindow(d), target;
    int x, y;
    if (!XTranslateCoordinates(d, root, root, 208 + 192 * step, 300, &x, &y, &target) ||
        !target || !named_window(d, target, "Usherb Beacon Lights")) return 0;
    return click_board(d, target, x, y);
}

/* Only the fixed Win64 client sees the staged GLVND vendor. Keep the
 * X server, observer and regular software controls independent of it. */
static int model_wgl_environment(void)
{
    char vendor[PATH_MAX], lib[PATH_MAX], paths[2 * PATH_MAX + 1];
    if (!realpath("../provider", vendor) || !realpath("../usr/lib/wine/x86_64-unix", lib)) return 0;
    int n = snprintf(paths, sizeof paths, "%s:%s", vendor, lib);
    return n > 0 && (size_t)n < sizeof paths &&
           !unsetenv("LIBGL_ALWAYS_SOFTWARE") && !unsetenv("GALLIUM_DRIVER") &&
           !unsetenv("LP_NUM_THREADS") && !unsetenv("PROTON_USE_WINED3D") &&
           !unsetenv("WINE_D3D_CONFIG") && !setenv("WINE_USE_EGL", "0", 1) &&
           !setenv("mesa_glthread", "false", 1) && !setenv("LD_LIBRARY_PATH", paths, 1) &&
           !setenv("__GLX_VENDOR_LIBRARY_NAME", "usherb_svga", 1) &&
           !setenv("USHERB_MESA_TEST", "valid", 1);
}

int main(int argc, char **argv)
{
    if (getuid() == 0 || getuid() != geteuid() || argc != 2) return 2;
    int drive = !strcmp(argv[1], "drive"), wgl = !strcmp(argv[1], "wgl");
    int svga = !strcmp(argv[1], "svga");
    int d3d9 = !strcmp(argv[1], "d3d9"), graphics = wgl || d3d9 || svga;
    int model = !strcmp(argv[1], "model");
    if (!drive && !model && !graphics && strcmp(argv[1], "direct")) return 2;
    const char *label = svga ? "WGL private GLX" : model ? "GDI mock SVGA3D" :
                        d3d9 ? "D3D9" : wgl ? "WGL" : drive ? "GDI drive" : "GDI direct";
    const char *verb = svga ? "--wgl-model" : d3d9 ? "--d3d9" : wgl ? "--wgl" : "--window";
    const char *title = graphics ? "Usherb Beacon Render" : "Usherb Beacon Lights";
    int expected = svga ? 92 : d3d9 ? 91 : wgl ? 90 : 89;
    static const char device[] = "\\\\?\\unix";
    char wine[PATH_MAX], program[PATH_MAX + sizeof device];
    strcpy(program, device);
    char *file = program + sizeof device - 1;
    if (!realpath(graphics ? "../usr/lib/wine/x86_64-windows/render.exe" :
                            "../usr/lib/wine/x86_64-windows/gdi.exe", file) ||
        !realpath("../usr/lib/wine/x86_64-unix/wine", wine)) return 3;
    for (char *p = file; *p; ++p) if (*p == '/') *p = '\\';
    pid_t xvfb_parent = getppid();
    Display *d = reference_display(xvfb_parent);
    if (!d) return 4;
    if (graphics && !svga && !graphics_display(d)) {
        XCloseDisplay(d);
        return 6;
    }
    pid_t parent = getpid(), child = fork();
    if (!child) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent ||
            close(ConnectionNumber(d))) _exit(125);
        if (model) _exit(model_game(wine, xvfb_parent));
        if (svga && !model_wgl_environment()) _exit(125);
        int fd = open("probe.out", O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 3 || dup2(fd, STDOUT_FILENO) != STDOUT_FILENO || close(fd) ||
            chdir(drive ? "game" : "pfx/drive_c")) _exit(125);
        execl(wine, wine, drive ? "G:\\game.exe" : program, verb, (char *)NULL);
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
            int sent = model ? click_model(d, frames) : click_if_ready(d, frames, title);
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
    printf("Linux %s frames=%d wait=%d exit=%d\n", label, frames, status,
           WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return !(done && frames == 3 && WIFEXITED(status) && WEXITSTATUS(status) == expected);
}
