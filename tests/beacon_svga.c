/* SPDX-License-Identifier: GPL-2.0-only */
/* Host regression only. Never opens a device or launches Wine. */
#define _GNU_SOURCE
#include <assert.h>
#include <sys/ioctl.h>

static int mock_ioctl(int fd, unsigned long op, void *arg);
#define ioctl mock_ioctl
#define main host_launcher_main
#include "valve_wine_gdi.c"
#undef main
#undef ioctl

/* Exercise the exact Win32 protocol encoder/decoder with Unix fd shims.
 * Fragment responses deliberately, including the eight-byte reply. */
typedef uint32_t DWORD;
enum { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE };
static int handles[2];
#define GetStdHandle(which) handles[which]
#define GdiFlush() ((void)0)
#define ExitProcess(code) _exit(code)
static int ReadFile(int fd, void *buffer, DWORD size, DWORD *done, void *unused)
{
    assert(!unused);
    ssize_t n = read(fd, buffer, size > 113 ? 113 : size > 1 ? size - 1 : size);
    *done = n > 0 ? (DWORD)n : 0;
    return n >= 0;
}
static int WriteFile(int fd, const void *buffer, DWORD size, DWORD *done, void *unused)
{
    assert(!unused && size == sizeof(struct beacon_event));
    *done = 0;
    for (; *done < size; ++*done)
        if (write(fd, (const char *)buffer + *done, 1) != 1) return 0;
    return 1;
}
#include "beacon_win32.h"

enum { MOCK_FD = 117 };
enum { GOOD, IO_ERROR, NO_FENCE, OLD_FENCE, BAD_COLOR, BAD_FACET, NO_DEPTH };
static int fault;
static unsigned sequence;

/* Independent flat triangle sampling at the device verification points.
 * Use geometry and depth supplied to ioctl, never expected board colors. */
static int64_t edge(struct fb3d_clip_vertex a, struct fb3d_clip_vertex b, int x, int y)
{
    return (int64_t)(b.x - a.x) * (y - a.y) - (int64_t)(b.y - a.y) * (x - a.x);
}

static uint32_t sample(const struct fb3d_frame_size *r, int col, int row)
{
    int x = (2 * col + 1 - BEACON_WIDTH) * 65536 / BEACON_WIDTH;
    int y = (BEACON_HEIGHT - 2 * row - 1) * 65536 / BEACON_HEIGHT;
    const struct fb3d_clip_vertex *v = (void *)(uintptr_t)r->frame.vertices;
    int depth = 65536;
    uint32_t color = r->frame.background;
    for (unsigned i = 0; i < r->frame.count; ++i, v += 3) {
        assert(v[0].rgb == v[1].rgb && v[1].rgb == v[2].rgb);
        assert(v[0].w == 65536 && v[1].w == 65536 && v[2].w == 65536);
        int64_t a = edge(v[1], v[2], x, y), b = edge(v[2], v[0], x, y);
        int64_t c = edge(v[0], v[1], x, y);
        if (!((a >= 0 && b >= 0 && c >= 0) || (a <= 0 && b <= 0 && c <= 0))) continue;
        assert(a + b + c);
        int z = (int)((a * v[0].z + b * v[1].z + c * v[2].z) / (a + b + c));
        if (z < depth || fault == NO_DEPTH) {
            depth = z;
            color = v[0].rgb;
        }
    }
    return 0xff000000u | color;
}

static int mock_ioctl(int fd, unsigned long op, void *arg)
{
    struct fb3d_frame_size *r = arg;
    assert(fd == MOCK_FD && op == USHERB_FB_3D_SIZE);
    assert(r->width == 320 && r->height == 192 && !r->frame.fence);
    assert(r->frame.count == 50 && r->frame.background == 0x0d1b32);
    if (fault == IO_ERROR) return -1;
    uint32_t *p = (void *)(uintptr_t)r->frame.pixels;
    assert(!p[0] && !p[96 * 320 + 64]);
    p[0] = sample(r, 0, 0);
    for (int i = 0; i < 3; ++i) {
        int x = 64 + 96 * i;
        p[96 * 320 + x] = sample(r, x, 96);
        p[99 * 320 + x + 14] = sample(r, x + 14, 99);
    }
    if (fault == BAD_COLOR) p[96 * 320 + 64] ^= 1;
    if (fault == BAD_FACET) p[99 * 320 + 78] ^= 1;
    if (fault != NO_FENCE) r->frame.fence = fault == OLD_FENCE ? sequence : ++sequence;
    return 0;
}

enum exchange_case { DIRECT, SAMPLE, ESCAPE, EARLY_WIN };

