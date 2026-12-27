/* SPDX-License-Identifier: GPL-2.0-only */
/* Software compositor for private Wayland clients on Usherb fbdev.
 * Basic xdg_toplevel windows stack in mapping order. Optional --gtk mode
 * adds a local seat and maximized software windows. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include "xdg-shell-server-protocol.h"
#include "desktop_surface.h"

enum { W = 800, H = 600, STRIDE = W * 4, BYTES = H * STRIDE, MAX_SURFACES = 32,
       MAX_CLIENTS = 12 };
static int gtk_mode;
static struct desktop_surface *desktop;
static int desktop_input = -1;
_Static_assert(sizeof desktop->pixels == BYTES, "desktop format");

struct surface {
    struct compositor *server;
    struct wl_resource *resource, *pending, *wm, *xdg, *top, *sub;
    struct surface *parent;
    int relative_x, relative_y, cursor, popup, popup_width, popup_height;
    struct wl_listener buffer_gone;
    struct wl_list frames, committed_frames, link, children, sibling;
    int desync, below, applied, move, next_x, next_y;
    int no_input, input_pending, input_empty, cached_input, cached_empty;
    int cached, cached_w, cached_h, cached_alpha, cached_dx, cached_dy;
    uint32_t *cached_pixels;
    int attached, role, configured, waiting, reconfigure, dying;
    uint32_t serial;
    int x, y, dx, dy, width, height, alpha;
    uint32_t *pixels;
};

struct peer {
    struct wl_listener gone;
    struct compositor *server;
    struct wl_client *client;
    struct clipboard *selection;
};

struct compositor {
    struct wl_display *display;
    struct peer peers[MAX_CLIENTS];
    pid_t session;
    struct wl_list stack, outputs;
    struct surface surfaces[MAX_SURFACES];
    int disconnected, failed, presented;
    uint32_t *front;
};

/* Wayland object ids are private to one connection. */
static int owns(struct wl_resource *r, struct surface *s)
{
    return s && !s->dying && wl_resource_get_client(r) == wl_resource_get_client(s->resource);
}

static void cursor(uint32_t *image);
static void input_focus(struct surface *s, int showing);

static void *framebuffer(void)
{
    if (desktop) return desktop->pixels;
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) return MAP_FAILED;
    struct fb_fix_screeninfo f;
    struct fb_var_screeninfo v;
    void *front = MAP_FAILED;
    if (!ioctl(fd, FBIOGET_FSCREENINFO, &f) && !ioctl(fd, FBIOGET_VSCREENINFO, &v) &&
        v.xres == W && v.yres == H && !v.xoffset && !v.yoffset &&
        v.bits_per_pixel == 32 && f.line_length == STRIDE && f.smem_len >= BYTES &&
        v.red.offset == 16 && v.green.offset == 8 && !v.blue.offset &&
        v.red.length == 8 && v.green.length == 8 && v.blue.length == 8)
        front = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return front;
}

/* Wayland ARGB8888 contains premultiplied components. */
static uint32_t over(uint32_t src, uint32_t dst)
{
    unsigned inv = 255 - (src >> 24);
    if (!inv) return src;
    if (inv == 255) return dst;
    uint32_t rgb = 0;
    for (int i = 0; i < 24; i += 8) {
        unsigned v = ((src >> i) & 255) + (((dst >> i) & 255) * inv + 127) / 255;
        rgb |= (v > 255 ? 255 : v) << i;
    }
    return rgb;
}

/* A parent may get its first buffer after its children, as in GTK. Keep
 * siblings with their own top-level regardless of attachment order. */
static int visible(struct surface *s)
{
    while (s && s->sub && s->pixels) s = s->parent;
    return s && s->pixels;
}

static void stack_tree(struct surface *s, struct wl_list *list)
{
    struct surface *child;
    wl_list_for_each(child, &s->children, sibling) {
        child->x = s->x + child->relative_x;
        child->y = s->y + child->relative_y;
        if (child->pixels && child->below) stack_tree(child, list);
    }
    wl_list_remove(&s->link);
    wl_list_insert(list->prev, &s->link);
    wl_list_for_each(child, &s->children, sibling)
        if (child->pixels && !child->below) stack_tree(child, list);
}

