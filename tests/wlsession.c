/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise wlrun --gtk as an ordinary installed client, including teardown. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "wlsession FAIL line %d: %s (errno %d)\n", \
                __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

static void wait_ok(pid_t child)
{
    int status;
    pid_t done;
    do done = waitpid(child, &status, 0); while (done < 0 && errno == EINTR);
    CHECK(done == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static int connect_path(const char *dir)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int n = snprintf(a.sun_path, sizeof a.sun_path, "%s/wayland-0", dir);
    CHECK(n > 0 && (size_t)n < sizeof a.sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0 && !connect(fd, (struct sockaddr *)&a, sizeof a));
    return fd;
}

struct globals {
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm;
    struct wl_output *output;
    int sized, configured, released;
};

static void global(void *data, struct wl_registry *registry, uint32_t id,
                   const char *name, uint32_t version)
{
    struct globals *g = data;
    if (!strcmp(name, "wl_compositor") && version >= 4)
        g->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 4);
    if (!strcmp(name, "wl_subcompositor"))
        g->subcompositor = wl_registry_bind(registry, id, &wl_subcompositor_interface, 1);
    if (!strcmp(name, "wl_shm"))
        g->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    if (!strcmp(name, "xdg_wm_base"))
        g->wm = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
    if (!strcmp(name, "wl_output") && version >= 3)
        g->output = wl_registry_bind(registry, id, &wl_output_interface, 3);
}

static void size(void *data, struct xdg_toplevel *top, int32_t w, int32_t h,
                 struct wl_array *states)
{
    (void)top; (void)states;
    ((struct globals *)data)->sized = w == 800 && h == 600;
}

static void configure(void *data, struct xdg_surface *xdg, uint32_t serial)
{
    xdg_surface_ack_configure(xdg, serial);
    ((struct globals *)data)->configured = 1;
}

static void released(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    ((struct globals *)data)->released = 1;
}

enum { CW = 96, CH = 64, CHILD_BYTES = CW * CH * 4 };

struct overlay {
    struct wl_output *output;
    struct wl_surface *surface;
    struct wl_subsurface *sub;
    struct wl_buffer *buffer;
    int entered, frames;
};

static void child_enter(void *data, struct wl_surface *surface, struct wl_output *output)
{
    (void)surface;
    struct overlay *child = data;
    CHECK(output == child->output);
    child->entered = 1;
}

static void child_leave(void *data, struct wl_surface *surface, struct wl_output *output)
{
    (void)surface; (void)output;
    ((struct overlay *)data)->entered = 0;
}

static void child_frame(void *data, struct wl_callback *callback, uint32_t time)
{
    (void)time;
    ++((struct overlay *)data)->frames;
    wl_callback_destroy(callback);
}

/* In --pixels mode the QMP harness sends a newline on the serial console
 * after reading the display. The Wayland client never accesses fb0. */
static void capture(const char *phase)
{
    fprintf(stderr, "wlsession capture %s\n", phase);
    struct pollfd input = { .fd = STDIN_FILENO, .events = POLLIN };
    char c;
    CHECK(poll(&input, 1, 30000) == 1 && (input.revents & POLLIN));
    CHECK(read(STDIN_FILENO, &c, 1) == 1 && c == '\n');
}

