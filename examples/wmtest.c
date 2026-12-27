/* SPDX-License-Identifier: GPL-2.0-only */
/* Single-process Linux ABI sample for the Usherb QEMU PC. This is a
 * foreground client of fbdev and evdev. The kernel knows nothing about
 * its panels, cursor, focus policy, keymaps or font. */
#include <linux/input.h>
#include <linux/fb.h>
#include <linux/mman.h>
#include <asm/errno.h>
#include <asm/fcntl.h>
#include <asm/poll.h>
#include <asm/unistd.h>
#include "wmfont.h"

static long sys(long nr, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile ("syscall" : "=a"(result) : "a"(nr), "D"(a), "S"(b),
                      "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "cc", "memory");
    return result;
}

#define call(n, a, b, c) sys(__NR_##n, (long)(a), (long)(b), (long)(c), 0, 0, 0)

#define say(msg) call(write, 1, msg "\n", sizeof(msg))

enum {
    W = 800, H = 600, PW = 370, PH = 234, TITLE = 46, MAX_TEXT = 17,
    INK = 0x101a2d, PAPER = 0xe9f1fc, MUTED = 0x9fb3d1,
    MINT = 0x59e5bd, AMBER = 0xffae72, QUIET = 0x394b66
};

struct panel { int x, y; };
static struct panel panels[] = {{82, 102}, {336, 256}};
static int focus = 1, drag = -1, grab_x, grab_y;
static int px = 520, py = 279, left, russian = 1;
static unsigned line[MAX_TEXT + 1], used;
static unsigned *front, back[H][W];

static int clamp(int x, int lo, int hi)
{
    return x < lo ? lo : x > hi ? hi : x;
}

static void rect(int x, int y, int w, int h, unsigned color)
{
    int right = clamp(x + w, 0, W), bottom = clamp(y + h, 0, H);
    for (int j = clamp(y, 0, H); j < bottom; ++j)
        for (int i = clamp(x, 0, W); i < right; ++i) back[j][i] = color;
}

static void box(int x, int y, int w, int h, unsigned color)
{
    rect(x, y+4, w, h-8, color);
    rect(x+1, y+2, w-2, h-4, color);
    rect(x+2, y+1, w-4, h-2, color);
    rect(x+4, y, w-8, h, color);
}

/* C11 U strings and keyboard input share the same Unicode scalar values. */
static void text(int x, int y, const unsigned *str, int scale, unsigned color)
{
    for (; *str; ++str, x += 6 * scale) {
        for (unsigned row = 0; row < 7; ++row) {
            unsigned bits = glyph_row(*str, row);
            for (int i = 0; i < 5; ++i)
                if (bits & (16u >> i))
                    rect(x+i*scale, y+(int)row*scale, scale, scale, color);
        }
    }
}

static void number(int x, int y, unsigned value)
{
    unsigned digits[] = {'0'+value/100, '0'+value/10%10, '0'+value%10, 0};
    text(x, y, digits, 3, PAPER);
}

static void draw_panel(int id)
{
    int x = panels[id].x, y = panels[id].y;
    unsigned accent = id ? AMBER : MINT;
    unsigned stripe = focus == id ? accent : QUIET;
    box(x+5, y+9, PW, PH, 0x091121);
    box(x, y, PW, PH, stripe);
    box(x+2, y+TITLE, PW-4, PH-TITLE-2, 0x192841);
    text(x+20, y+16, id ? U"МЫШЬ" : U"КЛАВИАТУРА", 2, focus == id ? INK : PAPER);
    for (int i = 0; i < 3; ++i) rect(x+PW-42+8*i, y+20, 4, 6, INK);
    if (!id) {
        text(x+24, y+70, U"F2  /  RU - EN", 2, MUTED);
        box(x+288, y+62, 58, 30, russian ? MINT : PAPER);
        text(x+306, y+70, russian ? U"RU" : U"EN", 2, INK);
        box(x+20, y+110, PW-40, 62, INK);
        text(x+31, y+130, used ? line : U"ПРИВЕТ", 3, used ? PAPER : MUTED);
        rect(x+31+18*(int)used, y+155, 15, 3, MINT);
        text(x+24, y+194, U"BACKSPACE  /  ENTER", 2, MUTED);
    } else {
        const int xs[] = {px, py}, limits[] = {W-1, H-1};
        for (int i = 0; i < 2; ++i) {
            int m = y+72+i*51;
            text(x+24, m, i ? U"Y" : U"X", 3, AMBER);
            number(x+60, m, xs[i]);
            box(x+140, m+4, 206, 12, INK);
            int length = xs[i]*206/limits[i];
            rect(x+140, m+6, length, 8, AMBER);
        }
        box(x+20, y+172, PW-40, 40, left ? AMBER : QUIET);
        text(x+34, y+185, left ? U"ЛКМ  /  НАЖАТА" : U"ЛКМ  /  ОТПУЩЕНА",
             2, left ? INK : PAPER);
    }
}

static void render(void)
{
    for (int y = 0; y < H; ++y)
        rect(0, y, W, 1, 0x142440 - (unsigned)(y/60)*0x010102);
    for (int y = 76; y < 540; y += 24)
        for (int x = 16; x < W; x += 24) back[y][x] = 0x425878;

    rect(28, 20, 8, 24, MINT);
    rect(40, 28, 8, 16, AMBER);
    text(64, 25, U"USHERB  /  INPUT LAB", 2, PAPER);
    text(630, 25, U"800 X 600", 2, MUTED);
    rect(28, 60, W-56, 1, QUIET);
    rect(28, 540, W-56, 1, QUIET);
    text(50, 564, U"TAB  ФОКУС", 2, MINT);
    text(285, 564, U"СТРЕЛКИ  СДВИГ", 2, PAPER);
    text(622, 564, U"ESC  ВЫХОД", 2, AMBER);
    draw_panel(focus ^ 1);
    draw_panel(focus);
    for (int i = 0; i < 18; ++i) {
        rect(px, py+i, 2+i/2, 1, INK);
        if (i >= 2 && i < 16) rect(px+1, py+i, i/2, 1, PAPER);
    }
    rect(px+4, py+16, 5, 6, INK);
    rect(px+5, py+16, 3, 5, PAPER);

    /* Compose offscreen first. A single copy limits visible partial updates. */
    unsigned *dst = front, *src = &back[0][0];
    unsigned long count = W*H;
    __asm__ volatile ("cld; rep movsl" : "+D"(dst), "+S"(src), "+c"(count) :: "memory");
}

static void move(int id, int x, int y)
{
    panels[id].x = clamp(x, 12, W-PW-12);
    panels[id].y = clamp(y, 70, H-PH-16-60);
}

static void click(int down)
{
    left = down;
    drag = -1;
    if (!left) return;
    for (int i = 0; i < 2; ++i) {
        int id = focus ^ i;
        int x = px - panels[id].x, y = py - panels[id].y;
        if (x < 0 || x >= PW || y < 0 || y >= PH) continue;
        focus = id;
        if (y < TITLE) { drag = id; grab_x = x; grab_y = y; }
        break;
    }
}

static int key(unsigned code, int value)
{
    if (!value) return 0;
    if (code == KEY_ESC) return 1;
    if (code == KEY_F2 && value == 1) russian ^= 1;
    if (code == KEY_TAB && value == 1) { focus ^= 1; drag = -1; }
    int dx = (code == KEY_RIGHT) - (code == KEY_LEFT);
    int dy = (code == KEY_DOWN) - (code == KEY_UP);
    if (dx || dy) move(focus, panels[focus].x+dx*12, panels[focus].y+dy*12);
    if (focus == 0) {
        if (code == KEY_BACKSPACE && used) line[--used] = 0;
        if (code == KEY_ENTER) { used = 0; line[0] = 0; }
        unsigned cp = letter_key(code, russian);
        if (cp && used < MAX_TEXT) { line[used++] = cp; line[used] = 0; }
    }
    return 0;
}

static int interact(int keyboard, int mouse)
{
    struct pollfd fds[] = {{keyboard, POLLIN, 0}, {mouse, POLLIN, 0}, {0, POLLIN, 0}};
    struct input_event events[32];
    int dropped[2] = {0, 0};
    render();
    say("wmtest ready. Esc in QEMU or Enter on serial to exit.");
    for (;;) {
        long count = call(poll, fds, 3, 120000);
        if (count == -EINTR) continue;
        if (count <= 0) return count < 0;
        /* Serial escape when there is no GUI on the host. */
        if (fds[2].revents & POLLIN) {
            char input[1024];
            call(read, 0, input, sizeof input);
            return 0;
        }
        for (int i = 0; i < 2; ++i) {
            if (!fds[i].revents) continue;
            if (!(fds[i].revents & POLLIN)) return 1;
            long bytes = call(read, fds[i].fd, events, sizeof events);
            if (bytes == -EAGAIN) continue;
            if (bytes <= 0 || bytes % sizeof(*events)) return 1;
            for (unsigned j = 0; j < bytes / sizeof(*events); ++j) {
                const struct input_event *e = &events[j];
                if (e->type == EV_SYN && e->code == SYN_DROPPED) {
                    dropped[i] = 1;
                    click(0);
                }
                if (dropped[i]) {
                    if (e->type == EV_SYN && e->code == SYN_REPORT) dropped[i] = 0;
                    continue;
                }
                if (e->type == EV_KEY) {
                    if (i && e->code == BTN_LEFT) click(e->value);
                    if (!i && key(e->code, e->value)) return 0;
                } else if (e->type == EV_REL) {
                    if (e->code == REL_X) px = clamp(px+e->value, 0, W-1);
                    if (e->code == REL_Y) py = clamp(py+e->value, 0, H-1);
                    if (drag >= 0) move(drag, px-grab_x, py-grab_y);
                }
            }
        }
        render();
    }
}

static int run(void)
{
    long fb = call(open, "/dev/fb0", O_RDWR, 0);
    if (fb < 0) { say("Framebuffer unavailable"); return 1; }
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    if (call(ioctl, fb, FBIOGET_FSCREENINFO, &f) ||
        call(ioctl, fb, FBIOGET_VSCREENINFO, &v) ||
        v.xres != W || v.yres != H || v.bits_per_pixel != 32 ||
        v.red.offset != 16 || v.green.offset != 8 || v.blue.offset ||
        f.line_length != W*4 || f.smem_len < sizeof back) return 1;

    long map = sys(__NR_mmap, 0, sizeof back, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
    if (map < 0) return 1;
    front = (unsigned *)map;
    int keyboard = call(open, "/dev/input/event0", O_RDONLY | O_NONBLOCK, 0);
    int mouse = call(open, "/dev/input/event1", O_RDONLY | O_NONBLOCK, 0);
    int result = keyboard < 0 || mouse < 0 || interact(keyboard, mouse);
    if (mouse >= 0) call(close, mouse, 0, 0);
    if (keyboard >= 0) call(close, keyboard, 0, 0);
    call(munmap, map, sizeof back, 0);
    call(close, fb, 0, 0);
    return result;
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void)
{
    int status = run();
    if (status) say("wmtest needs standard VGA, PS/2 keyboard and mouse");
    call(exit, status, 0, 0);
    __builtin_unreachable();
}