static void arrange(struct compositor *server)
{
    struct surface *root[MAX_SURFACES], *s;
    unsigned n = 0;
    wl_list_for_each(s, &server->stack, link)
        if (!s->sub) root[n++] = s;
    for (unsigned i = 0; i < n; ++i) stack_tree(root[i], &server->stack);
}

static void pointer_focus(void);

static void repaint(struct compositor *server)
{
    static uint32_t scratch[W * H];
    uint32_t *image = desktop ? desktop->pixels : scratch;
    if (desktop) desktop_begin(desktop);
    memset(image, 0, BYTES);
    struct surface *s;
    wl_list_for_each(s, &server->stack, link) {
        if (!visible(s)) continue;
        int left = s->x < 0 ? -s->x : 0;
        int right = W - s->x < s->width ? W - s->x : s->width;
        if (right <= left) continue;
        for (int j = s->y < 0 ? -s->y : 0; j < s->height && s->y + j < H; ++j) {
            uint32_t *row = image + (s->y + j) * W + (s->x + left);
            const uint32_t *src = s->pixels + j * s->width + left;
            if (!s->alpha) memcpy(row, src, (right-left) * 4);
            else for (int x = 0; x < right-left; ++x) row[x] = over(src[x], row[x]);
        }
    }
    if (desktop) desktop_end(desktop);
    else {
        if (gtk_mode) cursor(image);
        memcpy(server->front, image, BYTES);
    }
}

static void unmap(struct surface *s)
{
    s->configured = s->waiting = s->reconfigure = 0;
    if (!s->pixels) return;
    free(s->pixels);
    s->pixels = NULL;
    wl_list_remove(&s->link);
    input_focus(s, 0);
    if (!s->server->disconnected) {
        struct wl_resource *output;
        wl_resource_for_each(output, &s->server->outputs)
            if (owns(output, s)) wl_surface_send_leave(s->resource, output);
        repaint(s->server);
    }
}

/* libwayland checks the pool extent. Check each RGB row, and retain our own
 * copy before releasing the client's buffer. Closing a window may uncover
 * pixels that the client has long since overwritten in its shm pool. */
static int cache_buffer(struct surface *s)
{
    struct wl_shm_buffer *b = wl_shm_buffer_get(s->pending);
    if (!b) return -1;
    int w = wl_shm_buffer_get_width(b), h = wl_shm_buffer_get_height(b);
    int stride = wl_shm_buffer_get_stride(b);
    uint32_t format = wl_shm_buffer_get_format(b);
    if (w <= 0 || w > (gtk_mode ? 2048 : W) || h <= 0 || h > (gtk_mode ? 2048 : H) ||
        stride < w*4 || stride > INT_MAX/h ||
        (format != WL_SHM_FORMAT_XRGB8888 && format != WL_SHM_FORMAT_ARGB8888))
        return -1;

    /* GTK can attach a larger image including shadows. Read only the
       visible rectangle using the original buffer's row pitch. */
    if (w > W) w = W;
    if (h > H) h = H;
    uint32_t *copy = realloc(s->cached_pixels, w*h*4);
    if (!copy) return -1;
    s->cached_pixels = copy;
    wl_shm_buffer_begin_access(b);
    const unsigned char *src = wl_shm_buffer_get_data(b);
    for (int j = 0; j < h; ++j)
        memcpy(copy + j*w, src + (size_t)j*stride, w*4);
    wl_shm_buffer_end_access(b);
    s->cached_alpha = format == WL_SHM_FORMAT_ARGB8888;
    s->cached_w = w;
    s->cached_h = h;
    s->cached_dx = s->dx;
    s->cached_dy = s->dy;
    s->cached = 1;
    return 0;
}

