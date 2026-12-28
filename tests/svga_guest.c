/* SPDX-License-Identifier: GPL-2.0-only */
/* Native guest test. Parent owns scanout. UID 1000 gets only the render ioctl. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"
#include "../fb3d.h"
#include "../fb_draw.h"

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define ERROR(expr, code) ((expr) == -1 && errno == (code))

static int isolated(void)
{
    CHECK(syscall(USHERB_ENTER_DESKTOP) == 0 && geteuid() == DESKTOP_UID);
    CHECK(ERROR(open("/dev/fb0", O_RDWR), EACCES));
    CHECK(ERROR(open(USHERB_3D_DEVICE, O_RDONLY), EACCES));
    int fd = open(USHERB_3D_DEVICE, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    struct stat st;
    CHECK(!fstat(fd, &st) && S_ISCHR(st.st_mode));
    char byte = 0;
    CHECK(ERROR(read(fd, &byte, 1), EINVAL));
    CHECK(ERROR(write(fd, &byte, 1), EINVAL));
    CHECK(ERROR(lseek(fd, 0, SEEK_SET), ESPIPE));
    CHECK(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED);
    struct fb_draw_op draw = {.op = USHERB_FB_CLEAR};
    CHECK(ERROR(ioctl(fd, USHERB_FB_DRAW, &draw), ENOTTY));
    CHECK(ERROR(ioctl(fd, 0x4601, &draw), ENOTTY)); /* FBIOPUT_VSCREENINFO */
    CHECK(ERROR(ioctl(fd, USHERB_FB_3D, (void *)0), EFAULT));
    CHECK(ERROR(ioctl(fd, USHERB_FB_3D, (void *)(UINTPTR_MAX - 8)), EFAULT));
    unsigned char *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED && !mprotect(p + 4096, 4096, PROT_READ));
    CHECK(ERROR(ioctl(fd, USHERB_FB_3D, p + 4096), EFAULT));
    CHECK(ERROR(ioctl(fd, USHERB_FB_3D, p + 4096 - 8), EFAULT));
    CHECK(ERROR(ioctl(fd, USHERB_FB_3D_SIZE, p + 4096 - 40), EFAULT));
    CHECK(ERROR(ioctl(fd, USHERB_FB_3D_TEX, p + 4096 - 48), EFAULT));
    CHECK(!munmap(p, 8192));
    struct fb3d_frame f = {0};
    int ret = ioctl(fd, USHERB_FB_3D, &f);
    CHECK((!ret || (ret == -1 && errno == EOPNOTSUPP)) && !f.fence);
    struct fb3d_frame_size sized = {0};
    int sized_result = ioctl(fd, USHERB_FB_3D_SIZE, &sized);
    CHECK(sized_result == ret && (!ret || errno == EOPNOTSUPP) && !sized.frame.fence);
    struct fb3d_texture tex = {0};
    int tex_result = ioctl(fd, USHERB_FB_3D_TEX, &tex);
    CHECK((!tex_result || (tex_result == -1 && errno == EOPNOTSUPP)) &&
          !tex.view.frame.fence && (!ret || tex_result));
    CHECK(tex_result ? tex.diagnostics.reason > FB3D_ELIGIBLE :
          tex.diagnostics.reason == FB3D_ELIGIBLE && tex.diagnostics.vram_bytes >= (16u << 20));
    if (!ret) {
        static uint32_t tile[FB3D_BYTES / 4];
        static const struct fb3d_vertex tri[] = {
            {-768,-768,512,0x00d090}, {768,-768,512,0x00d090}, {0,768,512,0x00d090}
        };
        f.count = 1;
        f.vertices = UINT64_MAX - 3;
        f.pixels = (uintptr_t)tile;
        CHECK(ERROR(ioctl(fd, USHERB_FB_3D, &f), EFAULT));
        f.vertices = (uintptr_t)tri;
        f.pixels = UINT64_MAX - 3;
        CHECK(ERROR(ioctl(fd, USHERB_FB_3D, &f), EFAULT));
        f.pixels = (uintptr_t)tile;
        CHECK(!ioctl(fd, USHERB_FB_3D, &f) && f.fence);
        CHECK((tile[128 * FB3D_EDGE + 128] & 0x00ffffff) == 0x00d090);
        static uint32_t image[800 * 600];
        static const struct fb3d_clip_vertex clip[] = {
            {-49152,-49152,32768,65536,0xa050d0},
            { 49152,-49152,32768,65536,0xa050d0},
            {     0, 49152,32768,65536,0xa050d0}
        };
        sized.frame.count = 1;
        sized.frame.vertices = (uintptr_t)clip;
        sized.frame.pixels = (uintptr_t)image;
        sized.width = 801;
        sized.height = 600;
        CHECK(ERROR(ioctl(fd, USHERB_FB_3D_SIZE, &sized), EINVAL));
        sized.width = 800;
        CHECK(!ioctl(fd, USHERB_FB_3D_SIZE, &sized) && sized.frame.fence &&
              sized.frame.fence != f.fence);
        CHECK((image[300 * 800 + 400] & 0x00ffffff) == 0xa050d0);
        CHECK(image[0] == 0xff000000 && image[800 * 600 - 1] == 0xff000000);
    }
    if (!tex_result) {
        static uint32_t pixels[256 * 256], atlas[64 * 64];
        static const uint32_t colors[] = {0xc82310, 0x02f135, 0x0422df, 0xb9ed27};
        static struct fb3d_tex_vertex quad[] = {
            {{-65536, 65536,32768,65536,0xffffff},     0,    0},
            {{ 65536, 65536,32768,65536,0xffffff}, 65536,    0},
            {{ 65536,-65536,32768,65536,0xffffff}, 65536,65536},
            {{-65536, 65536,32768,65536,0xffffff},     0,    0},
            {{ 65536,-65536,32768,65536,0xffffff}, 65536,65536},
            {{-65536,-65536,32768,65536,0xffffff},     0,65536}
        };
        for (unsigned y = 0; y < 64; ++y)
            for (unsigned x = 0; x < 64; ++x)
                atlas[64 * y + x] = colors[2 * (y / 32) + x / 32];
        tex.view.frame.count = 2;
        tex.view.width = tex.view.height = 256;
        tex.view.frame.vertices = (uintptr_t)quad;
        tex.view.frame.pixels = (uintptr_t)pixels;
        tex.tex_width = tex.tex_height = 64;
        tex.texels = UINT64_MAX - 100;
        CHECK(ERROR(ioctl(fd, USHERB_FB_3D_TEX, &tex), EFAULT));
        tex.texels = (uintptr_t)atlas;
        quad[5].v++;
        CHECK(ERROR(ioctl(fd, USHERB_FB_3D_TEX, &tex), EINVAL));
        quad[5].v--;
        CHECK(!ioctl(fd, USHERB_FB_3D_TEX, &tex) && tex.view.frame.fence &&
              tex.view.frame.fence != sized.frame.fence);
        for (unsigned i = 0; i < 4; ++i) {
            unsigned x = 48 + 128 * (i & 1), y = 72 + 128 * (i >> 1);
            CHECK(pixels[y * 256 + x] == (0xff000000u | colors[i]));
        }
        dprintf(1, "svga-guest textured quadrant readback OK fence=%u\n", tex.view.frame.fence);

        /* Same projected quad. Double w at the right edge, keeping all
           four clip coordinates proportional. At horizontal fraction t,
           perspective-correct u = t / (2 - t), so the texture midpoint
           moves from column 128 to about 171. At x=144 an affine sampler
           would choose the wrong half. Red tint independently checks MUL. */
        uint32_t previous = tex.view.frame.fence;
        for (unsigned i = 0; i < sizeof quad / sizeof quad[0]; ++i) {
            struct fb3d_clip_vertex *v = &quad[i].clip;
            v->rgb = 0xff0000;
            if (v->x > 0) {
                v->x *= 2;
                v->y *= 2;
                v->z *= 2;
                v->w *= 2;
            }
        }
        tex.view.frame.fence = 0;
        CHECK(!ioctl(fd, USHERB_FB_3D_TEX, &tex) && tex.view.frame.fence &&
              tex.view.frame.fence != previous);
        for (unsigned i = 0; i < 4; ++i) {
            unsigned x = 144 + 64 * (i & 1), y = 32 + 192 * (i >> 1);
            CHECK(pixels[y * 256 + x] == (0xff000000u | (colors[i] & 0xff0000u)));
        }
        dprintf(1, "svga-guest perspective and tint readback OK fence=%u\n",
                tex.view.frame.fence);
    } else {
        dprintf(1, "svga-guest texture unsupported, device test skipped\n");
    }
    return 0;
}

int main(void)
{
    int fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fb < 0) return 1;
    pid_t pid = fork();
    if (!pid) _exit(isolated());
    int status;
    int waited = pid > 0 && waitpid(pid, &status, 0) == pid;
    close(fb);
    if (!waited || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "svga-guest failure at line %d\n",
                waited && WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 1;
    }
    if (!ERROR(open(USHERB_3D_DEVICE, O_RDWR), ENODEV)) {
        fputs("svga-guest leaked a display reference\n", stderr);
        return 1;
    }
    puts("svga-guest isolation OK");
    return 0;
}
