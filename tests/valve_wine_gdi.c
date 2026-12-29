/* SPDX-License-Identifier: GPL-2.0-only */
/* Offline observer for an actual Windows GDI program. Only our private
 * Xvfb can receive test input, never a user's desktop or Steam client. */
#define _GNU_SOURCE
#include <X11/Xlib.h>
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

#ifdef USHERB_ENTER_GAME
#define TEST_HOME "/home/games"
#define TEST_TMP "/tmp/games"
#else
#define TEST_HOME STEAM_HOME
#define TEST_TMP STEAM_TMP
#endif
#define DISPLAY_NAME ":6"
#define WINE_DIR "/usr/lib/wine/x86_64-unix"
#define TEST_EXE "\\\\?\\unix\\usr\\lib\\wine\\x86_64-windows\\gdi.exe"
#define PROTON "/usr/lib/usherb/proton11/proton"
#define GDI_OK "Wine GDI DIB PatBlt BitBlt GetPixel OK\r\n"
#define WIN_OK "Beacon Lights Win32 three clicks OK\r\n"

static void guard(pid_t parent)
{
    if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent ||
        setsid() < 0) _exit(125);
}

static Display *start_display(pid_t *server)
{
    int ready[2];
    if (pipe2(ready, O_CLOEXEC)) return NULL;
    pid_t parent = getpid();
    *server = fork();
    if (!*server) {
        guard(parent);
        close(ready[0]);
        char notify[32];
        snprintf(notify, sizeof notify, "%d", ready[1]);
        if (fcntl(ready[1], F_SETFD, 0)) _exit(125);
        execl("/usr/bin/Xvfb", "Xvfb", DISPLAY_NAME, "-nolisten", "tcp", "-dumbSched",
              "-displayfd", notify, "-noreset", "-screen", "0", "800x600x24",
              "-extension", "GLX", (char *)NULL);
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

static int named_window(Display *d, Window w)
{
    static const char title[] = "Usherb Beacon Lights";
    Atom type, utf8 = XInternAtom(d, "UTF8_STRING", False);
    unsigned long count, left;
    int format;
    unsigned char *text = NULL;
    int ok = XGetWindowProperty(d, w, XInternAtom(d, "_NET_WM_NAME", False),
                                0, 32, False, utf8, &type, &format, &count,
                                &left, &text) == Success && type == utf8 && format == 8 &&
             !left && count == sizeof title - 1 && text && !memcmp(text, title, count);
    if (text) XFree(text);
    return ok;
}

/* Observe the X server's framebuffer, not the PE's own success string.
 * At each step all three colors must match the next expected board. */
static int click_if_ready(Display *d, int step)
{
    Window root = DefaultRootWindow(d), r, parent, *children = NULL;
    unsigned int count;
    if (!XQueryTree(d, root, &r, &parent, &children, &count)) return -1;
    int sent = 0;
    for (unsigned i = 0; i < count; ++i) {
        Window w = children[i], target;
        XWindowAttributes attr;
        if (!XGetWindowAttributes(d, w, &attr) || attr.map_state != IsViewable ||
            attr.class != InputOutput || attr.width != 320 || attr.height != 192 ||
            !named_window(d, w)) continue;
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
        XDestroyImage(image);
        int px, py;
        if (!valid || !XTranslateCoordinates(d, root, root, x + 96 * step, y, &px, &py, &target)
            || target != w) continue;
        fprintf(stderr, "Wine X11 observed GDI frame %d at %d,%d\n", step + 1, px, py);
        sent = XTestFakeMotionEvent(d, DefaultScreen(d), px, py, CurrentTime) &&
               XTestFakeButtonEvent(d, 1, True, CurrentTime) &&
               XTestFakeButtonEvent(d, 1, False, CurrentTime) ? 1 : -1;
        XSync(d, False);
        break;
    }
    if (children) XFree(children);
    return sent;
}

static int launch(Display *display, const char *scratch)
{
    int output[2];
    if (pipe2(output, O_CLOEXEC)) return 1;
    pid_t parent = getpid(), child = fork();
    if (!child) {
        guard(parent);
        close(output[0]);
        if (dup2(output[1], STDOUT_FILENO) < 0) _exit(125);
        close(output[1]);
        if (chdir(scratch) || mkdir("pfx", 0700) || chdir("pfx") ||
            mkdir("drive_c", 0700) || chdir("drive_c") ||
            mkdir("windows", 0700) || mkdir("windows/system32", 0700) ||
            setenv("STEAM_COMPAT_DATA_PATH", scratch, 1) ||
            setenv("STEAM_COMPAT_CLIENT_INSTALL_PATH", TEST_HOME, 1) ||
            setenv("HOST_LC_ALL", "en_US.UTF-8", 1) ||
            setenv("LD_LIBRARY_PATH", WINE_DIR, 1) ||
            setenv("WINEDEBUG", "-all,err+all,trace+loaddll", 1)) _exit(125);
        /* The absolute script directory contains the pinned filelock.py.
         * Ignore Python environment overrides and all site packages. */
        execl("/usr/bin/python3.12", "python3.12", "-E", "-s", "-B", "-S",
              PROTON, "runinprefix", TEST_EXE, display ? "--window" : "--memory",
              (char *)NULL);
        perror(PROTON);
        _exit(126);
    }
    close(output[1]);
    int step = 0, result = 1;
    for (int tick = 0; child > 0 && tick < 4800; ++tick) {
        int status = 0;
        pid_t rc = waitpid(child, &status, WNOHANG);
        if (rc < 0 && errno != EINTR) break;
        if (rc > 0) {
            child = -1;
            const char *expected = display ? GDI_OK WIN_OK : GDI_OK;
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
            if (WIFEXITED(status) && WEXITSTATUS(status) == (display ? 89 : 88) &&
                (!display || step == 3) && n == strlen(expected) &&
                !memcmp(buf, expected, n)) {
                fwrite(buf, 1, n, stdout);
                result = 0;
            } else fprintf(stderr, "Wine GDI wait status %d, frames %d, bytes %zu\n", status, step, n);
            break;
        }
        if (display && step < 3 && tick % 4 == 0) {
            int sent = click_if_ready(display, step);
            if (sent < 0) break;
            step += sent;
        }
        usleep(25000);
    }
    if (child > 1) {
        fputs("Wine GDI observer timed out or lost its window\n", stderr);
        kill(-child, SIGKILL);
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
    int window = argc == 2 && !strcmp(argv[1], "--window");
    if (argc != 2 || (!window && strcmp(argv[1], "--memory"))) return 2;
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID ||
        syscall(USHERB_IS_STEAM) != 1 || syscall(USHERB_PRIVATE_TMP)) return 1;
#ifdef USHERB_ENTER_GAME
    if (syscall(USHERB_ENTER_GAME) || syscall(USHERB_IS_GAME) != 1 ||
        syscall(USHERB_PRIVATE_TMP)) return 1;
#endif
    umask(0077);
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) || clearenv() ||
        setenv("HOME", TEST_HOME, 1) || setenv("TMPDIR", TEST_TMP, 1) ||
        setenv("PATH", "/usr/bin:/bin", 1) || setenv("LC_ALL", "en_US.UTF-8", 1) ||
        (window && (setenv("DISPLAY", DISPLAY_NAME, 1) || setenv("XMODIFIERS", "@im=local", 1))))
        return 1;
    char scratch[] = TEST_TMP "/wine-gdi-XXXXXX";
    if (!mkdtemp(scratch)) return 1;
    pid_t server = -1;
    Display *display = window ? start_display(&server) : NULL;
    int result = 1;
    if (window && !display) fputs("Wine GDI failed to start its private X server\n", stderr);
    else result = launch(display, scratch);
    if (display) XCloseDisplay(display);
    if (server > 1) kill(server, SIGTERM);
    if (finish(scratch)) {
        fprintf(stderr, "Wine GDI retained its private prefix in %s\n", scratch);
        return 1;
    }
    if (!result) puts(window ? "Valve Wine GDI X11 window OK" : "Valve Wine GDI memory OK");
    return result;
}