static int present(struct surface *s)
{
    struct compositor *server = s->server;
    int w = s->cached_w, h = s->cached_h;
    long x = s->x, y = s->y;
    if (gtk_mode && s->parent) {
        x = s->parent->x + s->relative_x;
        y = s->parent->y + s->relative_y;
    } else if (gtk_mode && s->top) {
        x = (W - w) / 2;
        y = (H - h) / 2;
    } else if (!s->pixels && s->top) {
        int n = wl_list_length(&server->stack);
        x = 72 + 220 * (n % 3);
        y = 84 + 144 * (n % 4);
    }
    x += s->cached_dx;
    y += s->cached_dy;
    if (server->front == MAP_FAILED) server->front = framebuffer();
    if (server->front == MAP_FAILED) return -1;

    int first = !s->pixels;
    free(s->pixels);
    s->pixels = s->cached_pixels;
    s->cached_pixels = NULL;
    s->alpha = s->cached_alpha;
    s->x = x < 0 ? 0 : x > W-w ? W-w : x;
    s->y = y < 0 ? 0 : y > H-h ? H-h : y;
    s->width = w;
    s->height = h;
    if (first) {
        wl_list_insert(server->stack.prev, &s->link);
        struct wl_resource *output;
        wl_resource_for_each(output, &server->outputs)
            if (owns(output, s)) wl_surface_send_enter(s->resource, output);
    }
    if (first && s->top) input_focus(s, 1);
    return 0;
}

/* A pending attachment can be replaced, destroyed or explicitly detached
 * before commit. No release is sent for a buffer that was never consumed. */
static void forget_buffer(struct surface *s)
{
    if (s->pending) wl_list_remove(&s->buffer_gone.link);
    s->pending = NULL;
    s->attached = 0;
}

static void buffer_gone(struct wl_listener *listener, void *data)
{
    (void)data;
    struct surface *s = wl_container_of(listener, s, buffer_gone);
    forget_buffer(s);
}

static void attach(struct wl_client *client, struct wl_resource *surface,
                   struct wl_resource *buffer, int32_t x, int32_t y)
{
    (void)client;
    struct surface *s = wl_resource_get_user_data(surface);
    if (buffer && s->xdg && !s->configured && !s->waiting) {
        wl_resource_post_error(s->xdg, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                               "buffer attached before initial configure");
        return;
    }
    forget_buffer(s);
    s->pending = buffer;
    s->attached = 1;
    s->dx = x;
    s->dy = y;
    if (buffer) wl_resource_add_destroy_listener(buffer, &s->buffer_gone);
}

static void unlink_resource(struct wl_resource *frame)
{
    wl_list_remove(wl_resource_get_link(frame));
}

static void frame(struct wl_client *client, struct wl_resource *surface, uint32_t id)
{
    struct surface *s = wl_resource_get_user_data(surface);
    struct wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, id);
    if (!cb) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(cb, NULL, NULL, unlink_resource);
    wl_list_insert(s->frames.prev, wl_resource_get_link(cb));
}

/* Let the client choose its initial size. Keep only one configure serial
 * outstanding per surface, coalescing any further state requests. */
static void configure(struct surface *s)
{
    if (s->waiting) {
        s->reconfigure = 1;
        return;
    }
    struct wl_array states = {0};
    s->serial = wl_display_next_serial(s->server->display);
    s->waiting = 1;
    if (s->popup) {
        xdg_popup_send_configure(s->top, s->relative_x, s->relative_y,
                                 s->popup_width, s->popup_height);
    } else if (gtk_mode && (!desktop || s->server->session)) {
        /* Only the GTK session asks clients to maximize. A direct desktop
         * socket uses the same seat but the Qt client chooses its size. */
        uint32_t flags[] = { XDG_TOPLEVEL_STATE_MAXIMIZED, XDG_TOPLEVEL_STATE_ACTIVATED };
        states.data = flags;
        states.size = sizeof flags;
        xdg_toplevel_send_configure(s->top, W, H, &states);
    } else xdg_toplevel_send_configure(s->top, 0, 0, &states);
    xdg_surface_send_configure(s->xdg, s->serial);
}

static int synchronized_child(struct surface *s)
{
    for (; s && s->sub; s = s->parent)
        if (!s->desync) return 1;
    return 0;
}

/* Sync children publish their cached buffer with their parent. A frame
 * request is eligible only after a commit on its own surface. */
