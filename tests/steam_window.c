/* SPDX-License-Identifier: GPL-2.0-only */
/* This test is linked without the Ubuntu crt entry, which would add
   __libc_start_main@GLIBC_2.34. Call the ordinary Xlib ABI available
   inside Valve's pinned SteamRT 3c (glibc 2.31) container. */
#define _GNU_SOURCE
#include <gnu/libc-version.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <string.h>
#include <unistd.h>

#define CHECK(ok) do { if (!(ok)) _exit(__LINE__); } while (0)

static void verify_peer(Display *d)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = "/tmp/.X11-unix/X0"};
    struct ucred xl, fs;
    socklen_t len = sizeof xl;
    const char *name = DisplayString(d);
    CHECK(name && name[0] == ':' && name[1] >= '0' && name[1] <= '9' &&
          (!name[2] || !strcmp(name + 2, ".0")));
    a.sun_path[strlen(a.sun_path) - 1] = name[1];
    CHECK(!getsockopt(ConnectionNumber(d), SOL_SOCKET, SO_PEERCRED, &xl, &len) &&
          len == sizeof xl && xl.uid == 1000 && xl.pid > 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0 && !connect(fd, (struct sockaddr *)&a, sizeof a));
    CHECK(!getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &fs, &len) && len == sizeof fs &&
          fs.uid == xl.uid && fs.pid == xl.pid && !close(fd));
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void)
{
    CHECK(getuid() == 1000 && geteuid() == 1000);
    /* Pressure Vessel can select the graphics provider's libc and ld.so.
       Verify the pivot and mounted runtime rather than assuming a libc. */
    const char *ver = gnu_get_libc_version();
    CHECK(ver && strlen(ver) == 4 && ver[0] == '2' && ver[1] == '.' &&
          ver[2] >= '0' && ver[2] <= '9' && ver[3] >= '0' && ver[3] <= '9');
    CHECK(write(1, "SteamRT glibc ", 14) == 14 && write(1, ver, 4) == 4 &&
          write(1, "\n", 1) == 1);
    CHECK(strcmp(ver, "2.31") >= 0);
    CHECK(!access("/run/host/usr/bin/steam-window", R_OK));
    char exe[512] = {0};
    CHECK(readlink("/proc/self/exe", exe, sizeof exe - 1) > 0);
    CHECK(!strcmp(exe, "/run/host/usr/bin/steam-window"));
    CHECK(!access("/proc/self/exe", R_OK));
    CHECK(!access("/usr/lib/pressure-vessel/from-host/libexec/steam-runtime-tools-0/pv-adverb", R_OK));
    const char *run = getenv("XDG_RUNTIME_DIR");
    if (run && !access(run, W_OK)) {
        static const char ok[] = "SteamRT runtime directory writable\n";
        CHECK(write(1, ok, sizeof ok - 1) > 0);
    }
    const char *path = "/tmp/steam-window-write";
    int tmp = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(tmp >= 0 && write(tmp, "1", 1) == 1 && !close(tmp) && !unlink(path));
    Display *d = XOpenDisplay(NULL);
    CHECK(d);
    verify_peer(d);
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 20, 20, 140, 96, 0, 0, 0);
    CHECK(w);
    XMapWindow(d, w);
    GC gc = XCreateGC(d, w, 0, NULL);
    CHECK(gc);
    XSetForeground(d, gc, 0x2479ae);
    XFillRectangle(d, w, gc, 12, 12, 64, 32);
    XSync(d, False);
    XImage *image = XGetImage(d, w, 0, 0, 140, 96, AllPlanes, ZPixmap);
    CHECK(image && XGetPixel(image, 16, 16) == 0x2479ae && !XGetPixel(image, 2, 2));
    XDestroyImage(image);
    XFreeGC(d, gc);
    XDestroyWindow(d, w);
    XCloseDisplay(d);
    static const char message[] = "SteamRT 3c X11 draw and readback OK\n";
    CHECK(write(1, message, sizeof message - 1) == (long)sizeof message - 1);
    _exit(0);
}
