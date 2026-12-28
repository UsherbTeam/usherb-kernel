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
    CHECK(!munmap(p, 8192));
    struct fb3d_frame f = {0};
    int ret = ioctl(fd, USHERB_FB_3D, &f);
    CHECK((!ret || (ret == -1 && errno == EOPNOTSUPP)) && !f.fence);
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