static int apply_tree(struct surface *s, int inherited)
{
    if (s->cached_input) {
        s->no_input = s->cached_empty;
        s->cached_input = 0;
    }
    if (s->cached) {
        if (s->cached < 0) unmap(s);
        else if (present(s)) return -1;
        s->cached = 0;
    }
    s->applied = 1;
    struct surface *c;
    wl_list_for_each(c, &s->children, sibling) {
        if (c->move) {
            c->relative_x = c->next_x;
            c->relative_y = c->next_y;
            c->move = 0;
        }
        if ((inherited || !c->desync) && apply_tree(c, 1)) return -1;
    }
    return 0;
}

static void publish(struct surface *s, struct wl_client *client)
{
    struct compositor *server = s->server;
    if (apply_tree(s, 0)) {
        server->failed = 1;
        wl_client_post_implementation_error(client, "framebuffer unavailable");
        return;
    }
    if (gtk_mode) {
        arrange(server);
        pointer_focus();
    }
    if (server->front != MAP_FAILED && !s->cursor) repaint(server);
    if (s->pixels && (s->top || !gtk_mode)) {
        if (gtk_mode && !server->presented)
            fprintf(stderr, "Usherb Wayland: first frame %dx%d\n", s->width, s->height);
        server->presented = 1;
    }
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t ms = now.tv_sec * 1000 + now.tv_nsec / 1000000;
    for (unsigned i = 0; i < MAX_SURFACES; ++i) {
        struct surface *c = &server->surfaces[i];
        if (!c->applied || !c->resource || c->dying) continue;
        c->applied = 0;
        if (!c->pixels && !c->cursor) continue;
        while (!wl_list_empty(&c->committed_frames)) {
            struct wl_resource *cb = wl_resource_from_link(c->committed_frames.next);
            wl_callback_send_done(cb, ms);
            wl_resource_destroy(cb);
        }
    }
}

static void commit(struct wl_client *client, struct wl_resource *surface)
{
    struct surface *s = wl_resource_get_user_data(surface);
    if (s->xdg && !s->top) {
        wl_resource_post_error(s->xdg, XDG_SURFACE_ERROR_NOT_CONSTRUCTED,
                               "missing xdg_toplevel");
        return;
    }
    if (s->role && !s->xdg && s->pending) {
        wl_resource_post_error(surface, WL_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
                               "destroyed xdg role");
        return;
    }
    if (s->top && !s->configured) {
        if (s->pending) {
            wl_resource_post_error(s->xdg, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                                   "ack_configure required before first buffer commit");
            return;
        }
        if (!s->waiting) configure(s);
        forget_buffer(s);
        return;
    }
    if (s->pending) {
        if (!s->cursor && cache_buffer(s)) {
            s->server->failed = 1;
            wl_client_post_implementation_error(client, "expected a fitting RGB32 shm buffer");
            return;
        }
        wl_buffer_send_release(s->pending);
    } else if (s->attached) {
        free(s->cached_pixels);
        s->cached_pixels = NULL;
        s->cached = -1;
    }
    forget_buffer(s);
    if (s->input_pending) {
        s->cached_input = 1;
        s->cached_empty = s->input_empty;
        s->input_pending = 0;
    }
    wl_list_insert_list(s->committed_frames.prev, &s->frames);
    wl_list_init(&s->frames);
    if (!synchronized_child(s)) publish(s, client);
}

static void drop_surface(struct wl_resource *surface)
{
    struct surface *s = wl_resource_get_user_data(surface);
    forget_buffer(s);
    unmap(s);
    free(s->cached_pixels);
    s->cached_pixels = NULL;
    if (s->sub) {
        wl_list_remove(&s->sibling);
        wl_resource_set_user_data(s->sub, NULL);
    }
    for (unsigned i = 0; i < MAX_SURFACES; ++i) {
        struct surface *child = &s->server->surfaces[i];
        if (child->parent == s) {
            if (child->sub) {
                wl_list_remove(&child->sibling);
                wl_list_init(&child->sibling);
            }
            child->parent = NULL;
        }
    }
    s->resource = NULL;
    s->wm = s->xdg = s->top = s->sub = NULL;
    /* The slot and its frame list stay alive during arbitrary-order
     * destruction by libwayland on disconnect. */
    if (!s->dying && !s->server->disconnected) {
        while (!wl_list_empty(&s->frames))
            wl_resource_destroy(wl_resource_from_link(s->frames.next));
        while (!wl_list_empty(&s->committed_frames))
            wl_resource_destroy(wl_resource_from_link(s->committed_frames.next));
    }
}

