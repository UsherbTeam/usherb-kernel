/* SPDX-License-Identifier: GPL-2.0-only */
/* Test-only x86-64 ELF using the build host's Linux fbdev UAPI, independent
 * of the kernel headers. Only the final UD2 should produce status 132. */
#include <linux/fb.h>
#include "../fb_draw.h"
#include <asm/unistd.h>
#include <linux/mman.h>
#include <asm/fcntl.h>
#include <asm/errno.h>

/* Keep the expected SIGILL status distinct from a failed assertion. */
#define CHECK(condition) do { if (!(condition)) \
    sys(__NR_exit, (__LINE__ & 255) == 132 ? 255 : __LINE__, 0, 0, 0, 0, 0); } while (0)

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

static void check_mode(long fd, unsigned w, unsigned h)
{
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    CHECK(!call(ioctl, fd, FBIOGET_VSCREENINFO, &v));
    CHECK(!call(ioctl, fd, FBIOGET_FSCREENINFO, &f));
    CHECK(v.xres == w && v.yres == h && v.xres_virtual == w && v.yres_virtual == h);
    CHECK(v.activate == FB_ACTIVATE_NOW && v.bits_per_pixel == 32 && !v.xoffset && !v.yoffset);
    CHECK(f.line_length == w * 4 && f.smem_len == w * h * 4);
    CHECK(!f.smem_start && !f.mmio_start);
}

static long request_mode(long fd, unsigned w, unsigned h, unsigned activate)
{
    struct fb_var_screeninfo v;
    CHECK(!call(ioctl, fd, FBIOGET_VSCREENINFO, &v));
    v.xres = v.xres_virtual = w;
    v.yres = v.yres_virtual = h;
    v.activate = activate;
    long result = call(ioctl, fd, FBIOPUT_VSCREENINFO, &v);
    if (!result) CHECK(v.xres == w && v.yres == h && v.activate == activate);
    return result;
}

/* Larger modes span multiple page-directory entries. QHD uses eight. */
static long map_large(long fd, unsigned w, unsigned h)
{
    long bytes = w * h * 4, rw = PROT_READ | PROT_WRITE;
    CHECK(!request_mode(fd, w, h, FB_ACTIVATE_NOW));
    check_mode(fd, w, h);
    CHECK(!call(lseek, fd, 0, 1));
    CHECK(call(lseek, fd, 0, 2) == bytes);
    CHECK(sys(__NR_mmap, 0, bytes + 1, rw, MAP_SHARED, fd, 0) == -EINVAL);
    long ptr = sys(__NR_mmap, 0, bytes, rw, MAP_SHARED, fd, 0);
    CHECK(ptr > 0);
    volatile unsigned *pixels = (volatile unsigned *)ptr;
    unsigned last = w * h - 1, sample = 0;
    CHECK(!pixels[0] && !pixels[last]);
    const unsigned step = (2u << 20) / sizeof *pixels;
    for (unsigned i = step; i < last; i += step) pixels[i] = i;
    for (unsigned i = step; i < last; i += step) CHECK(pixels[i] == i);
    pixels[last] = 0xabcdef;
    CHECK(sys(__NR_pread64, fd, (long)&sample, 4, bytes - 4, 0, 0) == 4);
    CHECK(sample == 0xabcdef);
    CHECK(sys(__NR_pwrite64, fd, ptr + bytes - 4, 4, 0, 0, 0) == 4);
    CHECK(pixels[0] == 0xabcdef);
    CHECK(sys(__NR_pread64, fd, ptr + bytes - 4, 5, 0, 0, 0) == -EFAULT);
    struct fb_draw_op corner = {USHERB_FB_PIXEL, 0x13579b, w - 1, h - 1, 0, 0};
    CHECK(!call(ioctl, fd, USHERB_FB_DRAW, &corner));
    CHECK(request_mode(fd, 800, 600, FB_ACTIVATE_NOW) == -EBUSY);
    check_mode(fd, w, h);
    CHECK(pixels[last] == 0x13579b && !pixels[last - 1]);
    return ptr;
}

