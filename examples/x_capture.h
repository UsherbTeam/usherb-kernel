/* SPDX-License-Identifier: GPL-2.0-only */
/* Local 24-bit Xvfb transport. XShmGetImage is synchronous, so the pixels
 * are complete before the desktop sequence is touched. One segment belongs
 * to this connection only. The regular X11 wire path remains usable. */
#include <X11/extensions/XShm.h>
#include <sys/ipc.h>
#include <sys/shm.h>

struct x_capture {
    XImage *image;
    XShmSegmentInfo info;
    int attached, marked, announced;
};

static int capture_format(const XImage *img)
{
    return img && img->width == DESKTOP_W && img->height == DESKTOP_H &&
           img->bits_per_pixel == 32 && img->bytes_per_line == DESKTOP_W * 4 &&
           img->byte_order == LSBFirst && img->red_mask == 0xff0000 &&
           img->green_mask == 0xff00 && img->blue_mask == 0xff;
}

/* Trouble with this particular extension request is recoverable (e.g.
 * if Xvfb lives in a separate IPC namespace). Preserve other errors. */
static unsigned long capture_serial;
static int capture_failed;

static int capture_error(Display *d, XErrorEvent *e)
{
    if (e->serial != capture_serial) return old_x_error(d, e);
    capture_failed = 1;
    return 0;
}

static void capture_begin(Display *d)
{
    capture_serial = NextRequest(d);
    capture_failed = 0;
    old_x_error = XSetErrorHandler(capture_error);
}

static void capture_end(void)
{
    XSetErrorHandler(old_x_error);
}

static void capture_close(Display *d, struct x_capture *c)
{
    if (c->attached) {
        capture_begin(d);
        XShmDetach(d, &c->info);
        XSync(d, False);
        capture_end();
    }
    if (c->image) {
        c->image->data = NULL;
        XDestroyImage(c->image);
    }
    if (c->info.shmaddr && c->info.shmaddr != (void *)-1) {
        /* XShmGetImage is synchronous, and the server has detached.
         * This buffer is private scratch space, never YDE's live surface. */
        explicit_bzero(c->info.shmaddr, DESKTOP_W * DESKTOP_H * 4);
        shmdt(c->info.shmaddr);
    }
    if (!c->marked && c->info.shmid >= 0) shmctl(c->info.shmid, IPC_RMID, NULL);
    *c = (struct x_capture){.info.shmid = -1};
}

static void capture_open(Display *d, struct x_capture *c)
{
    if (!XShmQueryExtension(d)) return;
    int screen = DefaultScreen(d);
    c->image = XShmCreateImage(d, DefaultVisual(d, screen), DefaultDepth(d, screen),
                               ZPixmap, NULL, &c->info, DESKTOP_W, DESKTOP_H);
    if (!capture_format(c->image)) goto fallback;
    c->info.shmid = shmget(IPC_PRIVATE, DESKTOP_W * DESKTOP_H * 4, IPC_CREAT | 0600);
    if (c->info.shmid < 0) goto fallback;
    c->info.shmaddr = shmat(c->info.shmid, NULL, 0);
    if (c->info.shmaddr == (void *)-1) goto fallback;
    c->image->data = c->info.shmaddr;
    c->info.readOnly = False;
    /* Linux permits the server to attach by ID after IPC_RMID. No leaked
       key or segment if either process exits without normal cleanup. */
    if (shmctl(c->info.shmid, IPC_RMID, NULL)) goto fallback;
    c->marked = 1;
    XSync(d, False);
    capture_begin(d);
    int ok = XShmAttach(d, &c->info);
    XSync(d, False);
    capture_end();
    if (ok && !capture_failed) {
        c->attached = 1;
        return;
    }
fallback:
    capture_close(d, c);
}

static XImage *capture_frame(Display *d, struct x_capture *c)
{
    Window root = DefaultRootWindow(d);
    if (c->attached) {
        capture_begin(d);
        int ok = XShmGetImage(d, root, c->image, 0, 0, AllPlanes);
        capture_end();
        if (ok && !capture_failed) {
            if (!c->announced) {
                fputs("X11 shared frame ready\n", stderr);
                c->announced = 1;
            }
            return c->image;
        }
        capture_close(d, c);
    }
    XImage *img = XGetImage(d, root, 0, 0, DESKTOP_W, DESKTOP_H, AllPlanes, ZPixmap);
    if (!capture_format(img)) {
        if (img) XDestroyImage(img);
        return NULL;
    }
    if (!c->announced) {
        fputs("X11 wire frame ready\n", stderr);
        c->announced = 1;
    }
    return img;
}
