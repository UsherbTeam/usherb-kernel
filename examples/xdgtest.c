/* SPDX-License-Identifier: GPL-2.0-only */
/* wlrun xdgtest: two independent xdg_toplevel windows, one shared pool. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "wmfont.h"

enum { W = 436, H = 288, BYTES = W * H * 4 };

struct globals {
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm;
    struct wl_output *output;
    int argb, mode;
};

struct window {
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *top;
    struct wl_buffer *buffer;
    uint32_t serial;
    int size_received, configured, released, shown, entered;
};

static int fail(const char *reason)
{
    fprintf(stderr, "xdgtest: %s\n", reason);
    return 1;
}

static void format(void *data, struct wl_shm *shm, uint32_t value)
{
    (void)shm;
    if (value == WL_SHM_FORMAT_ARGB8888) ((struct globals *)data)->argb = 1;
}

static void ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static void geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                     int32_t width, int32_t height, int32_t subpixel, const char *make,
                     const char *model, int32_t transform)
{
    (void)data; (void)output; (void)x; (void)y; (void)width; (void)height;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void scale(void *data, struct wl_output *output, int32_t factor)
{
    (void)data; (void)output; (void)factor;
}

static void output_done(void *data, struct wl_output *output)
{
    (void)data; (void)output;
}

static void mode(void *data, struct wl_output *output, uint32_t flags,
                 int32_t width, int32_t height, int32_t refresh)
{
    (void)output; (void)refresh;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && width == 800 && height == 600)
        ((struct globals *)data)->mode = 1;
}

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version)
{
    static const struct wl_shm_listener formats = { .format = format };
    static const struct xdg_wm_base_listener shell = { .ping = ping };
    static const struct wl_output_listener monitor = {
        .geometry = geometry, .mode = mode, .scale = scale, .done = output_done
    };
    struct globals *g = data;
    if (!strcmp(interface, "wl_compositor") && version >= 4)
        g->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
    if (!strcmp(interface, "wl_shm")) {
        g->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
        if (g->shm) wl_shm_add_listener(g->shm, &formats, g);
    }
    if (!strcmp(interface, "xdg_wm_base")) {
        g->wm = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
        if (g->wm) xdg_wm_base_add_listener(g->wm, &shell, g);
    }
    if (!strcmp(interface, "wl_output") && version >= 3) {
        g->output = wl_registry_bind(registry, name, &wl_output_interface, 3);
        if (g->output) wl_output_add_listener(g->output, &monitor, g);
    }
}

static void enter(void *data, struct wl_surface *surface, struct wl_output *output)
{
    (void)surface; (void)output;
    ((struct window *)data)->entered = 1;
}

static void size(void *data, struct xdg_toplevel *top, int32_t width, int32_t height,
                 struct wl_array *states)
{
    (void)top; (void)states;
    ((struct window *)data)->size_received = !width && !height;
}

static void configure(void *data, struct xdg_surface *xdg, uint32_t serial)
{
    (void)xdg;
    struct window *w = data;
    w->serial = serial;
    w->configured = w->size_received;
}

static void release(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    ((struct window *)data)->released = 1;
}

static void done(void *data, struct wl_callback *callback, uint32_t time)
{
    (void)time;
    ((struct window *)data)->shown = 1;
    wl_callback_destroy(callback);
}

static int init_window(struct window *w, struct globals *g, const char *title)
{
    static const struct wl_surface_listener surface = { .enter = enter };
    static const struct xdg_surface_listener xdg = { .configure = configure };
    static const struct xdg_toplevel_listener top = { .configure = size };
    w->surface = wl_compositor_create_surface(g->compositor);
    if (!w->surface || wl_surface_add_listener(w->surface, &surface, w)) return -1;
    w->xdg = xdg_wm_base_get_xdg_surface(g->wm, w->surface);
    if (!w->xdg || xdg_surface_add_listener(w->xdg, &xdg, w)) return -1;
    w->top = xdg_surface_get_toplevel(w->xdg);
    if (!w->top || xdg_toplevel_add_listener(w->top, &top, w)) return -1;
    xdg_toplevel_set_title(w->top, title);
    xdg_toplevel_set_app_id(w->top, "org.usherb.xdgtest");
    wl_surface_commit(w->surface); /* initial commit carries no buffer */
    return 0;
}

