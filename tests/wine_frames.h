/* SPDX-License-Identifier: GPL-2.0-only */
/* Only for a private Xvfb running the built-in Win32 tests. Both the
 * Usherb guest and the Linux reference verify their own server first. */
#ifndef USHERB_WINE_FRAMES_H
#define USHERB_WINE_FRAMES_H
#include <X11/Xlib.h>
#include <X11/Xproto.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <stdio.h>
#include <string.h>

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

#endif