static void client(int report, int pixels)
{
    const char *dir = getenv("XDG_RUNTIME_DIR");
    struct stat st;
    CHECK(dir && *dir == '/' && !lstat(dir, &st) && S_ISDIR(st.st_mode));
    CHECK((st.st_mode & 0777) == 0700 && st.st_uid == geteuid());
    CHECK(getenv("WAYLAND_DISPLAY") && !strcmp(getenv("WAYLAND_DISPLAY"), "wayland-0"));
    CHECK(!getenv("WAYLAND_SOCKET") && !getenv("WAYLAND_DISPLAY_COMPOSITOR"));
    CHECK(getsid(0) == getpid());
    size_t bytes = strlen(dir) + 1;
    CHECK(write(report, dir, bytes) == (ssize_t)bytes);
    close(report);

    /* Empty probe connections must not shut down the compositor. */
    close(connect_path(dir));
    close(connect_path(dir));

    static const struct wl_registry_listener events = { .global = global };
    struct wl_display *d[2];
    struct wl_registry *registry[2];
    struct globals g[2] = {0};
    for (int i = 0; i < 2; ++i) {
        d[i] = wl_display_connect(NULL);
        CHECK(d[i]);
        registry[i] = wl_display_get_registry(d[i]);
        CHECK(registry[i] && !wl_registry_add_listener(registry[i], &events, &g[i]));
        CHECK(wl_display_roundtrip(d[i]) >= 0);
        CHECK(g[i].wm && g[i].shm && g[i].compositor && g[i].output && g[i].subcompositor);
        CHECK(wl_display_roundtrip(d[i]) >= 0);
    }

    /* A different session of the same UID knows the path. connect succeeds
     * at the kernel level, then the compositor must close it on accept. */
    pid_t outsider = fork();
    CHECK(outsider >= 0);
    if (!outsider) {
        close(wl_display_get_fd(d[0]));
        close(wl_display_get_fd(d[1]));
        CHECK(setsid() == getpid());
        int fd = connect_path(dir);
        struct pollfd p = { .fd = fd, .events = POLLIN };
        CHECK(poll(&p, 1, 5000) == 1 && (p.revents & (POLLIN | POLLHUP | POLLERR)));
        char byte;
        ssize_t got = recv(fd, &byte, 1, MSG_DONTWAIT);
        CHECK(!got || (got < 0 && errno == ECONNRESET));
        close(fd);
        _exit(0);
    }
    wait_ok(outsider);

    /* A real top-level makes wlserver's normal first-frame check meaningful.
     * The second connection owns a separate output and no surface. */
    static const struct xdg_surface_listener configure_events = { .configure = configure };
    static const struct xdg_toplevel_listener top_events = { .configure = size };
    static const struct wl_buffer_listener buffer_events = { .release = released };
    struct wl_surface *s = wl_compositor_create_surface(g[0].compositor);
    CHECK(s);
    struct xdg_surface *x = xdg_wm_base_get_xdg_surface(g[0].wm, s);
    CHECK(x && !xdg_surface_add_listener(x, &configure_events, g));
    struct xdg_toplevel *top = xdg_surface_get_toplevel(x);
    CHECK(top && !xdg_toplevel_add_listener(top, &top_events, g));
    wl_surface_commit(s);
    CHECK(wl_display_roundtrip(d[0]) >= 0 && g[0].configured && g[0].sized);

    /* Like libwayland-cursor, start with a non-page-aligned 24x24 pool.
     * Force the server to map it before extending the backing memfd. */
    enum { W = 800, H = 600, BYTES = W * H * 4, FIRST = 24 * 24 * 4,
           PAGE = 4096, MAX_POOL = 4 << 20 };
    _Static_assert(2 * CHILD_BYTES <= MAX_POOL - BYTES, "disjoint child buffers");
    int fd = memfd_create("wlsession", MFD_CLOEXEC);
    CHECK(fd >= 0 && !ftruncate(fd, FIRST));
    unsigned char *p = mmap(NULL, FIRST, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED);
    p[FIRST-1] = 0x4a;
    struct wl_shm_pool *pool = wl_shm_create_pool(g[0].shm, fd, FIRST);
    CHECK(pool && wl_display_roundtrip(d[0]) >= 0);
    /* Usherb rejects growth beyond EOF because it cannot deliver SIGBUS. */
    CHECK(mremap(p, FIRST, MAX_POOL, MREMAP_MAYMOVE) == MAP_FAILED);
    CHECK(!ftruncate(fd, MAX_POOL));
    p = mremap(p, FIRST, MAX_POOL, MREMAP_MAYMOVE);
    CHECK(p != MAP_FAILED && p[FIRST-1] == 0x4a && !p[MAX_POOL-1]);
    /* Non-overlapping shm buffers. The XRGB parent is fully opaque, so
     * placing it above the earlier child would hide both child colors. */
    uint32_t *background = (uint32_t *)(p + MAX_POOL - BYTES);
    uint32_t *stripe = (uint32_t *)p;
    for (int i = 0; i < W * H; ++i) background[i] = 0x0022344f;
    for (int i = 0; i < CW * CH; ++i) {
        stripe[i] = i % CW < 16 ? 0x00f5ad36 : 0x0035d4c6;
        stripe[CW * CH + i] = 0x00d7568f;
    }
    p[MAX_POOL-1] = 0x91; /* unused X component */
    unsigned char *alias = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, PAGE);
    CHECK(alias != MAP_FAILED);
    CHECK(mremap(alias, PAGE, MAX_POOL, MREMAP_MAYMOVE) == MAP_FAILED);
    alias = mremap(alias, PAGE, MAX_POOL - PAGE, 0);
    CHECK(alias != MAP_FAILED && alias[MAX_POOL-PAGE-1] == 0x91);
    alias = mremap(alias, MAX_POOL - PAGE, PAGE, 0);
    CHECK(alias != MAP_FAILED && !munmap(alias, PAGE));
    CHECK(!munmap(p, MAX_POOL));
    /* Only the server mapping now pins the object, without an open fd in
     * that process. The displayed buffer reaches the last byte of the pool. */
    wl_shm_pool_resize(pool, MAX_POOL);
    CHECK(wl_display_roundtrip(d[0]) >= 0);
    CHECK(ftruncate(fd, FIRST) == -1 && errno == EBUSY);
    struct wl_buffer *b = wl_shm_pool_create_buffer(pool, MAX_POOL - BYTES,
                                                   W, H, 4*W, WL_SHM_FORMAT_XRGB8888);
    CHECK(b && !wl_buffer_add_listener(b, &buffer_events, g));
    /* Firefox commits children before the first parent attach. Exercise
     * default sync and explicit desync with disjoint buffers in one pool. */
    static const struct wl_surface_listener child_events = {
        .enter = child_enter, .leave = child_leave
    };
    static const struct wl_callback_listener frame_events = { .done = child_frame };
    struct overlay child[2] = {0};
    for (int i = 0; i < 2; ++i) {
        struct overlay *o = &child[i];
        o->output = g[0].output;
        o->buffer = wl_shm_pool_create_buffer(pool, i * CHILD_BYTES, CW, CH,
                                              4 * CW, WL_SHM_FORMAT_XRGB8888);
        o->surface = wl_compositor_create_surface(g[0].compositor);
        CHECK(o->buffer && o->surface && !wl_surface_add_listener(o->surface, &child_events, o));
        o->sub = wl_subcompositor_get_subsurface(g[0].subcompositor, o->surface, s);
        CHECK(o->sub);
        if (i) wl_subsurface_set_desync(o->sub);
        wl_surface_attach(o->surface, o->buffer, 0, 0);
        wl_surface_damage_buffer(o->surface, 0, 0, CW, CH);
        struct wl_callback *frame = wl_surface_frame(o->surface);
        CHECK(frame && !wl_callback_add_listener(frame, &frame_events, o));
        wl_surface_commit(o->surface);
    }
    wl_shm_pool_destroy(pool);
    /* A display sync may complete but the synchronized frame must wait. */
    CHECK(wl_display_roundtrip(d[0]) >= 0 && !child[0].frames);

    wl_subsurface_set_position(child[0].sub, 142, 118);
    wl_subsurface_set_position(child[1].sub, 524, 361);
    wl_surface_attach(s, b, 0, 0);
    wl_surface_damage_buffer(s, 0, 0, W, H);
    wl_surface_commit(s);
    CHECK(wl_display_roundtrip(d[0]) >= 0 && g[0].released);
    for (int i = 0; i < 2; ++i) CHECK(child[i].entered && child[i].frames == 1);

    /* A position is parent state. Neither another child commit nor a new
     * parent buffer should be needed to move the cached, synchronized child. */
    wl_subsurface_set_position(child[0].sub, 310, 406);
    CHECK(wl_display_roundtrip(d[0]) >= 0);
    if (pixels) capture("pending");
    wl_surface_commit(s);
    CHECK(wl_display_roundtrip(d[0]) >= 0);
    if (pixels) capture("moved");
    CHECK(wl_display_roundtrip(d[1]) >= 0);
    for (int i = 1; i >= 0; --i) {
        if (i == 0) {
            CHECK(wl_display_roundtrip(d[0]) >= 0);
            for (int j = 0; j < 2; ++j) {
                wl_subsurface_destroy(child[j].sub);
                wl_surface_destroy(child[j].surface);
                wl_buffer_destroy(child[j].buffer);
            }
            xdg_toplevel_destroy(top);
            xdg_surface_destroy(x);
            wl_surface_destroy(s);
            wl_buffer_destroy(b);
        }
        wl_output_release(g[i].output);
        xdg_wm_base_destroy(g[i].wm);
        wl_shm_destroy(g[i].shm);
        wl_subcompositor_destroy(g[i].subcompositor);
        wl_compositor_destroy(g[i].compositor);
        wl_registry_destroy(registry[i]);
        CHECK(wl_display_roundtrip(d[i]) >= 0);
        wl_display_disconnect(d[i]);
    }
    /* The last buffer and pool were destroyed before the final roundtrip.
     * Neither mremap nor alias removal may leak a mapping reference. */
    CHECK(!ftruncate(fd, FIRST));
    close(fd);
}