static void close_window(struct window *w)
{
    xdg_toplevel_destroy(w->top);
    xdg_surface_destroy(w->xdg);
    wl_surface_destroy(w->surface);
    wl_buffer_destroy(w->buffer);
}

static void caption(uint32_t *p, int x, int y, const char *s)
{
    for (; *s && x + 10 <= W; ++s, x += 12)
        for (int j = 0; j < 14; ++j) {
            unsigned bits = glyph_row(*s, j/2);
            for (int i = 0; i < 10; ++i)
                if (bits & (16u >> (i/2))) p[(y+j)*W+x+i] = 0xfffff8dd;
        }
}

/* Two prints of the same coastline. Transparent corners reveal the
 * underlying window. Everything inside the windows is client content. */
static void paint(uint32_t *pixels, int day)
{
    const uint32_t sky = day ? 0xfffa7953 : 0xff254583;
    const uint32_t water = day ? 0xffbe3753 : 0xff107b90;
    const uint32_t light = day ? 0xffffeb99 : 0xffd5fff3;
    const uint32_t rock = day ? 0xff6d204a : 0xff122449;
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            int dx = x-305, dy = y-110;
            uint32_t color = sky;
            if (dx*dx + dy*dy <= 62*62) color = light;
            if (!day && (dx-22)*(dx-22) + (dy+16)*(dy+16) <= 57*57) color = sky;
            if (!day && (x*89 + y*317) % 1499 == 0) color = light;
            if (y >= 170) {
                color = water;
                int band = (y-170) / 9;
                if ((y-170) % 9 < 4 && abs(dx - (band*11 % 19) + 9) < 70-6*band)
                    color = light;
            }
            if (y > 115 + abs(x-70)*3/4 || y > 141 + abs(x-166)*2/3 ||
                y > 155 + abs(x-436)/2 || y > 265 - x/12)
                color = rock;
            int a = 19 - (x < W/2 ? x : W-1-x);
            int b = 19 - (y < H/2 ? y : H-1-y);
            if (a > 0 && b > 0 && a*a + b*b > 19*19) color = 0;
            pixels[y*W+x] = color;
        }
    }
    caption(pixels, 26, 26, day ? "02 / DAY" : "01 / NIGHT");
    caption(pixels, 243, 253, "ENTER TO CLOSE");
}

static int show(struct window *w)
{
    static const struct wl_callback_listener frames = { .done = done };
    struct wl_callback *frame = wl_surface_frame(w->surface);
    if (!frame || wl_callback_add_listener(frame, &frames, w)) return -1;
    xdg_surface_set_window_geometry(w->xdg, 0, 0, W, H);
    wl_surface_set_buffer_scale(w->surface, 1);
    wl_surface_attach(w->surface, w->buffer, 0, 0);
    wl_surface_damage_buffer(w->surface, 0, 0, W, H);
    wl_surface_commit(w->surface);
    return 0;
}

static int wait_enter(const char *message)
{
    size_t n = strlen(message);
    if (write(STDOUT_FILENO, message, n) != (ssize_t)n) return -1;
    for (;;) {
        char c;
        ssize_t got = read(STDIN_FILENO, &c, 1);
        if (got < 0 && errno == EINTR) continue;
        if (got != 1) return -1;
        if (c == '\n' || c == '\r') return 0;
    }
}

