/* SPDX-License-Identifier: GPL-2.0-only */
#include <sys/syscall.h>
#include <time.h>

/* Grow an existing mapping with both its physical and virtual neighbors
 * occupied. A trailing slot must keep its own user checks and futex key
 * across an alias, a fork, shrink/regrowth and a final close. */
static void large_view(unsigned bytes, unsigned boundary, unsigned growth)
{
    int fd = memfd_create("large-view", MFD_CLOEXEC);
    int neighbor = memfd_create("neighbor", MFD_CLOEXEC);
    CHECK(fd >= 0 && neighbor >= 0 && !ftruncate(fd, 4096) && !ftruncate(neighbor, 4096));
    unsigned char *p = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    unsigned char *q = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, neighbor, 0);
    CHECK(p != MAP_FAILED && q != MAP_FAILED);
    p[0] = 77;
    q[0] = 99;
    CHECK(!ftruncate(fd, bytes) && p[0] == 77 && q[0] == 99);
    if ((uintptr_t)q - (uintptr_t)p == (16U << 20)) {
        CHECK(mremap(p, 4096, bytes, 0) == MAP_FAILED && errno == ENOMEM);
        CHECK(p[0] == 77 && q[0] == 99);
    }
    p = mremap(p, 4096, bytes, MREMAP_MAYMOVE);
    CHECK(p != MAP_FAILED && p[0] == 77 && q[0] == 99 && !p[bytes - 1]);
    p[bytes - 1] = 31;
    CHECK(!msync(p + boundary, bytes - boundary, MS_SYNC));
    unsigned *alias = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, boundary);
    CHECK(alias != MAP_FAILED && !*alias);
    unsigned char *tail = mmap(0, 4096, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_POPULATE, fd, bytes - 16);
    CHECK(tail != MAP_FAILED && tail[15] == 31 && !tail[16]);
    CHECK(mmap(0, 4097, PROT_READ, MAP_SHARED, fd, bytes - 16) == MAP_FAILED);
    CHECK(mmap(0, 4096, PROT_READ, MAP_SHARED, fd, bytes - 16 + 4096) == MAP_FAILED);
    tail[40] = 90;
    char extra;
    CHECK(pread(fd, &extra, 1, bytes + 24) == 0);
    CHECK(!ftruncate(fd, growth));
    CHECK(!tail[40] && tail[15] == 31 && !munmap(tail, 16));
    CHECK(ftruncate(fd, (128U << 20) + 1) == -1 && errno == EFBIG);
    CHECK(!close(fd) && !close(neighbor));
    CHECK(munmap(p + boundary, bytes - boundary) == -1 && errno == EINVAL);
    int sync[2];
    CHECK(!pipe(sync));
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!close(sync[0]));
        CHECK(q[0] == 99 && p[0] == 77 && p[bytes - 1] == 31);
        CHECK(!munmap(alias, 4096));
        CHECK(write(sync[1], "x", 1) == 1 && !close(sync[1]));
        struct timespec limit = {5, 0};
        CHECK(!syscall(SYS_futex, p + boundary, 0, 0, &limit, 0, 0));
        p[bytes - 1] = 42;
        _exit(0);
    }
    CHECK(!close(sync[1]));
    char c;
    CHECK(read(sync[0], &c, 1) == 1 && !close(sync[0]));
    int woke = 0;
    for (unsigned i = 0; i < 8192 && !woke; ++i) {
        CHECK(!syscall(SYS_futex, p, 1, 1, 0, 0, 0));
        woke = syscall(SYS_futex, alias, 1, 1, 0, 0, 0);
        if (!woke) syscall(SYS_sched_yield);
    }
    int status;
    CHECK(woke == 1 && waitpid(pid, &status, 0) == pid && !status);
    CHECK(p[bytes - 1] == 42 && q[0] == 99);
    CHECK(mremap(p, bytes, 4096, 0) == p);
    CHECK(mremap(p, 4096, bytes, 0) == p && p[bytes - 1] == 42);
    CHECK(!munmap(alias, 4096) && !munmap(p, bytes) && !munmap(q, 4096));
}

static void large_shared(void)
{
    large_view((25U << 20) + 16, 16U << 20, 32U << 20);
    /* Last of eight slots on both ABIs, including a partial final page. */
    large_view((112U << 20) + 16, 112U << 20, 128U << 20);
}
