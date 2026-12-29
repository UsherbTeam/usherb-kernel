/* SPDX-License-Identifier: GPL-2.0-only */
/* Offline supervisor for the packaged GDI, WGL and D3D9 programs. Only our private
 * Xvfb can receive test input, never a user's desktop or Steam client. */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xproto.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"
#include "../examples/x_authority.h"

#define DISPLAY_NAME ":6"
#define WINE_DIR "/usr/lib/wine/x86_64-unix"
#define TEST_DIR "\\\\?\\unix\\usr\\lib\\wine\\x86_64-windows\\"
#define PROTON "/usr/lib/usherb/proton11/proton"
#define GDI_OK "Wine GDI DIB PatBlt BitBlt GetPixel OK\r\n"
#define WIN_OK "Beacon Lights Win32 three clicks OK\r\n"

enum mode { MEMORY, WINDOW, PLAY, WGL, D3D9, MODE_COUNT };
static const struct {
    const char *verb, *expected, *success;
    int status;
} modes[MODE_COUNT] = {
    [MEMORY] = {"--memory", GDI_OK, "Valve Wine GDI memory OK", 88},
    [WINDOW] = {"--window", GDI_OK WIN_OK, "Valve Wine GDI X11 window OK", 89},
    [PLAY] = {"--play", GDI_OK WIN_OK, NULL, 89},
    [WGL] = {"--wgl", "Wine WGL three frames OK\r\n", "Valve Wine WGL X11 window OK", 90},
    [D3D9] = {"--d3d9", "Wine D3D9 three frames OK\r\n", "Valve Wine D3D9 X11 window OK", 91}
};

static void guard(pid_t parent, int detached)
{
    if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent ||
        (detached && setsid() < 0)) _exit(125);
}

static Display *start_display(pid_t *server, int glx)
{
    int ready[2];
    if (pipe2(ready, O_CLOEXEC)) return NULL;
    pid_t parent = getpid();
    *server = fork();
    if (!*server) {
        guard(parent, 1);
        close(ready[0]);
        char notify[32];
        snprintf(notify, sizeof notify, "%d", ready[1]);
        if (fcntl(ready[1], F_SETFD, 0)) _exit(125);
        execl("/usr/bin/Xvfb", "Xvfb", DISPLAY_NAME, "-nolisten", "tcp", "-dumbSched",
              "-displayfd", notify, "-noreset", "-screen", "0", "800x600x24",
              glx ? "+extension" : "-extension", "GLX", (char *)NULL);
        perror("Xvfb");
        _exit(126);
    }
    close(ready[1]);
    struct pollfd note = {ready[0], POLLIN, 0};
    char line[2] = {0};
    size_t n = 0;
    for (int i = 0; *server > 0 && n < sizeof line && i < 600; ++i) {
        int rc = poll(&note, 1, 100);
        if (!rc || (rc == -1 && errno == EINTR)) continue;
        if (rc < 0) break;
        ssize_t got = read(ready[0], line + n, sizeof line - n);
        if (got <= 0) break;
        n += got;
    }
    close(ready[0]);
    if (n != 2 || memcmp(line, "6\n", 2)) return NULL;
    Display *d = XOpenDisplay(DISPLAY_NAME);
    if (!d) return NULL;
    int a, b, major, minor, fd = ConnectionNumber(d);
    struct ucred peer;
    socklen_t len = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) ||
        len != sizeof peer || peer.uid != DESKTOP_UID || peer.pid != *server ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) || !XTestQueryExtension(d, &a, &b, &major, &minor)) {
        XCloseDisplay(d);
        return NULL;
    }
    return d;
}

/* WineD3D creates short-lived helper windows to probe the GL driver.
 * They can disappear between XQueryTree and XGetWindowAttributes.
 * The latter issues GetGeometry as a second request on the same ID. */
static XErrorHandler previous_error;
static int stale_window(Display *d, XErrorEvent *error)
{
    if (error->error_code == BadWindow ||
        (error->error_code == BadDrawable && error->request_code == X_GetGeometry)) return 0;
    return previous_error(d, error);
}

static int named_window(Display *d, Window w, const char *title)
{
    Atom type, utf8 = XInternAtom(d, "UTF8_STRING", False);
    unsigned long count, left;
    int format;
    unsigned char *text = NULL;
    int ok = XGetWindowProperty(d, w, XInternAtom(d, "_NET_WM_NAME", False),
                                0, 32, False, utf8, &type, &format, &count,
                                &left, &text) == Success && type == utf8 && format == 8 &&
             !left && count == strlen(title) && text && !memcmp(text, title, count);
    if (text) XFree(text);
    return ok;
}