static int client(struct wl_display *d, int bad_ack)
{
    static const struct wl_registry_listener events = { .global = global };
    static const struct wl_buffer_listener buffers = { .release = release };
    struct globals g = {0};
    struct window w[2] = {0};
    struct wl_registry *registry = wl_display_get_registry(d);
    if (!registry || wl_registry_add_listener(registry, &events, &g) ||
        wl_display_roundtrip(d) < 0 || !g.compositor || !g.shm || !g.wm ||
        wl_display_roundtrip(d) < 0 || !g.argb || !g.mode)
        return fail("expected xdg-shell, ARGB shm and an 800x600 output");

    if (init_window(&w[0], &g, "Night") || init_window(&w[1], &g, "Day") ||
        wl_display_roundtrip(d) < 0 || !w[0].configured || !w[1].configured ||
        w[0].serial == w[1].serial) return fail("missing independent configure events");

    if (bad_ack) {
        const struct wl_interface *iface = NULL;
        uint32_t object = 0;
        xdg_surface_ack_configure(w[0].xdg, w[1].serial);
        if (wl_display_roundtrip(d) < 0 &&
            wl_display_get_protocol_error(d, &iface, &object) == XDG_SURFACE_ERROR_INVALID_SERIAL &&
            iface == &xdg_surface_interface && object == wl_proxy_get_id((struct wl_proxy *)w[0].xdg))
            return fail("cross-window ack rejected");
        return fail("expected xdg_surface.invalid_serial");
    }

    int fd = memfd_create("xdgtest", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, 2 * BYTES)) return fail("cannot allocate shm");
    uint32_t *p = mmap(NULL, 2 * BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return fail("cannot map shm");
    struct wl_shm_pool *pool = wl_shm_create_pool(g.shm, fd, 2 * BYTES);
    close(fd);
    if (!pool) return fail("cannot create pool");
    for (int i = 0; i < 2; ++i) {
        xdg_surface_ack_configure(w[i].xdg, w[i].serial);
        w[i].buffer = wl_shm_pool_create_buffer(pool, i*BYTES, W, H, 4*W, WL_SHM_FORMAT_ARGB8888);
        if (!w[i].buffer || wl_buffer_add_listener(w[i].buffer, &buffers, &w[i]))
            return fail("cannot create buffer");
    }
    wl_shm_pool_destroy(pool);
    if (wl_display_roundtrip(d) < 0) return fail("pool or ack failed");
    for (int i = 0; i < 2; ++i) {
        paint(p + i*W*H, i);
        if (show(&w[i])) return fail("cannot submit frame");
    }
    if (wl_display_roundtrip(d) < 0) return fail("display disconnected");
    for (int i = 0; i < 2; ++i)
        if (!w[i].shown || !w[i].released || !w[i].entered)
            return fail("missing frame callback, buffer release or output enter");
    /* Reuse is legal as soon as both buffers have been released. */
    memset(p, 0, 2 * BYTES);
    if (munmap(p, 2 * BYTES)) return fail("cannot unmap shm");

    if (wait_enter("xdgtest: two windows. Press Enter to close Day.\n"))
        return fail("console unavailable");
    close_window(&w[1]);
    if (wl_display_roundtrip(d) < 0) return fail("closing Day failed");
    if (wait_enter("xdgtest: one window. Press Enter to close Night.\n"))
        return fail("console unavailable");
    close_window(&w[0]);
    xdg_wm_base_destroy(g.wm);
    wl_output_release(g.output);
    wl_shm_destroy(g.shm);
    wl_compositor_destroy(g.compositor);
    wl_registry_destroy(registry);
    return wl_display_roundtrip(d) < 0 ? fail("cleanup failed") : 0;
}

int main(int argc, char **argv)
{
    if (!getenv("WAYLAND_SOCKET") || argc > 2 || (argc == 2 && strcmp(argv[1], "--bad-ack")))
        return fail("usage: wlrun xdgtest [--bad-ack]");
    struct wl_display *d = wl_display_connect(NULL);
    if (!d) return fail("cannot connect to the display");
    int status = client(d, argc == 2);
    wl_display_disconnect(d);
    return status;
}
