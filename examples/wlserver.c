/* SPDX-License-Identifier: GPL-2.0-only */
/* A single-client, single-surface Wayland compositor for Usherb's fbdev.
 * Pass one connected AF_UNIX stream fd inherited through exec. No named
 * socket, XDG shell or input seat is required for this core protocol demo. */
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
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

enum { W = 800, H = 600, STRIDE = W * 4, BYTES = H * STRIDE };

struct compositor {
    struct wl_resource *surface, *pending;
    struct wl_listener buffer_gone, client_gone;
    struct wl_list frames;
    int attached, disconnected, failed, presented;
    int x, y, dx, dy;
    uint32_t *front;
};

static void *framebuffer(void)
{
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

/* libwayland validates the pool offset and the stride * height extent.
 * Enforce four bytes per pixel and check the destination bounds before
 * computing any address. Both formats copy as RGB over a black background. */
static int present(struct compositor *s)
{
    struct wl_shm_buffer *b = wl_shm_buffer_get(s->pending);
    if (!b) return -1;
    int w = wl_shm_buffer_get_width(b), h = wl_shm_buffer_get_height(b);
    int stride = wl_shm_buffer_get_stride(b);
    uint32_t format = wl_shm_buffer_get_format(b);
    long x = (long)s->x + s->dx, y = (long)s->y + s->dy;
    if (w <= 0 || w > W || h <= 0 || h > H || stride < w*4 || stride > INT_MAX/h ||
        x < 0 || x > W-w || y < 0 || y > H-h ||
        (format != WL_SHM_FORMAT_XRGB8888 && format != WL_SHM_FORMAT_ARGB8888))
        return -1;

    if (s->front == MAP_FAILED) s->front = framebuffer();
    if (s->front == MAP_FAILED) return -1;
    if (w < W || h < H) memset(s->front, 0, BYTES);
    wl_shm_buffer_begin_access(b);
    const unsigned char *src = wl_shm_buffer_get_data(b);
    for (int j = 0; j < h; ++j)
        memcpy(s->front + (y+j)*W+x, src + (size_t)j*stride, w*4);
    wl_shm_buffer_end_access(b);
    s->x = x;
    s->y = y;
    s->presented = 1;
    return 0;
}

/* A pending attachment can be replaced, destroyed or explicitly detached
 * before commit. No release is sent for a buffer that was never consumed. */
static void forget_buffer(struct compositor *s)
{
    if (s->pending) wl_list_remove(&s->buffer_gone.link);
    s->pending = NULL;
    s->attached = 0;
}

static void buffer_gone(struct wl_listener *listener, void *data)
{
    (void)data;
    struct compositor *s = wl_container_of(listener, s, buffer_gone);
    forget_buffer(s);
}

static void attach(struct wl_client *client, struct wl_resource *surface,
                   struct wl_resource *buffer, int32_t x, int32_t y)
{
    (void)client;
    struct compositor *s = wl_resource_get_user_data(surface);
    forget_buffer(s);
    s->pending = buffer;
    s->attached = 1;
    s->dx = x;
    s->dy = y;
    if (buffer) wl_resource_add_destroy_listener(buffer, &s->buffer_gone);
}

static void remove_frame(struct wl_resource *frame)
{
    wl_list_remove(wl_resource_get_link(frame));
}

static void frame(struct wl_client *client, struct wl_resource *surface, uint32_t id)
{
    struct compositor *s = wl_resource_get_user_data(surface);
    struct wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, id);
    if (!cb) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(cb, NULL, NULL, remove_frame);
    wl_list_insert(s->frames.prev, wl_resource_get_link(cb));
}

static void commit(struct wl_client *client, struct wl_resource *surface)
{
    struct compositor *s = wl_resource_get_user_data(surface);
    if (s->pending) {
        if (present(s)) {
            s->failed = 1;
            wl_client_post_implementation_error(client, "expected a fitting RGB32 shm buffer and fb0");
            return;
        }
        wl_buffer_send_release(s->pending);
    } else if (s->attached && s->front != MAP_FAILED) {
        memset(s->front, 0, BYTES);
    }
    forget_buffer(s);

    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t ms = now.tv_sec * 1000 + now.tv_nsec / 1000000;
    while (!wl_list_empty(&s->frames)) {
        struct wl_resource *cb = wl_resource_from_link(s->frames.next);
        wl_callback_send_done(cb, ms);
        wl_resource_destroy(cb);
    }
}