static void destroy_surface(struct wl_client *client, struct wl_resource *surface)
{
    (void)client;
    struct surface *s = wl_resource_get_user_data(surface);
    if (s->xdg) {
        wl_resource_post_error(surface, WL_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
                               "destroy xdg_surface before wl_surface");
        return;
    }
    unmap(s);
    wl_resource_destroy(surface);
}

static void destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

/* Whole-buffer repaint and rectangular input areas. */
static void rectangle(struct wl_client *client, struct wl_resource *resource,
                      int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;
}

static void object_hint(struct wl_client *client, struct wl_resource *surface,
                        struct wl_resource *region)
{
    (void)client; (void)surface; (void)region;
}

/* A child can request pass-through pointer input with an empty region.
 * Copy that property at request time since GTK destroys the region early.
 * Nonempty regions still use rectangular surface hit testing. */
static void add_region(struct wl_client *client, struct wl_resource *r,
                       int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)client; (void)x; (void)y;
    if (w > 0 && h > 0) wl_resource_set_user_data(r, r);
}

static void input_region(struct wl_client *client, struct wl_resource *surface,
                         struct wl_resource *region)
{
    (void)client;
    struct surface *s = wl_resource_get_user_data(surface);
    s->input_pending = 1;
    s->input_empty = region && !wl_resource_get_user_data(region);
}

static void create_region(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    (void)resource;
    static const struct wl_region_interface impl = {
        .destroy = destroy, .add = add_region, .subtract = rectangle
    };
    struct wl_resource *r = wl_resource_create(client, &wl_region_interface, 1, id);
    if (r) wl_resource_set_implementation(r, &impl, NULL, NULL);
    else wl_client_post_no_memory(client);
}

static void transform(struct wl_client *client, struct wl_resource *surface, int32_t value)
{
    (void)surface;
    if (value != WL_OUTPUT_TRANSFORM_NORMAL)
        wl_client_post_implementation_error(client, "only normal buffer transform supported");
}

static void scale(struct wl_client *client, struct wl_resource *surface, int32_t value)
{
    (void)surface;
    if (value != 1)
        wl_client_post_implementation_error(client, "only unit buffer scale supported");
}

static void create_surface(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    static const struct wl_surface_interface impl = {
        .destroy = destroy_surface, .attach = attach, .damage = rectangle, .frame = frame,
        .set_opaque_region = object_hint, .set_input_region = input_region, .commit = commit,
        .set_buffer_transform = transform, .set_buffer_scale = scale, .damage_buffer = rectangle
    };
    struct compositor *server = wl_resource_get_user_data(resource);
    for (int i = 0; i < (gtk_mode ? MAX_SURFACES : 8); ++i) {
        struct surface *s = &server->surfaces[i];
        if (s->resource) continue;
        *s = (struct surface){ .server = server };
        wl_list_init(&s->frames);
        wl_list_init(&s->committed_frames);
        wl_list_init(&s->children);
        wl_list_init(&s->sibling);
        s->buffer_gone.notify = buffer_gone;
        s->resource = wl_resource_create(client, &wl_surface_interface,
                                         wl_resource_get_version(resource), id);
        if (s->resource)
            wl_resource_set_implementation(s->resource, &impl, s, drop_surface);
        else wl_client_post_no_memory(client);
        return;
    }
    wl_client_post_implementation_error(client, "surface limit exceeded");
}