void _start(void)
{
    long package = call(open, "/usr/bin/hello", O_RDONLY, 0);
    CHECK(package >= 0);
    long shared_ro = sys(__NR_mmap, 0, 4096, PROT_READ, MAP_SHARED, package, 0);
    CHECK(shared_ro > 0 && *(volatile unsigned *)shared_ro == 0x464c457f);
    CHECK(call(mprotect, shared_ro, 4096, PROT_WRITE) == -EACCES);
    CHECK(sys(__NR_mmap, 0, 4096, PROT_WRITE, MAP_SHARED, package, 0) == -EACCES);
    CHECK(!call(munmap, shared_ro, 4096, 0) && !call(close, package, 0, 0));
    const long bytes = 800*600*4;
    long fd = call(open, "/dev/fb0", O_RDWR, 0);
    CHECK(fd >= 0);
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    CHECK(!call(ioctl, fd, FBIOGET_FSCREENINFO, &f));
    CHECK(!call(ioctl, fd, FBIOGET_VSCREENINFO, &v));
    CHECK(f.smem_len == bytes && f.line_length == 3200 && !f.smem_start && !f.mmio_start);
    CHECK(f.visual == FB_VISUAL_TRUECOLOR && f.type == FB_TYPE_PACKED_PIXELS);
    CHECK(v.xres == 800 && v.yres == 600 && v.bits_per_pixel == 32);
    CHECK(v.red.offset == 16 && v.green.offset == 8 && v.blue.offset == 0);
    CHECK(v.red.length == 8 && v.green.length == 8 && v.blue.length == 8);
    CHECK(!v.red.msb_right && !v.green.msb_right && !v.blue.msb_right && !v.transp.length);
    CHECK(!v.xoffset && !v.yoffset && v.xres_virtual == 800 && v.yres_virtual == 600);
    CHECK(!call(ioctl, fd, FBIOPUT_VSCREENINFO, &v));
    v.activate = FB_ACTIVATE_TEST;
    v.xres_virtual = v.yres_virtual = 0;
    CHECK(!call(ioctl, fd, FBIOPUT_VSCREENINFO, &v));
    CHECK(v.xres_virtual == 800 && v.yres_virtual == 600 && v.activate == FB_ACTIVATE_TEST);
    v.bits_per_pixel = 16;
    CHECK(call(ioctl, fd, FBIOPUT_VSCREENINFO, &v) == -EINVAL);
    CHECK(!call(ioctl, fd, FBIOGET_VSCREENINFO, &v));
    CHECK(v.bits_per_pixel == 32 && v.activate == FB_ACTIVATE_NOW);
    v.red.offset = 0;
    CHECK(call(ioctl, fd, FBIOPUT_VSCREENINFO, &v) == -EINVAL);
    v.red.offset = 16;
    v.transp.length = 8;
    CHECK(call(ioctl, fd, FBIOPUT_VSCREENINFO, &v) == -EINVAL);
    v.transp.length = 0;
    v.activate = FB_ACTIVATE_VBL;
    CHECK(call(ioctl, fd, FBIOPUT_VSCREENINFO, &v) == -EINVAL);
    v.activate = FB_ACTIVATE_NOW;
    v.xres = 640;
    CHECK(call(ioctl, fd, FBIOPUT_VSCREENINFO, &v) == -EINVAL);
    v.xres = 800;
    v.yres_virtual = 1200;
    CHECK(call(ioctl, fd, FBIOPUT_VSCREENINFO, &v) == -EINVAL);
    v.yres_virtual = 600;
    CHECK(!call(ioctl, fd, FBIOPAN_DISPLAY, &v));
    v.yoffset = 1;
    CHECK(call(ioctl, fd, FBIOPAN_DISPLAY, &v) == -EINVAL);
    v.yoffset = 0;
    v.vmode = FB_VMODE_YWRAP;
    CHECK(call(ioctl, fd, FBIOPAN_DISPLAY, &v) == -EINVAL);
    CHECK(call(ioctl, fd, FBIOGET_VSCREENINFO, 0) == -EFAULT);
    CHECK(call(ioctl, fd, FBIOPUT_VSCREENINFO, 0) == -EFAULT);
    CHECK(call(ioctl, fd, FBIOPAN_DISPLAY, -1) == -EFAULT);

    __u16 red[3], green[3], blue[3], alpha[3] = {23, 24, 25};
    struct fb_cmap map = {253, 3, red, green, blue, alpha};
    CHECK(!call(ioctl, fd, FBIOGETCMAP, &map));
    CHECK(red[0] == 0xfdfd && green[1] == 0xfefe && blue[2] == 0xffff && alpha[0] == 23);
    CHECK(call(ioctl, fd, FBIOPUTCMAP, &map) == -EINVAL);
    map.len = 4;
    CHECK(call(ioctl, fd, FBIOGETCMAP, &map) == -EINVAL);
    map.len = 1;
    map.blue = 0;
    red[0] = 7;
    CHECK(call(ioctl, fd, FBIOGETCMAP, &map) == -EFAULT && red[0] == 7);
    CHECK(call(ioctl, fd, FBIOGETCMAP, 0) == -EFAULT);
    CHECK(call(ioctl, fd, FBIOPUTCMAP, 0) == -EFAULT);
    long other = call(dup, fd, 0, 0);
    CHECK(other >= 0 && !call(close, fd, 0, 0));
    fd = other;
    unsigned pixel = 0x45c0ff, sample = 0;
    CHECK(call(lseek, fd, -3, 2) == bytes - 3);
    CHECK(call(write, fd, &pixel, 4) == 3);
    CHECK(call(write, fd, &pixel, 4) < 0);
    CHECK(call(read, fd, &sample, 4) == 0);
    CHECK(sys(__NR_pread64, fd, (long)&sample, 4, bytes - 3, 0, 0) == 3);
    CHECK(sample == pixel && call(lseek, fd, 0, 1) == bytes);
    CHECK(call(lseek, fd, -1, 0) < 0);
    CHECK(sys(__NR_pwrite64, fd, (long)&pixel, 4, 3200, 0, 0) == 4);
    long rw = PROT_READ | PROT_WRITE;
    CHECK(sys(__NR_mmap, 0, bytes+1, rw, MAP_SHARED, fd, 0) < 0);
    CHECK(sys(__NR_mmap, 0, bytes, rw, MAP_SHARED, fd, 4096) < 0);
    CHECK(sys(__NR_mmap, 0, bytes, rw|PROT_EXEC, MAP_SHARED, fd, 0) < 0);
    long ptr = sys(__NR_mmap, 0, bytes, rw, MAP_SHARED, fd, 0);
    CHECK(ptr > 0);
    volatile unsigned *pixels = (volatile unsigned *)ptr;
    CHECK(pixels[800] == pixel);
    struct fb_draw_op draw = {USHERB_FB_RECT, 0x123456, -1, -1, 2, 2};
    CHECK(call(ioctl, fd, USHERB_FB_DRAW, 0) == -14);
    CHECK(!call(ioctl, fd, USHERB_FB_DRAW, &draw));
    CHECK(pixels[0] == 0x123456 && !pixels[1] && pixels[800] == pixel);
    draw = (struct fb_draw_op){USHERB_FB_RECT, 0x334477, 799, 599, 0x7fffffff, 0x7fffffff};
    CHECK(!call(ioctl, fd, USHERB_FB_DRAW, &draw));
    CHECK(pixels[800*600-1] == 0x334477 && !pixels[800*600-2]);
    draw.op = USHERB_FB_PIXEL;
    draw.x = 800;
    draw.y = 0;
    CHECK(!call(ioctl, fd, USHERB_FB_DRAW, &draw));
    CHECK(pixels[800] == pixel);
    draw.op = 0;
    CHECK(call(ioctl, fd, USHERB_FB_DRAW, &draw) == -22);
    draw.op = USHERB_FB_CLEAR;
    CHECK(!call(ioctl, fd, FBIOGET_VSCREENINFO, &v));
    CHECK(!call(ioctl, fd, FBIOPUT_VSCREENINFO, &v));
    CHECK(!call(ioctl, fd, FBIOPAN_DISPLAY, &v));
    CHECK(pixels[800] == pixel && call(lseek, fd, 0, 1) == bytes);
    pixels[0] = 0x346789;
    CHECK(sys(__NR_pread64, fd, (long)&sample, 4, 0, 0, 0) == 4 && sample == pixels[0]);
    CHECK(!call(close, fd, 0, 0));
    CHECK(pixels[0] == 0x346789);
    /* Both mappings outlive the last fd. A fork has separate pixel PTEs,
       and the child drops its own before the parent updates the same page. */
    long child = call(fork, 0, 0, 0);
    CHECK(child >= 0);
    if (!child) {
        pixels[800 * 300] = 0x246ace;
        CHECK(!call(munmap, ptr, bytes, 0));
        call(exit, 0, 0, 0);
        __builtin_unreachable();
    }
    int status = -1;
    CHECK(call(wait4, child, &status, 0) == child && !status);
    CHECK(pixels[800 * 300] == 0x246ace);
    pixels[800 * 300] = 0x13579b;
    CHECK(!call(munmap, ptr, bytes, 0));
    fd = call(open, "/dev/fb0", O_RDONLY, 0);
    CHECK(fd >= 0 && call(write, fd, &pixel, 4) < 0);
    CHECK(call(ioctl, fd, USHERB_FB_DRAW, &draw) == -9);
    CHECK(sys(__NR_mmap, 0, bytes, rw, MAP_SHARED, fd, 0) < 0);
    ptr = sys(__NR_mmap, 0, bytes, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(ptr > 0);
    CHECK(!call(munmap, ptr, bytes, 0));
    CHECK(!call(close, fd, 0, 0));

    fd = call(open, "/dev/fb0", O_RDWR, 0);
    CHECK(fd >= 0);
    CHECK(call(write, fd, &pixel, 4) == 4);
    CHECK(!request_mode(fd, 1280, 720, FB_ACTIVATE_TEST));
    CHECK(!request_mode(fd, 1920, 1080, FB_ACTIVATE_TEST));
    CHECK(request_mode(fd, 1280, 768, FB_ACTIVATE_TEST) == -EINVAL);
    check_mode(fd, 800, 600);
    CHECK(call(lseek, fd, 0, 1) == 4);
    CHECK(sys(__NR_pread64, fd, (long)&sample, 4, 0, 0, 0) == 4 && sample == pixel);
    other = call(open, "/dev/fb0", O_RDWR, 0);
    CHECK(other >= 0 && request_mode(fd, 1024, 768, FB_ACTIVATE_NOW) == -EBUSY);
    CHECK(!call(close, other, 0, 0));

    ptr = map_large(fd, 1024, 768);
    CHECK(!call(munmap, ptr, 1024 * 768 * 4, 0));
    CHECK(!request_mode(fd, 800, 600, FB_ACTIVATE_NOW));
    check_mode(fd, 800, 600);
    ptr = map_large(fd, 1280, 720);
    CHECK(!call(close, fd, 0, 0));
    CHECK(((volatile unsigned *)ptr)[1280 * 720 - 1] == 0x13579b);
    CHECK(!call(munmap, ptr, 1280 * 720 * 4, 0));

    fd = call(open, "/dev/fb0", O_RDWR, 0);
    CHECK(fd >= 0);
    check_mode(fd, 800, 600);
    long shm = call(memfd_create, "fbabi", 0, 0);
    CHECK(shm >= 0 && !call(ftruncate, shm, 4096, 0));
    long shared = sys(__NR_mmap, 0, 4096, rw, MAP_SHARED, shm, 0);
    CHECK(shared > 0);
    *(volatile unsigned *)shared = 0x87654321;
    long qhd = request_mode(fd, 2560, 1440, FB_ACTIVATE_TEST);
    check_mode(fd, 800, 600);
    if (!qhd) {
        map_large(fd, 2560, 1440);
    } else {
        /* QEMU's emulated SVGA II caps width at 2368. Standard VGA must
           exercise the full QHD path, as must any SVGA that accepts it. */
        static const char vmware[] = "Usherb SVGA II";
        for (unsigned i = 0; i < sizeof vmware; ++i) CHECK(f.id[i] == vmware[i]);
        CHECK(qhd == -EINVAL);
        CHECK(request_mode(fd, 2560, 1440, FB_ACTIVATE_NOW) == -EINVAL);
        check_mode(fd, 800, 600);
        map_large(fd, 1280, 720);
    }
    CHECK(*(volatile unsigned *)shared == 0x87654321);
    CHECK(!call(munmap, shared, 4096, 0));
    CHECK(!call(close, shm, 0, 0));
    /* Leave a large framebuffer mapping and descriptor live. tests/abi.py
       checks the default mode after SIGILL recovery on both display types. */
    __asm__ volatile ("ud2");
    __builtin_unreachable();
}
