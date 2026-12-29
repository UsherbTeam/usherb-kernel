/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_USER_FBTEST_H
#define USHERB_USER_FBTEST_H

#include "fbdev.h"
#include "fb_draw.h"
#include "fb3d.h"

enum {
    FB_WIDTH = 800, FB_HEIGHT = 600, FB_STRIDE = FB_WIDTH * 4,
    FB_BYTES = FB_HEIGHT * FB_STRIDE
};

_Static_assert(sizeof(struct fb_fix_screeninfo) == 80 &&
               offsetof(struct fb_fix_screeninfo, line_length) == 48, "fbdev fixed ABI");
_Static_assert(sizeof(struct fb_var_screeninfo) == 160, "fbdev variable ABI");

static long fb_syscall6(long number, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile ("syscall" : "=a"(result)
                      : "a"(number), "D"(a), "S"(b), "d"(c),
                        "r"(r10), "r"(r8), "r"(r9)
                      : "rcx", "r11", "cc", "memory");
    return result;
}

static int fb_channel(struct fb_bitfield b, unsigned shift)
{
    return b.offset == shift && b.length == 8 && !b.msb_right;
}

/* Lines contain 800 little-endian 0x00RRGGBB pixels, with no row padding. */
static int fb_check(int fd)
{
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;
    if (call(16, fd, FBIOGET_FSCREENINFO, (long)&fix) < 0 ||
        call(16, fd, FBIOGET_VSCREENINFO, (long)&var) < 0) return -1;
    return fix.type == FB_TYPE_PACKED_PIXELS && fix.visual == FB_VISUAL_TRUECOLOR && fix.line_length == FB_STRIDE &&
           fix.smem_len >= FB_BYTES && var.xres == FB_WIDTH && var.yres == FB_HEIGHT &&
           !var.xoffset && !var.yoffset && var.bits_per_pixel == 32 && !var.grayscale &&
           fb_channel(var.red, 16) && fb_channel(var.green, 8) &&
           fb_channel(var.blue, 0) && !var.transp.length;
}

static uint32_t fb_pattern(unsigned x, unsigned y)
{
    static const uint32_t bars[8] = {
        0xffffff, 0xffff00, 0x00ffff, 0x00ff00,
        0xff00ff, 0xff0000, 0x0000ff, 0x000000
    };
    static const uint8_t levels[8] = {0, 4, 8, 16, 235, 243, 251, 255};
    const uint32_t margin = 0x101824;

    /* An edge line shows cropping. The inner 768 pixels fit 256 exact steps. */
    if (!x || x == FB_WIDTH - 1 || !y || y == FB_HEIGHT - 1) return 0xa8b2c2;
    if (x < 16 || x >= 784 || y < 16 || y >= 584) return margin;
    x -= 16;
    if (y < 312) return bars[x / 96];
    if (y < 328) return margin;
    unsigned v = x / 3;
    if (y < 376) return v * 0x010101;
    if (y < 400) return v << 16;
    if (y < 424) return v << 8;
    if (y < 448) return v;
    if (y < 464) return margin;

    /* Coarse and single-pixel checks flank near-black and near-white swatches. */
    if (x < 128) return ((x ^ y) & 4) ? 0xffffff : 0;
    if (x >= 640) return ((x ^ y) & 1) ? 0xffffff : 0;
    return levels[(x - 128) / 64] * 0x010101;
}

static int fb_draw(int fd, volatile uint32_t *mapping)
{
    uint32_t row[FB_WIDTH];
    for (unsigned y = 0; y < FB_HEIGHT; ++y) {
        volatile uint32_t *pixels = mapping ? mapping + y * FB_WIDTH : row;
        for (unsigned x = 0; x < FB_WIDTH; ++x) pixels[x] = fb_pattern(x, y);
        if (!mapping) {
            for (long offset = 0; offset < FB_STRIDE; ) {
                long n = call(1, fd, (long)row + offset, FB_STRIDE - offset);
                if (n <= 0) return -1;
                offset += n;
            }
        }
    }
    return 0;
}

/* Use the same target as write and mmap. Submit solid rectangles and
 * isolated pixels through framebuffer.c, leaving the cleared margin alone. */
