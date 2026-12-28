/* SPDX-License-Identifier: GPL-2.0-only */
/* This test is linked without the Ubuntu crt entry, which would add
   __libc_start_main@GLIBC_2.34. Call the ordinary Xlib ABI available
   inside Valve's pinned SteamRT 3c (glibc 2.31) container. */
#include <gnu/libc-version.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <string.h>
#include <unistd.h>

#define CHECK(ok) do { if (!(ok)) _exit(__LINE__); } while (0)

__attribute__((noreturn, force_align_arg_pointer)) void _start(void)
{
    CHECK(getuid() == 1000 && geteuid() == 1000);
    CHECK(!strcmp(gnu_get_libc_version(), "2.31"));
    Display *d = XOpenDisplay(NULL);
    CHECK(d);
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