static void bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct wl_compositor_interface impl = {
        .create_surface = create_surface, .create_region = create_region
    };
    struct wl_resource *r = wl_resource_create(client, &wl_compositor_interface, version, id);
    if (r) wl_resource_set_implementation(r, &impl, data, NULL);
    else wl_client_post_no_memory(client);
}

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct wl_output_interface impl = { .release = destroy };
    struct compositor *server = data;
    struct wl_resource *r = wl_resource_create(client, &wl_output_interface, version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &impl, server, unlink_resource);
    wl_list_insert(&server->outputs, wl_resource_get_link(r));
    wl_output_send_geometry(r, 0, 0, 212, 159, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "Usherb", "fb0", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, W, H, 60000);
    if (version >= 2) {
        wl_output_send_scale(r, 1);
        wl_output_send_done(r);
    }
    struct surface *s;
    wl_list_for_each(s, &server->stack, link)
        if (owns(r, s)) wl_surface_send_enter(s->resource, r);
}

/* xdg-shell v1. This compositor keeps windows in their ordinary state.
 * Metadata, interactive actions and size hints do not change the layout. */
static void metadata(struct wl_client *c, struct wl_resource *r, const char *text)
{
    (void)c; (void)r;
    /* Only emit fixed test markers. Don't log browsing history, URLs or
       arbitrary strings from the display client. */
    if (!getenv("USHERB_WEB_TEST") || !text) return;
    if (strstr(text, "Example Domain"))
        fputs("Wayland saw the Example Domain title\n", stderr);
    if (strstr(text, "The Linux Kernel Archives"))
        fputs("Wayland saw the Kernel Archives title\n", stderr);
}

static void size_hint(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{
    (void)c;
    if (w < 0 || h < 0)
        wl_resource_post_error(r, XDG_TOPLEVEL_ERROR_INVALID_SIZE, "negative size hint");
}

static void menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                 uint32_t serial, int32_t x, int32_t y)
{
    (void)c; (void)r; (void)seat; (void)serial; (void)x; (void)y;
}

static void move(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                 uint32_t serial)
{
    (void)c; (void)r; (void)seat; (void)serial;
}

static void resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                   uint32_t serial, uint32_t edges)
{
    (void)c; (void)r; (void)seat; (void)serial; (void)edges;
}

static void request_state(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (s->configured || s->waiting) configure(s);
}

static void fullscreen(struct wl_client *c, struct wl_resource *r, struct wl_resource *output)
{
    (void)output;
    request_state(c, r);
}

static void destroy_top(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    unmap(s);
    forget_buffer(s);
    s->top = NULL;
    s->popup = 0;
    s->parent = NULL;
    wl_resource_destroy(r);
}

static void get_toplevel(struct wl_client *client, struct wl_resource *r, uint32_t id)
{
    static const struct xdg_toplevel_interface impl = {
        .destroy = destroy_top, .set_parent = object_hint,
        .set_title = metadata, .set_app_id = metadata,
        .show_window_menu = menu, .move = move, .resize = resize,
        .set_max_size = size_hint, .set_min_size = size_hint,
        .set_maximized = request_state, .unset_maximized = request_state,
        .set_fullscreen = fullscreen, .unset_fullscreen = request_state,
        .set_minimized = request_state
    };
    struct surface *s = wl_resource_get_user_data(r);
    if (s->top) {
        wl_resource_post_error(r, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "duplicate role");
        return;
    }
    s->role = 1;
    s->top = wl_resource_create(client, &xdg_toplevel_interface, 1, id);
    if (s->top) wl_resource_set_implementation(s->top, &impl, s, NULL);
    else wl_client_post_no_memory(client);
}

#include "wlgtk.inc"

static void get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id,
                      struct wl_resource *parent, struct wl_resource *positioner)
{
    if (gtk_mode) gtk_popup(c, r, id, parent, positioner);
    else wl_client_post_implementation_error(c, "xdg_popup is not supported");
}

static void geometry(struct wl_client *c, struct wl_resource *r, int32_t x,
                     int32_t y, int32_t width, int32_t height)
{
    (void)c; (void)x; (void)y;
    if (width <= 0 || height <= 0)
        wl_resource_post_error(r, XDG_SURFACE_ERROR_INVALID_SIZE, "invalid window geometry");
}

static void ack_configure(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (!s->waiting || serial != s->serial) {
        wl_resource_post_error(r, XDG_SURFACE_ERROR_INVALID_SERIAL, "unexpected ack_configure");
        return;
    }
    s->configured = 1;
    s->waiting = 0;
    if (s->reconfigure) {
        s->reconfigure = 0;
        configure(s);
    }
}