static int fb_kernel_pattern(int fd)
{
    struct fb_draw_op d = { .op = USHERB_FB_CLEAR, .color = 0x101824 };
    if (call(16, fd, USHERB_FB_DRAW, (long)&d) < 0) return -1;
    for (unsigned y = 0; y < FB_HEIGHT; ++y) {
        for (unsigned x = 0; x < FB_WIDTH; ) {
            uint32_t color = fb_pattern(x, y);
            unsigned end = x + 1;
            while (end < FB_WIDTH && fb_pattern(end, y) == color) ++end;
            if (color != 0x101824) {
                unsigned op = end == x + 1 ? USHERB_FB_PIXEL : USHERB_FB_RECT;
                d = (struct fb_draw_op){ op, color, x, y, end - x, 1 };
                if (call(16, fd, USHERB_FB_DRAW, (long)&d) < 0) return -1;
            }
            x = end;
        }
    }
    return 0;
}

static int fb_wait(void)
{
    if (send(1, "Framebuffer ready. Press Enter to return.\n")) return -1;
    for (;;) {
        char c;
        long n = call(0, 0, (long)&c, 1);
        if (n < 0) return -1;
        if (!n || c == '\n' || c == '\r') return 0;
    }
}

static void fb_print_hex(uint32_t v)
{
    char hex[9];
    for (unsigned i = 0; i < 8; ++i) {
        hex[7 - i] = "0123456789abcdef"[v & 15];
        v >>= 4;
    }
    hex[8] = 0;
    send(1, hex);
}

/* The texture query submits no commands. Report the first unmet requirement,
   independently from the triangle readback result above it on the console. */
static void fb_texture_status(const struct fb3d_diagnostics *info)
{
    const char *why;
    switch (info->reason) {
    case FB3D_ELIGIBLE: why = "eligible, verify pixels with svga-guest in Native"; break;
    case FB3D_NO_DEVICE: why = "SVGA II is not active, check the VM display adapter"; break;
    case FB3D_NO_3D: why = "3D not advertised, power off and check Accelerate 3D graphics"; break;
    case FB3D_NO_EXTENDED_FIFO: why = "extended FIFO unavailable, check VM hardware version"; break;
    case FB3D_NO_RESERVE: why = "FIFO reservation unavailable, check VM hardware version"; break;
    case FB3D_NO_FENCE: why = "FIFO fences unavailable, check VM hardware version"; break;
    case FB3D_LOW_VRAM: why = "less than 16 MiB VRAM, increase graphics memory"; break;
    case FB3D_QUARANTINED: why = "3D disabled after a device error, save vmware.log and reboot"; break;
    case FB3D_BAD_PROTOCOL: why = "SVGA3D protocol 2.1 required, check VM hardware version"; break;
    case FB3D_DISABLED: why = "no enabled 3D capability record, check vmware.log"; break;
    case FB3D_BAD_VS: why = "no usable vertex shader 2.0, check host graphics driver"; break;
    case FB3D_BAD_PS: why = "no usable pixel shader 2.0, check host graphics driver"; break;
    case FB3D_NO_COLOR: why = "missing A8R8G8B8 render target, check host graphics driver"; break;
    case FB3D_NO_DEPTH: why = "missing 24-bit depth surface, check host graphics driver"; break;
    case FB3D_NO_TEXTURE: why = "no A8R8G8B8 sampling, try svga-window without textures"; break;
    default: why = "no capability report, check fbtest info"; break;
    }
    send(1, "SVGA3D texture query vram="); fb_print_hex(info->vram_bytes);
    send(1, " vs="); fb_print_hex(info->vs);
    send(1, " ps="); fb_print_hex(info->ps);
    send(1, "\n");
    send(1, why);
    send(1, "\n");
}

/* No software drawing in this test. The rear triangle is submitted last.
 * Check the interpolated color, occlusion, exposed rim and clear separately. */
