/* SPDX-License-Identifier: GPL-2.0-only */
/* Native side of the built-in Beacon Lights game. The Windows application
 * controls its own turns. Only its three known boards can be requested. */
#ifndef USHERB_BEACON_SVGA_H
#define USHERB_BEACON_SVGA_H
#include <sys/ioctl.h>
#include "beacon_wire.h"
#include "../fb3d.h"

struct beacon_frame {
    uint32_t pixels[BEACON_WIDTH * BEACON_HEIGHT];
    struct fb3d_clip_vertex vertices[3 * 50];
    unsigned used;
    uint32_t fence;
};

static int beacon_open(void)
{
    int fd = open(USHERB_3D_DEVICE, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return errno == ENODEV || errno == ENOENT || errno == EACCES ||
               errno == ENXIO || errno == EPERM || errno == EROFS ? -1 : -2;
    struct stat st;
    if (fstat(fd, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != ((240u << 8) | 1)) {
        close(fd);
        return -2;
    }
    struct fb3d_frame_size caps = {0};
    int failed = ioctl(fd, USHERB_FB_3D_SIZE, &caps);
    int unsupported = failed && (errno == EOPNOTSUPP || errno == ENODEV);
    if (!failed && !caps.frame.fence) return fd;
    close(fd);
    return unsupported && !caps.frame.fence ? -1 : -2;
}

static struct fb3d_clip_vertex beacon_vertex(int x, int y, int z, uint32_t color)
{
    return (struct fb3d_clip_vertex){
        (2 * x - BEACON_WIDTH) * 65536 / BEACON_WIDTH,
        (BEACON_HEIGHT - 2 * y) * 65536 / BEACON_HEIGHT,
        z, 65536, color
    };
}

static void beacon_quad(struct beacon_frame *f, struct fb3d_clip_vertex a,
                        struct fb3d_clip_vertex b, struct fb3d_clip_vertex c,
                        struct fb3d_clip_vertex d)
{
    const struct fb3d_clip_vertex v[6] = {a, b, c, a, c, d};
    if (f->used + 6 <= sizeof f->vertices / sizeof f->vertices[0])
        memcpy(f->vertices + f->used, v, sizeof v);
    f->used += 6;
}

static void beacon_rect(struct beacon_frame *f, int x, int y, int w, int h,
                        int z, uint32_t color)
{
    beacon_quad(f, beacon_vertex(x, y, z, color), beacon_vertex(x+w, y, z, color),
                beacon_vertex(x+w, y+h, z, color), beacon_vertex(x, y+h, z, color));
}

static int beacon_frame(int fd, struct beacon_frame *f, unsigned turn)
{
    if (turn >= 3) return 0;
    f->used = 0;
    beacon_rect(f, 45, 95, 230, 2, 60000, 0x243756);
    for (unsigned i = 0; i < 3; ++i) {
        int x = 64 + 96 * i;
        uint32_t color = beacon_color(turn, i), dark = beacon_facet(color);
        beacon_rect(f, x-31, 65, 62, 62, 52000, color);
        beacon_rect(f, x-28, 68, 56, 56, 49000, 0x0d1b32);
        /* Truncated gems with a flat near face and four sloping sides. */
        const int dx[] = {0, 1, 0, -1}, dy[] = {-1, 0, 1, 0};
        const uint32_t shade[] = {color, dark, dark | 0x121212, color | 0x212121};
        for (int j = 0; j < 4; ++j) {
            int k = (j + 1) & 3;
            beacon_quad(f,
                beacon_vertex(x+8*dx[j], 96+8*dy[j], 15000, shade[j]),
                beacon_vertex(x+24*dx[j], 96+24*dy[j], 43000, shade[j]),
                beacon_vertex(x+24*dx[k], 96+24*dy[k], 43000, shade[j]),
                beacon_vertex(x+8*dx[k], 96+8*dy[k], 15000, shade[j]));
        }
        beacon_quad(f, beacon_vertex(x, 88, 15000, color), beacon_vertex(x+8, 96, 15000, color),
                    beacon_vertex(x, 104, 15000, color), beacon_vertex(x-8, 96, 15000, color));
        /* Draw this far red patch last. Incorrect depth makes it visible. */
        beacon_rect(f, x-4, 92, 8, 8, 64000, 0xff0000);
    }
    if (f->used != 3 * 50) return 0;
    struct fb3d_frame_size request = {
        .width = BEACON_WIDTH, .height = BEACON_HEIGHT,
        .frame = {.count = f->used / 3, .background = 0x0d1b32,
                  .vertices = (uintptr_t)f->vertices, .pixels = (uintptr_t)f->pixels}
    };
    memset(f->pixels, 0, sizeof f->pixels);
    if (ioctl(fd, USHERB_FB_3D_SIZE, &request) || !request.frame.fence ||
        request.frame.fence == f->fence || f->pixels[0] != 0xff0d1b32u) return 0;
    for (unsigned i = 0; i < 3; ++i) {
        unsigned x = 64 + 96 * i;
        uint32_t rgb = beacon_color(turn, i);
        if (f->pixels[96 * BEACON_WIDTH + x] != (0xff000000u | rgb) ||
            f->pixels[99 * BEACON_WIDTH + x + 14] != (0xff000000u | beacon_facet(rgb))) return 0;
    }
    f->fence = request.frame.fence;
    return 1;
}

/* Observe the mapped Win32 window in the authenticated game server. The
 * supervisor never injects clicks or exposes its X connection to the PE. */
static int beacon_visible(Display *d, unsigned turn)
{
    Window root = DefaultRootWindow(d), r, parent, *children = NULL;
    unsigned count;
    if (!XQueryTree(d, root, &r, &parent, &children, &count)) return 0;
    int seen = 0;
    for (unsigned i = 0; i < count && !seen; ++i) {
        Window w = children[i], target;
        XWindowAttributes attr;
        if (!XGetWindowAttributes(d, w, &attr) || attr.map_state != IsViewable ||
            attr.class != InputOutput || attr.width != 640 || attr.height != 384 ||
            !named_window(d, w, "Usherb Beacon Lights")) continue;
        int x, y;
        if (!XTranslateCoordinates(d, w, root, 129, 193, &x, &y, &target) ||
            x < 0 || y < 0 || x + 413 > 800 || y + 7 > 600) continue;
        XImage *image = XGetImage(d, root, x, y, 413, 7, AllPlanes, ZPixmap);
        if (!image) continue;
        seen = 1;
        for (unsigned j = 0; j < 3; ++j) {
            uint32_t color = beacon_color(turn, j);
            if ((XGetPixel(image, j * 192, 0) & 0xffffff) != color ||
                (XGetPixel(image, j * 192 + 28, 6) & 0xffffff) != beacon_facet(color)) seen = 0;
        }
        XDestroyImage(image);
    }
    if (children) XFree(children);
    return seen;
}

static int beacon_write(int fd, const void *data, size_t length)
{
    const unsigned char *p = data;
    while (length) {
        struct pollfd ready = {fd, POLLOUT, 0};
        int rc = poll(&ready, 1, 5000);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || !(ready.revents & POLLOUT)) return 0;
        ssize_t n = write(fd, p, length > 4096 ? 4096 : length);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) return 0;
        p += n;
        length -= (size_t)n;
    }
    return 1;
}