int main(int argc, char **argv)
{
    if (argc == 3 && (!strcmp(argv[1], "--client") || !strcmp(argv[1], "--client-pixels"))) {
        client(atoi(argv[2]), !strcmp(argv[1], "--client-pixels"));
        return 0;
    }
    const char *base = getenv("XDG_RUNTIME_DIR");
    int report[2];
    int pixels = argc == 2 && !strcmp(argv[1], "--pixels");
    CHECK((argc == 1 || pixels) && base && !pipe(report));
    pid_t launcher = fork();
    CHECK(launcher >= 0);
    if (!launcher) {
        close(report[0]);
        char arg[16];
        snprintf(arg, sizeof arg, "%d", report[1]);
        CHECK(!setenv("WAYLAND_SOCKET", "-1", 1));
        CHECK(!setenv("WAYLAND_DISPLAY_COMPOSITOR", "unused", 1));
        execl("/usr/bin/wlrun", "wlrun", "--gtk", "/usr/bin/wlsession",
              pixels ? "--client-pixels" : "--client", arg, (char *)NULL);
        perror("wlsession: exec wlrun");
        _exit(1);
    }
    close(report[1]);
    wait_ok(launcher);
    char dir[108], path[128];
    ssize_t n = read(report[0], dir, sizeof dir);
    close(report[0]);
    CHECK(n > 1 && !dir[n-1] && strlen(dir) == strlen(base) + 10);
    CHECK(!strncmp(dir, base, strlen(base)) && !strncmp(dir + strlen(base), "/wl-", 4));
    snprintf(path, sizeof path, "%s/wayland-0", dir);
    struct stat st;
    CHECK(lstat(path, &st) == -1 && errno == ENOENT);
    CHECK(lstat(dir, &st) == -1 && errno == ENOENT);
    CHECK(!lstat(base, &st) && S_ISDIR(st.st_mode));
    puts("wlsession OK");
    return 0;
}