/* Observe the X server's framebuffer, not the PE's own success string.
 * At each step all three colors must match the next expected board. */
static int click_if_ready(Display *d, int step, const char *title)
{
    Window root = DefaultRootWindow(d), r, parent, *children = NULL;
    unsigned int count;
    if (!XQueryTree(d, root, &r, &parent, &children, &count)) return -1;
    static unsigned seen, tries;
    ++tries;
    if (count > seen && seen < 32) {
        seen = count;
        fprintf(stderr, "Wine X11 root child count %u\n", count);
    }
    int sent = 0;
    for (unsigned i = 0; i < count; ++i) {
        Window w = children[i], target;
        XWindowAttributes attr;
        if (!XGetWindowAttributes(d, w, &attr) || attr.class != InputOutput) continue;
        if (tries % 100 == 10 && i < 10)
            fprintf(stderr, "Wine X11 sample %u view %d size %dx%d title match %d\n",
                    i, attr.map_state, attr.width, attr.height, named_window(d, w, title));
        if (attr.map_state != IsViewable || attr.width != 320 || attr.height != 192 ||
            !named_window(d, w, title)) continue;
        int x, y;
        if (!XTranslateCoordinates(d, w, root, 64, 96, &x, &y, &target) ||
            x < 0 || y < 0 || x + 192 >= 800 || y >= 600) continue;
        XImage *image = XGetImage(d, root, x, y, 193, 1, AllPlanes, ZPixmap);
        if (!image) continue;
        int valid = 1;
        for (int lamp = 0; lamp < 3; ++lamp) {
            unsigned long expected = lamp == step ? 0x49dcca : lamp < step ? 0xffb938 : 0x243756;
            valid &= (XGetPixel(image, 96 * lamp, 0) & 0xffffff) == expected;
        }
        if (tries % 100 == 10)
            fprintf(stderr, "Wine X11 board colors %06lx %06lx %06lx\n",
                    XGetPixel(image, 0, 0) & 0xffffffL, XGetPixel(image, 96, 0) & 0xffffffL,
                    XGetPixel(image, 192, 0) & 0xffffffL);
        XDestroyImage(image);
        int px, py;
        if (!valid || !XTranslateCoordinates(d, root, root, x + 96 * step, y, &px, &py, &target)
            || target != w) continue;
        fprintf(stderr, "Wine X11 observed %s frame %d at %d,%d\n", title, step + 1, px, py);
        sent = XTestFakeMotionEvent(d, DefaultScreen(d), px, py, CurrentTime) &&
               XTestFakeButtonEvent(d, 1, True, CurrentTime) &&
               XTestFakeButtonEvent(d, 1, False, CurrentTime) ? 1 : -1;
        XSync(d, False);
        break;
    }
    if (children) XFree(children);
    return sent;
}

#include "beacon_svga.h"