static int beacon_next(int fd, unsigned phase, struct beacon_event *event)
{
    size_t got = 0;
    while (got < sizeof *event) {
        /* Human input between completed frames has no deadline. */
        int ms = got ? 5000 : !phase ? 120000 : (phase & 1) ? 30000 : -1;
        struct pollfd ready = {fd, POLLIN, 0};
        int rc = poll(&ready, 1, ms);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || !(ready.revents & POLLIN)) return 0;
        ssize_t n = read(fd, (unsigned char *)event + got, sizeof *event - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        got += (size_t)n;
    }
    return event->tag[0] == 0x1e && event->tag[1] == 'B' && event->tag[2] == '3';
}

/* Consume exactly the bounded binary prefix, leaving the original Wine
 * transcript untouched for the launcher's exact length and status checks. */
static int beacon_serve(Display *d, int render, int from_pe, int to_pe, uint32_t *last)
{
    static struct beacon_frame f;
    f.fence = 0;
    int flags = fcntl(to_pe, F_GETFL);
    if (flags < 0 || fcntl(to_pe, F_SETFL, flags | O_NONBLOCK)) return -1;
    for (unsigned phase = 0; phase <= 6; ++phase) {
        struct beacon_event event;
        if (!beacon_next(from_pe, phase, &event)) return -1;
        if (event.phase == BEACON_END) {
            if (!phase || (phase & 1)) return -1;
            *last = f.fence;
            return (int)(phase / 2);
        }
        if (phase == 6 || phase != event.phase) return -1;
        if (!(phase & 1)) {
            if (!beacon_frame(render, &f, phase / 2)) return -1;
        } else {
            int visible = 0;
            for (unsigned i = 0; i < 100; ++i) {
                if (beacon_visible(d, phase / 2)) { visible = 1; break; }
                usleep(20000);
            }
            if (!visible) return -1;
        }
        const struct beacon_reply reply = {phase, f.fence};
        if (!beacon_write(to_pe, &reply, sizeof reply) ||
            (!(phase & 1) && !beacon_write(to_pe, f.pixels, sizeof f.pixels))) return -1;
    }
    return -1;
}
#endif