static void drop_surface(struct wl_resource *surface)
{
    struct compositor *s = wl_resource_get_user_data(surface);
    forget_buffer(s);
    s->surface = NULL;
    s->x = s->y = 0;
    /* During disconnect libwayland is already destroying all resources. */
    if (!s->disconnected) {
        while (!wl_list_empty(&s->frames))
            wl_resource_destroy(wl_resource_from_link(s->frames.next));
        if (s->front != MAP_FAILED) memset(s->front, 0, BYTES);
    }
}

static void destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

/* This server repaints the whole buffer. It neither culls surfaces nor
 * routes input, so damage and region hints need no retained geometry. */
static void rectangle(struct wl_client *client, struct wl_resource *resource,
                      int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;
}

static void region_hint(struct wl_client *client, struct wl_resource *surface,
                        struct wl_resource *region)
{
    (void)client; (void)surface; (void)region;
}

static void create_region(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    (void)resource;
    static const struct wl_region_interface impl = {
        .destroy = destroy, .add = rectangle, .subtract = rectangle
    };
    struct wl_resource *r = wl_resource_create(client, &wl_region_interface, 1, id);
    if (r) wl_resource_set_implementation(r, &impl, NULL, NULL);
    else wl_client_post_no_memory(client);
}

static void create_surface(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    static const struct wl_surface_interface impl = {
        .destroy = destroy, .attach = attach, .damage = rectangle, .frame = frame,
        .set_opaque_region = region_hint, .set_input_region = region_hint, .commit = commit
    };
    struct compositor *s = wl_resource_get_user_data(resource);
    if (s->surface) {
        s->failed = 1;
        wl_client_post_implementation_error(client, "only one simultaneous surface supported");
        return;
    }
    s->surface = wl_resource_create(client, &wl_surface_interface, 1, id);
    if (s->surface) wl_resource_set_implementation(s->surface, &impl, s, drop_surface);
    else wl_client_post_no_memory(client);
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

static void client_gone(struct wl_listener *listener, void *data)
{
    (void)data;
    struct compositor *s = wl_container_of(listener, s, client_gone);
    s->disconnected = 1;
}

static int serve(struct wl_display *display, int fd)
{
    struct compositor s = { .front = MAP_FAILED };
    s.buffer_gone.notify = buffer_gone;
    s.client_gone.notify = client_gone;
    wl_list_init(&s.frames);
    if (!wl_global_create(display, &wl_compositor_interface, 1, &s, bind_compositor) ||
        wl_display_init_shm(display) < 0) {
        fprintf(stderr, "wlserver: cannot advertise compositor and shared memory\n");
        return 1;
    }
    struct wl_client *client = wl_client_create(display, fd);
    if (!client) {
        perror("wlserver: cannot add client");
        return 1;
    }
    wl_client_add_destroy_listener(client, &s.client_gone);
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    while (!s.disconnected) {
        wl_display_flush_clients(display);
        if (s.disconnected) break;
        if (wl_event_loop_dispatch(loop, -1) < 0 && errno != EINTR) {
            perror("wlserver: event loop");
            s.failed = 1;
            break;
        }
    }
    wl_display_destroy_clients(display);
    if (s.front != MAP_FAILED && munmap(s.front, BYTES)) s.failed = 1;
    return s.failed || !s.presented;
}

int main(int argc, char **argv)
{
    char *end = NULL;
    long fd = argc == 2 ? strtol(argv[1], &end, 10) : -1;
    if (fd < 3 || fd > INT_MAX || *end || fcntl(fd, F_GETFD) < 0) {
        fprintf(stderr, "Usage: wlserver CONNECTED_FD\n");
        return 2;
    }
    struct wl_display *display = wl_display_create();
    if (!display) {
        perror("wlserver: cannot create display");
        return 1;
    }
    int result = serve(display, fd);
    wl_display_destroy(display);
    return result;
}