static int launch(enum mode mode, Display *display, const char *scratch)
{
    const int graphics = mode == WGL || mode == D3D9;
    const char *title = graphics ? "Usherb Beacon Render" : "Usherb Beacon Lights";
    int output[2], input[2] = {-1, -1};
    if (pipe2(output, O_CLOEXEC)) return 1;
    /* Only the packaged, interactive game can opt into this channel.
       All WGL, D3D9, automated GDI and external PE paths stay unchanged. */
    int render = mode == PLAY ? beacon_open() : -1;
    if (render == -2 || (render >= 0 && pipe2(input, O_CLOEXEC))) {
        if (render >= 0) close(render);
        close(output[0]);
        close(output[1]);
        fputs("Beacon Lights SVGA3D channel unavailable after probe\n", stderr);
        return 1;
    }
    if (mode == PLAY && render < 0) fputs("Beacon Lights Win32 GDI software path\n", stderr);
    pid_t parent = getpid(), child = fork();
    if (!child) {
        guard(parent, mode != PLAY);
        if (render >= 0) {
            close(render);
            close(input[1]);
            if (dup2(input[0], STDIN_FILENO) < 0) _exit(125);
            close(input[0]);
        }
        close(output[0]);
        if (dup2(output[1], STDOUT_FILENO) < 0) _exit(125);
        close(output[1]);
        if (chdir(scratch) || mkdir("pfx", 0700) || chdir("pfx") ||
            mkdir("drive_c", 0700) || chdir("drive_c") ||
            mkdir("windows", 0700) || mkdir("windows/system32", 0700) ||
            setenv("STEAM_COMPAT_DATA_PATH", scratch, 1) ||
            setenv("STEAM_COMPAT_CLIENT_INSTALL_PATH", GAME_HOME, 1) ||
            setenv("HOST_LC_ALL", "en_US.UTF-8", 1) ||
            setenv("LD_LIBRARY_PATH", WINE_DIR, 1) ||
            setenv("WINEPATH", "\\\\?\\unix\\usr\\lib\\wine\\x86_64-windows", 1) ||
            setenv("WINEBOOTSTRAPMODE", "1", 1) ||
            setenv("WINEDEBUG", mode == PLAY ? "-all" : "-all,err+all,trace+loaddll,warn+winstation,trace+win,warn+class,trace+x11drv,warn+gdi", 1)) _exit(125);
        /* The absolute script directory contains the pinned filelock.py.
         * Ignore Python environment overrides and all site packages. */
        execl("/usr/bin/python3.12", "python3.12", "-E", "-s", "-B", "-S",
              PROTON, "runinprefix", graphics ? TEST_DIR "render.exe" : TEST_DIR "gdi.exe",
              render >= 0 ? "--play-svga" : modes[mode].verb, (char *)NULL);
        perror(PROTON);
        _exit(126);
    }
    close(output[1]);
    int step = 0, result = 1, delivered = 0;
    uint32_t last_fence = 0;
    if (render >= 0) {
        close(input[0]);
        /* Connect after fork: the PE never inherits our observer socket. */
        Display *observer = child > 0 ? XOpenDisplay(DISPLAY_NAME) : NULL;
        if (observer && signal(SIGPIPE, SIG_IGN) != SIG_ERR) {
            previous_error = XSetErrorHandler(stale_window);
            delivered = beacon_serve(observer, render, output[0], input[1], &last_fence);
            XSetErrorHandler(previous_error);
        }
        if (observer) XCloseDisplay(observer);
        close(render);
        close(input[1]);
        if (delivered <= 0 || !last_fence) {
            fputs("Beacon Lights SVGA3D IPC or pixel verification failed\n", stderr);
            goto stop_child;
        }
    }
    const unsigned limit = graphics ? 5200 : 2800;
    for (unsigned tick = 0; child > 0 && (mode == PLAY || tick < limit); ++tick) {
        int status = 0;
        pid_t rc = waitpid(child, &status, mode == PLAY ? 0 : WNOHANG);
        if (rc < 0 && errno != EINTR) break;
        if (rc > 0) {
            child = -1;
            int code = modes[mode].status;
            const char *expected = modes[mode].expected;
            if (mode == PLAY && WIFEXITED(status) && WEXITSTATUS(status) == 105) {
                code = 105;
                expected = GDI_OK "Beacon Lights Win32 closed\r\n";
            }
            char buf[192];
            int flags = fcntl(output[0], F_GETFL);
            if (flags < 0 || fcntl(output[0], F_SETFL, flags | O_NONBLOCK)) break;
            size_t n = 0;
            while (n < sizeof buf) {
                ssize_t got = read(output[0], buf + n, sizeof buf - n);
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0) break;
                n += (size_t)got;
            }
            if (WIFEXITED(status) && WEXITSTATUS(status) == code &&
                (!display || step == 3) && (render < 0 || code == 105 || delivered == 3) &&
                n == strlen(expected) &&
                !memcmp(buf, expected, n)) {
                fwrite(buf, 1, n, stdout);
                if (render >= 0)
                    fprintf(stderr, "Beacon Lights SVGA3D IPC to Win32 DIB and X11 OK frames=%d fence=%u\n",
                            delivered, last_fence);
                result = 0;
            } else fprintf(stderr, "Wine %s wait status %d, frames %d, bytes %zu\n",
                           modes[mode].verb, status, step, n);
            break;
        }
        if (display && step < 3 && tick % 4 == 0) {
            previous_error = XSetErrorHandler(stale_window);
            int sent = click_if_ready(display, step, title);
            XSetErrorHandler(previous_error);
            if (sent < 0) break;
            step += sent;
        }
        usleep(25000);
    }
stop_child:
    if (child > 1) {
        fputs("Wine observer timed out or lost its window\n", stderr);
        if (mode != PLAY) kill(-child, SIGKILL);
        kill(child, SIGKILL);
    }
    close(output[0]);
    return result;
}

