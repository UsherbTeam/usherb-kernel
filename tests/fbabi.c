/* SPDX-License-Identifier: GPL-2.0-only */
/* Test-only x86-64 ELF using the build host's Linux fbdev UAPI, independent
 * of the kernel headers. Only the final UD2 should produce status 132. */
#include <linux/fb.h>
#include <asm/unistd.h>
#include <linux/mman.h>
#include <asm/fcntl.h>

#define CHECK(condition) do { if (!(condition)) sys(__NR_exit, __LINE__, 0, 0, 0, 0, 0); } while (0)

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

void _start(void)
{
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
    CHECK(call(ioctl, fd, FBIOPUT_VSCREENINFO, &v) < 0);
    CHECK(call(ioctl, fd, FBIOGET_VSCREENINFO, 0) < 0);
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
    pixels[0] = 0x346789;
    CHECK(sys(__NR_pread64, fd, (long)&sample, 4, 0, 0, 0) == 4 && sample == pixels[0]);
    CHECK(!call(close, fd, 0, 0));
    CHECK(pixels[0] == 0x346789);
    CHECK(!call(munmap, ptr, bytes, 0));
    fd = call(open, "/dev/fb0", O_RDONLY, 0);
    CHECK(fd >= 0 && call(write, fd, &pixel, 4) < 0);
    CHECK(sys(__NR_mmap, 0, bytes, rw, MAP_SHARED, fd, 0) < 0);
    ptr = sys(__NR_mmap, 0, bytes, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(ptr > 0);
    /* Leave both descriptor and mapping live: recovery must release both. */
    __asm__ volatile ("ud2");
    __builtin_unreachable();
}