static void client(enum exchange_case scenario)
{
    if (scenario != DIRECT) {
        char ready;
        beacon_read(&ready, 1);
        assert(ready == 'R');
    }
    Display *d = XOpenDisplay(NULL);
    assert(d && !device_frames);
    int screen = DefaultScreen(d);
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 80, 108, 640, 384, 0, 0, 0);
    const char name[] = "Usherb Beacon Lights";
    XChangeProperty(d, w, XInternAtom(d, "_NET_WM_NAME", False),
                    XInternAtom(d, "UTF8_STRING", False), 8, PropModeReplace,
                    (const unsigned char *)name, sizeof name - 1);
    XMapWindow(d, w);
    XImage *image = XCreateImage(d, DefaultVisual(d, screen), DefaultDepth(d, screen),
                                 ZPixmap, 0, calloc(640 * 384, 4), 640, 384, 32, 0);
    assert(image && image->data && image->bytes_per_line == 640 * 4);
    static DWORD dib[BEACON_WIDTH * BEACON_HEIGHT];
    unsigned turns = scenario == ESCAPE ? 1 : scenario == EARLY_WIN ? 2 : 3;
    for (unsigned turn = 0; turn < turns; ++turn) {
        beacon_receive(turn, dib);
        assert(last_fence == turn + 1);
        for (int y = 0; y < 384; ++y)
            for (int x = 0; x < 640; ++x)
                XPutPixel(image, x, y, dib[y / 2 * BEACON_WIDTH + x / 2]);
        XPutImage(d, w, DefaultGC(d, screen), image, 0, 0, 0, 0, 640, 384);
        XSync(d, False);
        assert(!beacon_visible(d, (turn + 1) % 3));
        beacon_event(turn * 2 + 1);
    }
    beacon_event(BEACON_END);
    const char *transcript = scenario == ESCAPE ? BEACON_CLOSED : GDI_OK WIN_OK;
    assert(write(handles[STD_OUTPUT_HANDLE], transcript, strlen(transcript)) ==
           (ssize_t)strlen(transcript));
    XDestroyImage(image);
    XCloseDisplay(d);
    _exit(0);
}

static void bad_request(int tag, int phase, int length)
{
    int in[2], out[2];
    assert(!pipe(in) && !pipe(out));
    struct beacon_event event = {{tag, 'B', '3'}, phase};
    assert(write(in[1], &event, length) == length);
    close(in[1]);
    uint32_t last = 0;
    assert(beacon_serve(NULL, MOCK_FD, in[0], out[1], &last) == -1 && !last);
    close(out[1]);
    assert(read(out[0], &event, sizeof event) == 0);
    close(out[0]);
    close(in[0]);
}

static void exchange(enum exchange_case scenario)
{
    sequence = 0;
    int input[2], output[2];
    assert(!pipe(input) && !pipe(output));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(input[1]);
        close(output[0]);
        handles[STD_INPUT_HANDLE] = input[0];
        handles[STD_OUTPUT_HANDLE] = output[1];
        client(scenario);
    }
    close(input[0]);
    close(output[1]);
    Display *d = XOpenDisplay(NULL);
    assert(d);
    if (scenario == DIRECT) {
        uint32_t fence = 0;
        assert(beacon_serve(d, MOCK_FD, output[0], input[1], &fence) == 3 && fence == 3);
    } else {
        int expected = scenario == ESCAPE ? 105 : scenario == EARLY_WIN ? 1 : 0;
        assert(demo_serve(d, MOCK_FD, output[0], input[1]) == expected);
    }
    close(input[1]);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    char transcript[192] = {0};
    if (scenario == DIRECT) {
        assert(read(output[0], transcript, sizeof transcript) == (ssize_t)strlen(GDI_OK WIN_OK));
        assert(!strcmp(transcript, GDI_OK WIN_OK));
    }
    assert(read(output[0], transcript, sizeof transcript) == 0);
    close(output[0]);
    XCloseDisplay(d);
}

static void check_result(const char *text, int expected)
{
    int p[2];
    assert(!pipe(p));
    assert(write(p[1], text, strlen(text)) == (ssize_t)strlen(text));
    close(p[1]);
    assert(demo_result(p[0], 3) == expected);
    close(p[0]);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    static struct beacon_frame f;
    assert(!beacon_frame(MOCK_FD, &f, 3));
    assert(beacon_frame(MOCK_FD, &f, 0) && f.fence == 1);
    for (fault = IO_ERROR; fault <= NO_DEPTH; ++fault)
        assert(!beacon_frame(MOCK_FD, &f, 1) && f.fence == 1);
    fault = GOOD;
    sequence = 0;
    bad_request(0, 0, 4);
    bad_request(0x1e, 0, 3);
    bad_request(0x1e, 1, 4);
    bad_request(0x1e, BEACON_END, 4);

    exchange(DIRECT);
    exchange(SAMPLE);
    exchange(ESCAPE);
    exchange(EARLY_WIN);
    check_result("", 1);
    check_result(GDI_OK, 1);
    check_result(GDI_OK WIN_OK "x", 1);
    check_result(BEACON_CLOSED "x", 1);
    check_result(BEACON_CLOSED, 105);
    check_result(GDI_OK WIN_OK, 0);
    puts("Beacon Lights mock ioctl, IPC and X11 checks OK");
    return 0;
}