static int finish(const char *scratch)
{
    /* All descendants, including the detached Wine server, must exit
     * before cleanup. Never recurse or follow a replaced directory. */
    for (int i = 0; ; ++i) {
        pid_t child = waitpid(-1, NULL, WNOHANG);
        if (child < 0 && errno == ECHILD) break;
        if ((child < 0 && errno != EINTR) || i == 500) return 1;
        if (!child) usleep(20000);
    }
    const int flags = O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int base = open(scratch, flags);
    if (base < 0) return 1;
    int pfx = openat(base, "pfx", flags);
    if (pfx >= 0) {
        int devices = openat(pfx, "dosdevices", flags);
        if (devices >= 0) {
            unlinkat(devices, "c:", 0);
            unlinkat(devices, "z:", 0);
            close(devices);
            unlinkat(pfx, "dosdevices", AT_REMOVEDIR);
        }
        int drive = openat(pfx, "drive_c", flags);
        if (drive >= 0) {
            int win = openat(drive, "windows", flags);
            if (win >= 0) {
                unlinkat(win, "system32", AT_REMOVEDIR);
                close(win);
            }
            unlinkat(drive, "windows", AT_REMOVEDIR);
            close(drive);
            unlinkat(pfx, "drive_c", AT_REMOVEDIR);
        }
        unlinkat(pfx, "system.reg", 0);
        unlinkat(pfx, "user.reg", 0);
        unlinkat(pfx, "userdef.reg", 0);
        close(pfx);
        unlinkat(base, "pfx", AT_REMOVEDIR);
    }
    unlinkat(base, "pfx.lock", 0);
    close(base);
    return rmdir(scratch) != 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    enum mode mode;
    for (mode = MEMORY; mode < MODE_COUNT; ++mode)
        if (!strcmp(argv[1], modes[mode].verb)) break;
    if (mode == MODE_COUNT) return 2;
    int window = mode != MEMORY;
    int graphics = mode == WGL || mode == D3D9;
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID) return 1;
    char auth_env[X_AUTH_ENV_SIZE];
    if (mode == PLAY) {
        /* xsession owns this authenticated display, its input and its
         * lifetime. Never run the automated observer on an external X. */
        const char *display = getenv("DISPLAY");
        if (syscall(USHERB_IS_GAME) != 1 || syscall(USHERB_PRIVATE_TMP) ||
            !display || strcmp(display, DISPLAY_NAME) ||
            x_authority_environment(auth_env)) return 1;
    } else {
        if (syscall(USHERB_IS_STEAM) != 1 || syscall(USHERB_PRIVATE_TMP) ||
            syscall(USHERB_ENTER_GAME) || syscall(USHERB_IS_GAME) != 1 ||
            syscall(USHERB_PRIVATE_TMP)) return 1;
    }
    if (syscall(USHERB_IS_STEAM) != 0) return 1;
    umask(0077);
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) || clearenv() ||
        setenv("HOME", GAME_HOME, 1) || setenv("TMPDIR", GAME_TMP, 1) ||
        setenv("PATH", "/usr/bin:/bin", 1) || setenv("LC_ALL", "en_US.UTF-8", 1) ||
        (window && (setenv("DISPLAY", DISPLAY_NAME, 1) || setenv("XMODIFIERS", "@im=local", 1))) ||
        (mode == PLAY && setenv("XAUTHORITY", auth_env + sizeof X_AUTH_KEY - 1, 1)))
        return 1;
    if (graphics) {
        if (access("/usr/lib/wine/x86_64-windows/render.exe", R_OK) ||
            (mode == D3D9 && access("/usr/lib/wine/x86_64-windows/d3d9.dll", R_OK))) {
            fputs("Wine 3D test is absent from this image\n", stderr);
            return 2;
        }
        if (setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1) || setenv("GALLIUM_DRIVER", "llvmpipe", 1) ||
            setenv("LP_NUM_THREADS", "1", 1) || setenv("MESA_SHADER_CACHE_DISABLE", "true", 1) ||
            setenv("PROTON_USE_WINED3D", "1", 1) ||
            setenv("WINE_D3D_CONFIG", "renderer=gl,csmt=0x0", 1)) return 1;
    }
    char scratch[] = GAME_TMP "/wine-gdi-XXXXXX";
    if (!mkdtemp(scratch)) return 1;
    pid_t server = -1;
    int observe = window && mode != PLAY;
    Display *display = observe ? start_display(&server, graphics) : NULL;
    int result = 1;
    if (observe && !display) fputs("Wine failed to start its private X server\n", stderr);
    else result = launch(mode, display, scratch);
    if (display) XCloseDisplay(display);
    if (server > 1) kill(server, SIGTERM);
    if (finish(scratch)) {
        fprintf(stderr, "Wine retained its private prefix in %s\n", scratch);
        return 1;
    }
    if (!result && modes[mode].success) puts(modes[mode].success);
    return result;
}
