/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise a real Ubuntu X server and exchange pixels over local X11. */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

static int check(Display *d)
{
    Window root = DefaultRootWindow(d);
    Window w = XCreateSimpleWindow(d, root, 0, 0, 64, 64, 0, 0, 0);
    GC gc = XCreateGC(d, w, 0, NULL);
    XMapWindow(d, w);
    XSetForeground(d, gc, 0x17395b);
    XFillRectangle(d, w, gc, 5, 6, 40, 40);
    XSync(d, False);
    XImage *img = XGetImage(d, w, 0, 0, 64, 64, AllPlanes, ZPixmap);
    int ok = img && XGetPixel(img, 9, 10) == 0x17395b && XGetPixel(img, 0, 0) == 0;
    if (img) XDestroyImage(img);
    XFreeGC(d, gc);
    XDestroyWindow(d, w);
    if (ok) puts("X11 server and pixel readback OK");
    return !ok;
}

int main(int argc, char **argv)
{
    (void)argc;
    setbuf(stdout, NULL);
    if (getuid() == 0) {
        execl("/usr/bin/desktopuser", "desktopuser", "/usr/bin/xsession", NULL);
        perror("desktopuser");
        return 1;
    }
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID) return 1;
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (!pid) {
        execl("/usr/bin/Xvfb", "Xvfb", ":0", "-nolisten", "tcp", "-nolock",
              "-noreset", "-screen", "0", "800x600x24", "-extension", "GLX", NULL);
        perror("Xvfb");
        _exit(126);
    }
    int result = 1, status;
    for (int i = 0; i < 250; i++) {
        usleep(100000);
        if (waitpid(pid, &status, WNOHANG) == pid) {
            fprintf(stderr, "Xvfb exited with wait status %d\n", status);
            return 1;
        }
        Display *d = XOpenDisplay(":0");
        if (!d) continue;
        result = check(d);
        XCloseDisplay(d);
        break;
    }
    if (result) fprintf(stderr, "%s: no X11 pixel readback\n", argv[0]);
    kill(pid, SIGTERM);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return result;
}