static void destroy_xdg(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (s->top) {
        wl_resource_post_error(r, XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
                               "destroy xdg_toplevel before xdg_surface");
        return;
    }
    s->xdg = s->wm = NULL;
    wl_resource_destroy(r);
}

static void get_xdg_surface(struct wl_client *client, struct wl_resource *wm,
                            uint32_t id, struct wl_resource *surface)
{
    static const struct xdg_surface_interface impl = {
        .destroy = destroy_xdg, .get_toplevel = get_toplevel, .get_popup = get_popup,
        .set_window_geometry = geometry, .ack_configure = ack_configure
    };
    struct surface *s = wl_resource_get_user_data(surface);
    if (s->xdg || s->pending || s->pixels || s->cursor || s->sub) {
        wl_resource_post_error(wm, XDG_WM_BASE_ERROR_ROLE, "surface already in use");
        return;
    }
    s->wm = wm;
    s->xdg = wl_resource_create(client, &xdg_surface_interface, 1, id);
    if (s->xdg) wl_resource_set_implementation(s->xdg, &impl, s, NULL);
    else wl_client_post_no_memory(client);
}

static void positioner(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    (void)r;
    if (gtk_mode) gtk_positioner(c, id);
    else wl_client_post_implementation_error(c, "xdg_positioner is not supported");
}

static void pong(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{
    (void)c; (void)r; (void)serial;
}

static void destroy_wm(struct wl_client *client, struct wl_resource *wm)
{
    struct compositor *server = wl_resource_get_user_data(wm);
    for (int i = 0; i < MAX_SURFACES; ++i) {
        if (server->surfaces[i].wm == wm) {
            wl_resource_post_error(wm, XDG_WM_BASE_ERROR_DEFUNCT_SURFACES,
                                   "xdg_surface still alive");
            return;
        }
    }
    destroy(client, wm);
}

static void bind_wm(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct xdg_wm_base_interface impl = {
        .destroy = destroy_wm, .create_positioner = positioner,
        .get_xdg_surface = get_xdg_surface, .pong = pong
    };
    struct wl_resource *r = wl_resource_create(client, &xdg_wm_base_interface, version, id);
    if (r) wl_resource_set_implementation(r, &impl, data, NULL);
    else wl_client_post_no_memory(client);
}

static void client_gone(struct wl_listener *listener, void *data)
{
    struct peer *p = wl_container_of(listener, p, gone);
    struct compositor *s = p->server;
    /* This notification precedes libwayland's arbitrary-order destruction
     * of every resource. Never send new events to this connection or destroy
     * a second resource in its object map while that traversal is active. */
    for (unsigned i = 0; i < MAX_SURFACES; ++i) {
        struct surface *w = &s->surfaces[i];
        if (w->resource && wl_resource_get_client(w->resource) == data)
            w->dying = 1;
    }
    p->client = NULL;
    p->selection = NULL;
    if (!s->session) s->disconnected = 1;
}

static int add_client(struct compositor *s, int fd)
{
    for (unsigned i = 0; i < MAX_CLIENTS; ++i) {
        struct peer *p = &s->peers[i];
        if (p->client) continue;
        p->client = wl_client_create(s->display, fd);
        if (!p->client) return -1;
        p->server = s;
        p->gone.notify = client_gone;
        wl_client_add_destroy_listener(p->client, &p->gone);
        return 0;
    }
    errno = ENOSPC;
    return -1;
}

/* Level-triggered, one connection per dispatch. Probing a display and
 * hanging up without any requests is normal for the Firefox Wayland proxy. */
static int accept_peer(int fd, uint32_t mask, void *data)
{
    (void)mask;
    struct compositor *s = data;
    int conn = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (conn < 0) {
        if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED) {
            perror("wlserver: accept");
            s->failed = s->disconnected = 1;
        }
        return 0;
    }
    struct ucred peer;
    socklen_t len = sizeof peer;
    if (getsockopt(conn, SOL_SOCKET, SO_PEERCRED, &peer, &len) ||
        len != sizeof peer || peer.uid != geteuid() || peer.pid <= 0 ||
        getsid(peer.pid) != s->session) {
        close(conn);
        return 0;
    }
    if (add_client(s, conn)) {
        perror("wlserver: cannot add client");
        close(conn);
    }
    return 0;
}

