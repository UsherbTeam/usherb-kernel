/* SPDX-License-Identifier: GPL-2.0-only */
/* Single-client Wayland demonstration for Usherb. Launch a private
 * wlserver process and use the distribution's libwayland-client here.
 * Only the compositor has access to the framebuffer mapping. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wmfont.h"

enum { W = 800, H = 600, STRIDE = W * 4, BYTES = H * STRIDE };

static int fail(const char *reason)
{
    fprintf(stderr, "wltest: %s\n", reason);
    return 1;
}

/* The client paints an original landscape directly into the shared buffer. */
static uint32_t blend(uint32_t a, uint32_t b, int t, int span)
{
    uint32_t result = 0;
    for (int i = 0; i < 24; i += 8)
        result |= ((((a >> i) & 255) * (span - t) + ((b >> i) & 255) * t) / span) << i;
    return result;
}

static void label(uint32_t *p, int x, int y, const char *s, int scale, uint32_t color)
{
    for (; *s && x + 5*scale <= W; ++s, x += 6*scale)
        for (int j = 0; j < 7*scale && y+j < H; ++j) {
            unsigned bits = glyph_row(*s, j/scale);
            for (int i = 0; i < 5*scale; ++i)
                if (bits & (16u >> (i/scale))) p[(y+j)*W+x+i] = color;
        }
}

static void paint(uint32_t *p)
{
    enum { SUN_X = 570, SUN_Y = 238, RADIUS = 106, WATER = 374, FOOT = 528 };
    /* Far and near silhouettes, sampled at 40-pixel intervals. */
    static const int ridge[][21] = {
        {282,251,277,236,262,255,288,280,244,298,277,314,303,329,309,324,286,302,263,280,237},
        {242,268,254,293,276,310,323,294,310,327,315,351,327,347,340,330,343,312,300,322,277},
        {289,305,335,316,348,339,359,338,355,362,363,370,358,368,377,354,360,349,342,318,324}
    };
    static const uint32_t shade[] = {0x81548d, 0x423e78, 0x1d254e};
    for (int y = 0; y < WATER; ++y) {
        uint32_t sky = y < 175 ? blend(0x101832, 0x544787, y, 175)
                               : blend(0x544787, 0xff9d93, y-175, WATER-175);
        for (int x = 0; x < W; ++x) {
            int dx = x-SUN_X, dy = y-SUN_Y, d = dx*dx + dy*dy;
            uint32_t color = sky;
            if (d < 245*245) color = blend(sky, 0xff886e, 245*245-d, 97000);
            if (d < RADIUS*RADIUS && (dy < 0 || dy%16 > dy/22))
                color = blend(0xfff6bf, 0xff927e, dy+RADIUS, 2*RADIUS);
            p[y*W+x] = color;
        }
    }
    for (int k = 1; k < 104; ++k) {
        int x = (k*379 + 71) % (W-6) + 3;
        int y = (k*k*53 + k*11) % 206 + 3;
        if ((x < 350 && y < 166) || (x > 450 && x < 690 && y > 115)) continue;
        int j = y*W+x;
        p[j] = 0xffe6c6;
        if (!(k % 9)) p[j-W] = p[j+W] = p[j-1] = p[j+1] = 0xb69bc4;
    }
    for (int layer = 0; layer < 3; ++layer) {
        for (int x = 0; x < W; ++x) {
            int i = x/40, f = x%40;
            int y = (ridge[layer][i]*(40-f) + ridge[layer][i+1]*f)/40;
            for (; y < WATER; ++y) p[y*W+x] = shade[layer];
        }
    }
    for (int y = WATER; y < FOOT; ++y) {
        int depth = y-WATER;
        uint32_t water = blend(0x766ba1, 0x182548, depth, FOOT-WATER);
        uint32_t light = blend(0xffcb91, 0xd275a2, depth, FOOT-WATER);
        int center = SUN_X + (depth*59 % 47) - 23;
        int radius = 94 - depth/2 + depth*13 % 25;
        for (int x = 0; x < W; ++x) {
            int ripple = ((x + 17*y)/(17 + depth/8) * 47 + y*139) % 67;
            uint32_t color = ripple < 5 ? blend(water, 0xb89bd5, 1, 5) : water;
            if (x > center-radius && x < center+radius && depth%7 < 3 && ripple > 7)
                color = light;
            p[y*W+x] = color;
        }
    }
    for (int i = W*FOOT; i < W*H; ++i) p[i] = 0x0e172c;
    for (int y = 42; y < 66; ++y) {
        for (int x = 42; x < 50; ++x) p[y*W+x] = 0x59e5bd;
        if (y >= 50) for (int x = 54; x < 62; ++x) p[y*W+x] = 0xffae72;
    }
    label(p, 78, 47, "USHERB", 2, 0xcddaf1);
    label(p, 42, 94, "WAYLAND", 7, 0xfff7e4);
    label(p, 42, 557, "WL SHM  /  800 X 600", 2, 0x82e0cd);
    label(p, 592, 557, "ENTER TO EXIT", 2, 0xffdfb8);
}