static int fb_test_3d(int fd, int show)
{
    static const struct fb3d_vertex triangles[] = {
        {-512,-512,256,0x00ff00}, {512,-512,256,0x0000ff}, {0,512,256,0xff0000},
        {-896,-896,768,0xffcc44}, {896,-896,768,0xffcc44}, {0,896,768,0xffcc44}
    };
    struct fb3d_frame f = {0};
    uint32_t center = 0;
    long rc = fd < 0 ? -95 : call(16, fd, USHERB_FB_3D, (long)&f);
    if (!rc) {
        long addr = fb_syscall6(9, 0, FB3D_BYTES, 3, 0x22, -1, 0);
        if (addr <= 0) rc = -12;
        else {
            uint32_t *p = (uint32_t *)addr;
            f.count = 2;
            f.background = 0x111927;
            f.vertices = (uintptr_t)triangles;
            f.pixels = addr;
            rc = call(16, fd, USHERB_FB_3D, (long)&f);
            if (!rc) {
                center = p[128 * FB3D_EDGE + 128] & 0x00ffffff;
                unsigned r = center >> 16, g = (center >> 8) & 255, b = center & 255;
                if (!f.fence || r < 121 || r > 135 || g < 58 || g > 70 ||
                    b < 58 || b > 70 || (p[0] & 0xffffff) != f.background ||
                    (p[208 * FB3D_EDGE + 128] & 0xffffff) != 0xffcc44) rc = -5;
            }
            if (!rc && show) {
                long map = fb_check(fd) == 1 ? fb_syscall6(9, 0, FB_BYTES, 3, 1, fd, 0) : -1;
                if (map <= 0) rc = -22;
                else {
                    volatile uint32_t *screen = (volatile uint32_t *)map;
                    for (unsigned y = 0; y < FB3D_EDGE; ++y)
                        for (unsigned x = 0; x < FB3D_EDGE; ++x)
                            screen[(172+y)*FB_WIDTH + 272+x] = p[y*FB3D_EDGE+x];
                    if (fb_wait()) rc = -5;
                    call(11, map, FB_BYTES, 0);
                }
            }
            call(11, addr, FB3D_BYTES, 0);
        }
    }
    struct fb3d_texture status = {0};
    if (fd >= 0) {
        call(16, fd, USHERB_FB_3D_TEX, (long)&status);
        call(3, fd, 0, 0);
    }
    send(1, !rc ? "SVGA3D readback OK" : rc == -95 ? "SVGA3D unavailable" :
            rc == -110 ? "SVGA3D timeout" : "SVGA3D test failed");
    send(1, " caps="); fb_print_hex(f.caps);
    send(1, " fifo="); fb_print_hex(f.fifo_caps);
    send(1, " hw="); fb_print_hex(f.hw_version);
    send(1, " fence="); fb_print_hex(f.fence);
    send(1, " center="); fb_print_hex(center);
    send(1, " errno="); fb_print_hex((uint32_t)-rc);
    send(1, "\n");
    fb_texture_status(&status.diagnostics);
    return rc != 0;
}

static int fbtest(int argc, char **argv)
{
    int info = argc == 2 && equal(argv[1], "info");
    int write_rows = argc == 2 && equal(argv[1], "write");
    int kernel = argc == 2 && equal(argv[1], "kernel");
    int show = argc == 2 && equal(argv[1], "triangle");
    int three = show || (argc == 2 && equal(argv[1], "3d"));
    if (argc != 1 && !info && !write_rows && !kernel && !three) {
        send(2, "Usage: fbtest [info|write|kernel|3d|triangle]\n");
        return 2;
    }
    int fd = (int)call(2, (long)"/dev/fb0", 2, 0); /* O_RDWR */
    if (three) return fb_test_3d(fd, show);
    int mode = fd < 0 ? -1 : fb_check(fd);
    if (mode != 1 || info) {
        if (fd >= 0) call(3, fd, 0, 0);
        if (mode == 1) return send(1, "800x600 32bpp BGRX stride=3200\n");
        send(2, mode < 0 ? "Framebuffer unavailable\n" : "Unsupported framebuffer mode\n");
        return 1;
    }

    long addr = 0;
    if (!write_rows && !kernel) {
        /* PROT_READ | PROT_WRITE, MAP_SHARED, offset zero. The mapping holds
           its own reference to the framebuffer after close. */
        addr = fb_syscall6(9, 0, FB_BYTES, 3, 1, fd, 0);
        call(3, fd, 0, 0);
        if (addr <= 0) {
            send(2, "Framebuffer mapping failed. Try fbtest write.\n");
            return 1;
        }
    }
    int failed = (kernel ? fb_kernel_pattern(fd) : fb_draw(fd, (volatile uint32_t *)addr)) || fb_wait();
    long release = write_rows || kernel ? call(3, fd, 0, 0) : call(11, addr, FB_BYTES, 0);
    if (failed || release < 0) {
        send(2, "Framebuffer I/O failed\n");
        return 1;
    }
    return 0;
}

#endif