static int launcher_done(int fd, uint32_t mask, void *data)
{
    (void)fd; (void)mask;
    struct compositor *s = data;
    s->disconnected = 1;
    return 0;
}

static int serve(struct wl_display *display, int fd, int listener)
{
    struct compositor s = { .display = display, .front = MAP_FAILED };
    wl_list_init(&s.stack);
    wl_list_init(&s.outputs);
    if (!wl_global_create(display, &wl_compositor_interface, 4, &s, bind_compositor) ||
        !wl_global_create(display, &wl_output_interface, 3, &s, bind_output) ||
        !wl_global_create(display, &xdg_wm_base_interface, 1, &s, bind_wm) ||
        wl_display_init_shm(display) < 0) {
        fprintf(stderr, "wlserver: cannot advertise display globals\n");
        return 1;
    }
    if (gtk_mode && desktop_attach(&desktop, &desktop_input) < 0) {
        fputs("wlserver: invalid desktop channel\n", stderr);
        return 1;
    }
    if (gtk_mode && gtk_init_seat(&s) < 0) return 1;
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    struct wl_event_source *control = NULL, *incoming = NULL;
    if (listener >= 0) {
        /* Only the launcher has the other endpoint. It sends its child's
         * session id once, then closes the stream when the program exits. */
        ssize_t n;
        do n = recv(fd, &s.session, sizeof s.session, MSG_WAITALL);
        while (n < 0 && errno == EINTR);
        if (n != (ssize_t)sizeof s.session || s.session <= 1) return 1;
        control = wl_event_loop_add_fd(loop, fd, WL_EVENT_READABLE, launcher_done, &s);
        incoming = wl_event_loop_add_fd(loop, listener, WL_EVENT_READABLE, accept_peer, &s);
        if (!control || !incoming) {
            perror("wlserver: cannot watch listener");
            s.failed = s.disconnected = 1;
        }
    } else if (add_client(&s, fd)) {
        perror("wlserver: cannot add client");
        return 1;
    }
    while (!s.disconnected) {
        wl_display_flush_clients(display);
        if (s.disconnected) break;
        if (wl_event_loop_dispatch(loop, -1) < 0 && errno != EINTR) {
            perror("wlserver: event loop");
            s.failed = 1;
            break;
        }
    }
    if (incoming) wl_event_source_remove(incoming);
    if (control) wl_event_source_remove(control);
    s.disconnected = 1;
    wl_display_destroy_clients(display);
    if (desktop) munmap(desktop, sizeof *desktop);
    else if (s.front != MAP_FAILED && munmap(s.front, BYTES)) s.failed = 1;
    return s.failed || !s.presented;
}

static int parse_fd(const char *arg)
{
    char *end;
    long fd = strtol(arg, &end, 10);
    if (fd < 3 || fd > INT_MAX || *end || fcntl(fd, F_GETFD) < 0) return -1;
    return (int)fd;
}

int main(int argc, char **argv)
{
    gtk_mode = (argc == 3 || argc == 4) && !strcmp(argv[2], "--gtk");
    int fd = argc == 2 || gtk_mode ? parse_fd(argv[1]) : -1;
    int listener = gtk_mode && argc == 4 ? parse_fd(argv[3]) : -1;
    if (fd < 0 || (argc == 4 && (listener < 0 || listener == fd))) {
        fprintf(stderr, "Usage: wlserver CONNECTED_FD [--gtk] | CONTROL_FD --gtk LISTEN_FD\n");
        return 2;
    }
    struct wl_display *display = wl_display_create();
    if (!display) {
        perror("wlserver: cannot create display");
        return 1;
    }
    seat.fd[0] = seat.fd[1] = seat.keymap = -1;
    int result = serve(display, fd, listener);
    if (gtk_mode) gtk_shutdown();
    wl_display_destroy(display);
    return result;
}