/* Client: discover the two globals through the registry. Request v1 only. */
struct globals {
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    int xrgb;
};

static void format(void *data, struct wl_shm *shm, uint32_t value)
{
    (void)shm;
    if (value == WL_SHM_FORMAT_XRGB8888) ((struct globals *)data)->xrgb = 1;
}

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version)
{
    static const struct wl_shm_listener formats = { .format = format };
    struct globals *g = data;
    if (!version) return;
    if (!strcmp(interface, "wl_compositor"))
        g->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
    if (!strcmp(interface, "wl_shm")) {
        g->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
        if (g->shm) wl_shm_add_listener(g->shm, &formats, g);
    }
}

static void released(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    *(int *)data = 1;
}

static void frame_done(void *data, struct wl_callback *frame, uint32_t time)
{
    (void)time;
    *(int *)data = 1;
    wl_callback_destroy(frame);
}

static int client(struct wl_display *d)
{
    static const struct wl_registry_listener registry_events = { .global = global };
    static const struct wl_buffer_listener buffer_events = { .release = released };
    static const struct wl_callback_listener frame_events = { .done = frame_done };
    struct globals g = {0};
    struct wl_registry *registry = wl_display_get_registry(d);
    if (!registry || wl_registry_add_listener(registry, &registry_events, &g) ||
        wl_display_roundtrip(d) < 0 || !g.compositor || !g.shm ||
        wl_display_roundtrip(d) < 0 || !g.xrgb)
        return fail("registry or shared memory format negotiation failed");

    int fd = memfd_create("wltest", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, BYTES)) return fail("cannot allocate a shared buffer");
    uint32_t *pixels = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) return fail("cannot map the client buffer");
    struct wl_shm_pool *pool = wl_shm_create_pool(g.shm, fd, BYTES);
    close(fd); /* libwayland duplicated the fd for its outbound SCM_RIGHTS. */
    if (!pool) return fail("cannot create wl_shm_pool");
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, W, H, STRIDE,
                                                        WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    struct wl_surface *surface = wl_compositor_create_surface(g.compositor);
    int done = 0;
    if (!surface || !buffer || wl_buffer_add_listener(buffer, &buffer_events, &done) ||
        wl_display_roundtrip(d) < 0) return fail("surface setup failed");

    /* Paint only after the compositor has mapped its end of the pool.
     * Copying a snapshot during descriptor transfer would now show black. */
    paint(pixels);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, W, H);
    int shown = 0;
    struct wl_callback *frame = wl_surface_frame(surface);
    if (!frame || wl_callback_add_listener(frame, &frame_events, &shown))
        return fail("cannot request a frame callback");
    wl_surface_commit(surface);
    while (!done || !shown)
        if (wl_display_dispatch(d) < 0) return fail("frame or buffer release failed");
    if (munmap(pixels, BYTES)) return fail("cannot release the client mapping");

    static const char ready[] = "wltest ready. Press Enter to return.\n";
    if (write(STDOUT_FILENO, ready, sizeof ready - 1) != sizeof ready - 1)
        return fail("cannot write to the console");
    char c;
    for (;;) {
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) return fail("cannot read the console");
        if (c == '\n' || c == '\r') break;
    }

    wl_surface_destroy(surface);
    wl_buffer_destroy(buffer);
    int ok = wl_display_roundtrip(d) >= 0;
    wl_shm_destroy(g.shm);
    wl_compositor_destroy(g.compositor);
    wl_registry_destroy(registry);
    return ok ? 0 : fail("display disconnected during cleanup");
}

int main(void)
{
    struct stat st;
    if (stat("/dev/fb0", &st) || !S_ISCHR(st.st_mode))
        return fail("Framebuffer unavailable");

    /* The server endpoint must survive exec. Each process closes the other
     * endpoint so a disconnect wakes its peer, including on failure. */
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return fail("socketpair failed");
    char fd[16];
    snprintf(fd, sizeof fd, "%d", pair[1]);
    pid_t pid = fork();
    if (pid < 0) return fail("fork failed");
    if (!pid) {
        close(pair[0]);
        execl("/usr/bin/wlserver", "wlserver", fd, (char *)NULL);
        _exit(fail("cannot execute /usr/bin/wlserver"));
    }
    close(pair[1]);
    struct wl_display *d = wl_display_connect_to_fd(pair[0]);
    int result = d ? client(d) : fail("cannot connect to the display");
    if (d) wl_display_disconnect(d);

    int status;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited != pid || !WIFEXITED(status) || WEXITSTATUS(status))
        return fail("compositor did not exit cleanly");
    return result;
}
