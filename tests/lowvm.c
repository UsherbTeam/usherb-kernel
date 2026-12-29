/* SPDX-License-Identifier: GPL-2.0-only */
/* Native x86-64 guest. Exercise the low reservations used by Wine, a
   process-private thread block and one live read-only memfd alias. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef NATIVE_DESKTOP
#define NATIVE_DESKTOP 1
#endif
#include "../arch.h"
#include "../desktop.h"
#include "../display.h"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "lowvm line %d failed (%s), errno %d\n", __LINE__, #x, errno); \
    _exit(1); } } while (0)
#define PAGE 4096UL
#define START 0x7f000000UL
#define END   0x7fff0000UL
#define DATA  0x7ffe0000UL
#define RW (PROT_READ | PROT_WRITE)
#define FIXED (MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED)
#define RESERVE (MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE)
#define SHARED (MAP_SHARED | MAP_FIXED)

static int sink;

/* The guest validates both syscall buffer directions even for /dev/null.
   No access to the contents of a protected page is needed. */
static void inaccessible(uintptr_t addr)
{
    CHECK(syscall(SYS_write, sink, addr, 1) == -1 && errno == EFAULT);
    CHECK(syscall(SYS_read, sink, addr, 1) == -1 && errno == EFAULT);
}

static void protected_page(uintptr_t addr)
{
    inaccessible(addr);
    CHECK(mmap((void *)addr, PAGE, RW, FIXED, -1, 0) == MAP_FAILED);
    CHECK(mprotect((void *)addr, PAGE, RW) == -1);
}

static void resize_mapping(void)
{
    volatile unsigned char *p = mmap(NULL, 4 * PAGE, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    p[0] = 42;
    p[3 * PAGE] = 77;
    CHECK(!munmap((void *)(p + PAGE), 2 * PAGE));
    CHECK(mremap((void *)p, PAGE, 3 * PAGE, 0) == p);
    CHECK(p[0] == 42 && p[PAGE] == 0 && p[2 * PAGE] == 0);
    p[PAGE] = 12;
    CHECK(mremap((void *)p, 3 * PAGE, 4 * PAGE, 0) == MAP_FAILED && errno == ENOMEM);
    CHECK(p[0] == 42 && p[PAGE] == 12 && p[3 * PAGE] == 77);
    CHECK(!mprotect((void *)(p + PAGE), PAGE, PROT_READ));
    CHECK(mremap((void *)p, 3 * PAGE, 4 * PAGE, MREMAP_MAYMOVE) == MAP_FAILED);
    CHECK(!mprotect((void *)(p + PAGE), PAGE, RW));
    /* Growth crosses a page table boundary, with an occupied neighbour. */
    volatile unsigned char *q = mremap((void *)p, 3 * PAGE, 514 * PAGE - 1, MREMAP_MAYMOVE);
    CHECK(q != MAP_FAILED && q != p);
    CHECK(q[0] == 42 && q[PAGE] == 12 && q[513 * PAGE] == 0 && p[3 * PAGE] == 77);
    inaccessible((uintptr_t)p);
    q[513 * PAGE] = 23;
    CHECK(mremap((void *)q, 514 * PAGE, PAGE, 0) == q && q[0] == 42);
    inaccessible((uintptr_t)(q + PAGE));
    CHECK(!munmap((void *)q, PAGE) && !munmap((void *)(p + 3 * PAGE), PAGE));
}

static int object(void)
{
    int fd = memfd_create("lowvm", MFD_CLOEXEC);
    CHECK(fd >= 0 && !ftruncate(fd, PAGE));
    return fd;
}

static void wait_ok(pid_t pid)
{
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

/* Fork from a file-backed browser-size mapping. Both parent and
   descendants change permissions and overlay pages in opposite orders. */
static void file_fork_mapping(void)
{
    const size_t bytes = 8UL << 20;
    const int private = MAP_PRIVATE | MAP_FIXED_NOREPLACE;
    struct sysinfo before, after;
    CHECK(!sysinfo(&before));
    int fd = memfd_create("file-snapshot", MFD_CLOEXEC);
    int replacement = object();
    CHECK(fd >= 0 && !ftruncate(fd, bytes));
    CHECK(pwrite(fd, "A", 1, 0) == 1 && pwrite(fd, "B", 1, PAGE) == 1 &&
          pwrite(fd, "Z", 1, bytes - 1) == 1 && pwrite(replacement, "X", 1, 0) == 1);
    unsigned char *region = (void *)(12UL << 30);
    int ready[2], done[2];
    CHECK(!pipe(ready) && !pipe(done));
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(mmap(region, bytes, PROT_READ, private, fd, 0) == region);
        pid_t child = fork();
        CHECK(child >= 0);
        char token;
        if (!child) {
            CHECK(write(ready[1], "r", 1) == 1 && read(done[0], &token, 1) == 1);
            CHECK(region[0] == 'A' && region[PAGE] == 'B' && region[bytes-1] == 'Z');
            pid_t sub = fork();
            CHECK(sub >= 0);
            if (!sub) {
                CHECK(!mprotect(region, PAGE, PROT_NONE) && !mprotect(region, PAGE, RW));
                CHECK(region[0] == 'A');
                region[0] = 'n';
                CHECK(mmap(region + PAGE, PAGE, PROT_READ, MAP_PRIVATE | MAP_FIXED,
                           replacement, 0) == region + PAGE && region[PAGE] == 'X');
                CHECK(!munmap(region + 2 * PAGE, bytes - 2 * PAGE));
                _exit(0);
            }
            wait_ok(sub);
            CHECK(region[0] == 'A' && region[PAGE] == 'B' && region[bytes-1] == 'Z');
            CHECK(!mprotect(region + bytes - PAGE, PAGE, RW));
            region[bytes-1] = 'c';
            _exit(0);
        }
        CHECK(read(ready[0], &token, 1) == 1);
        CHECK(mmap(region, PAGE, PROT_READ, MAP_PRIVATE | MAP_FIXED, replacement, 0) == region);
        CHECK(region[0] == 'X');
        CHECK(!mprotect(region + PAGE, PAGE, RW));
        CHECK(region[PAGE] == 'B');
        region[PAGE] = 'p';
        CHECK(!munmap(region + 2 * PAGE, PAGE));
        CHECK(write(done[1], "d", 1) == 1);
        wait_ok(child);
        CHECK(region[0] == 'X' && region[PAGE] == 'p' && region[bytes-1] == 'Z');
        CHECK(!munmap(region, bytes));
    }
    CHECK(!close(fd) && !close(replacement));
    CHECK(!close(ready[0]) && !close(ready[1]) && !close(done[0]) && !close(done[1]));
    CHECK(!sysinfo(&after) && before.freeram <= after.freeram + (1UL << 20));
    puts("guest file fork, protection, replacement and release OK");
}

/* Mirrors the lower-and-read-back used at browser worker startup. */
#define DATA_LIMIT (64UL << 20)
static void reduced_data(const char *program)
{
    struct rlimit initial, now;
    CHECK(!getrlimit(RLIMIT_DATA, &initial) && initial.rlim_cur > DATA_LIMIT);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        struct rlimit limit = {DATA_LIMIT, DATA_LIMIT}, previous;
        CHECK(!prlimit(0, RLIMIT_DATA, &limit, &previous));
        CHECK(previous.rlim_max == initial.rlim_max && previous.rlim_cur == initial.rlim_cur);
        CHECK(setrlimit(RLIMIT_DATA, &initial) < 0 && errno == EPERM);
        limit.rlim_cur++;
        CHECK(setrlimit(RLIMIT_DATA, &limit) < 0 && errno == EINVAL);
        int flags = MAP_PRIVATE | MAP_ANONYMOUS;
        size_t chunk = DATA_LIMIT * 3 / 4;
        unsigned char *region = mmap(NULL, 8UL << 30, PROT_NONE,
                                     flags | MAP_NORESERVE, -1, 0);
        CHECK(region != MAP_FAILED);
        CHECK(!mprotect(region, chunk, RW));
        region[0] = 71;
        CHECK(mprotect(region, 2 * chunk, RW) < 0 && errno == ENOMEM && region[0] == 71);
        inaccessible((uintptr_t)region + chunk);
        CHECK(mmap(region, 2 * chunk, RW, FIXED, -1, 0) == MAP_FAILED &&
              errno == ENOMEM && region[0] == 71);
        CHECK(mmap(NULL, chunk, RW, flags, -1, 0) == MAP_FAILED && errno == ENOMEM);
        CHECK(!mprotect(region, chunk, PROT_NONE));
        for (int i = 0; i < 3; ++i) {
            unsigned char *a = mmap(NULL, chunk, RW, flags, -1, 0);
            CHECK(a != MAP_FAILED);
            a[0] = i;
            CHECK(mremap(a, chunk, 2 * chunk, MREMAP_MAYMOVE) == MAP_FAILED &&
                  errno == ENOMEM && a[0] == i);
            CHECK(!munmap(a, chunk));
        }
        CHECK(!mprotect(region, chunk, RW) && region[0] == 71);
        CHECK(!munmap(region, 8UL << 30));
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            execl(program, program, "--check-data", (char *)NULL);
            CHECK(0);
        }
        wait_ok(child);
        limit = (struct rlimit){0, DATA_LIMIT};
        CHECK(!setrlimit(RLIMIT_DATA, &limit));
        long brk0 = syscall(SYS_brk, 0);
        CHECK(brk0 > 0 && syscall(SYS_brk, brk0 + PAGE) == brk0);
        void *ro = mmap(NULL, PAGE, PROT_READ, flags, -1, 0);
        CHECK(ro != MAP_FAILED);
        CHECK(mprotect(ro, PAGE, RW) == -1 && errno == ENOMEM);
        CHECK(mmap(NULL, PAGE, RW, flags, -1, 0) == MAP_FAILED && errno == ENOMEM);
        CHECK(!munmap(ro, PAGE));
        _exit(0);
    }
    wait_ok(pid);
    CHECK(!getrlimit(RLIMIT_DATA, &now) && now.rlim_cur == initial.rlim_cur &&
          now.rlim_max == initial.rlim_max);
    puts("guest RLIMIT_DATA, sparse reservations, fork and exec OK");
}

static void private_overlay(unsigned char *base)
{
    /* The server adds a class *after* mapping a client-side session view.
       This is observable on Linux until each page becomes private. */
    const size_t size = 4 * PAGE;
    int fd = memfd_create("private-cow", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    CHECK(fd >= 0 && !ftruncate(fd, size));
    int obstacle = object();
    unsigned char *ordinary = mmap(NULL, size, RW, MAP_SHARED, fd, 0);
    CHECK(ordinary != MAP_FAILED);
    volatile unsigned char *view = base;
    int fixed = MAP_PRIVATE | MAP_FIXED;
    CHECK(mmap(base, 3 * PAGE, RW, fixed, fd, PAGE) == base);
    CHECK(!mprotect(base, 3 * PAGE, PROT_READ));
    ordinary[PAGE] = 37;
    ordinary[2 * PAGE] = 41;
    CHECK(view[0] == 37 && view[PAGE] == 41);
    CHECK(!mprotect(base, 3 * PAGE, PROT_NONE));
    CHECK(!mprotect(base, 3 * PAGE, RW));
    /* Moving the pinned backing must retain the private-write barrier. */
    CHECK(!ftruncate(fd, 7 * PAGE));
    ordinary[PAGE] = 42;
    CHECK(view[0] == 42);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        view[0] = 63;
        CHECK(view[0] == 63 && ordinary[PAGE] == 42);
        ordinary[2 * PAGE] = 67;
        CHECK(view[PAGE] == 67);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(view[0] == 42 && view[PAGE] == 67);
    view[0] = 70;
    CHECK(ordinary[PAGE] == 42);
    ordinary[PAGE] = 123;
    CHECK(view[0] == 70);
    int input[2];
    CHECK(!pipe(input) && write(input[1], "M", 1) == 1);
    CHECK(read(input[0], base + PAGE, 1) == 1);
    CHECK(view[PAGE] == 'M' && ordinary[2 * PAGE] == 67);
    CHECK(!close(input[0]) && !close(input[1]) && !close(obstacle) && !close(fd));
    ordinary[3 * PAGE] = 91;
    CHECK(view[2 * PAGE] == 91);
    CHECK(!munmap(ordinary, size) && view[2 * PAGE] == 91);
    CHECK(mmap(base, 3 * PAGE, PROT_NONE, FIXED, -1, 0) == base);
    puts("guest private memfd live reads, COW on fork, user and kernel writes OK");
}

static void shared_overlay(unsigned char *base)
{
    /* A large IPC object may have an incomplete final physical page.
     * Its zero-filled tail is accessible, but the next page is not. */
    const size_t last_page = 25U << 20;
    int channel = memfd_create("channel", MFD_CLOEXEC);
    CHECK(channel >= 0 && !ftruncate(channel, last_page + 16));
    CHECK(mmap(base, PAGE, RW, SHARED, channel, last_page) == base);
    CHECK(!base[100]);
    base[15] = 57;
    base[100] = 68;
    CHECK(mmap(base, PAGE + 1, RW, SHARED, channel, last_page) == MAP_FAILED);
    CHECK(base[15] == 57 && base[100] == 68);
    CHECK(!ftruncate(channel, last_page + PAGE));
    CHECK(base[15] == 57 && !base[100]);
    CHECK(mmap(base, PAGE, RW, FIXED, -1, 0) == base);
    CHECK(!close(channel));
    const size_t size = 4 * PAGE;
    int fd = memfd_create("overlay", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    CHECK(fd >= 0 && !ftruncate(fd, size));
    int blocker = object();
    unsigned char *ordinary = mmap(NULL, size, RW, MAP_SHARED, fd, 0);
    CHECK(ordinary != MAP_FAILED);
    ordinary[0] = 12;
    ordinary[PAGE] = 19;
    ordinary[2*PAGE] = 22;
    ordinary[3*PAGE] = 23;
    CHECK(mmap(base, 3 * PAGE, RW, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, PAGE)
          == MAP_FAILED && errno == EEXIST);
    CHECK(mmap(base, 3 * PAGE, RW, SHARED, fd, PAGE) == base);
    CHECK(base[0] == 19 && base[PAGE] == 22 && base[2*PAGE] == 23);
    CHECK(syscall(SYS_write, sink, base, 3 * PAGE) == 3 * PAGE);
    CHECK(mmap(base, size, RW, SHARED, fd, PAGE) == MAP_FAILED && base[0] == 19);
    CHECK(mprotect(base, PAGE, PROT_EXEC | PROT_READ) == -1 && errno == EACCES);
    CHECK(!mprotect(base + PAGE, PAGE, PROT_NONE));
    unsigned char backing[4];
    CHECK(!mincore(ordinary, size, backing) && backing[0] && backing[3]);
    CHECK(!mincore(base, 3 * PAGE, backing) && backing[0] && backing[1] && backing[2]);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!ftruncate(fd, 16 * PAGE));
        CHECK(!close(fd));
        inaccessible((uintptr_t)base + PAGE);
        CHECK(!mprotect(base + PAGE, PAGE, RW) && base[PAGE] == 22);
        base[PAGE] = 41;
        CHECK(mmap(base + PAGE, PAGE, RW, FIXED, -1, 0) == base + PAGE);
        CHECK(!base[PAGE] && ordinary[2*PAGE] == 41);
        base[0]++;
        base[2*PAGE]++;
        _exit(0);
    }
    wait_ok(pid);
    CHECK(!close(blocker) && !mprotect(base + PAGE, PAGE, RW));
    CHECK(base[0] == 20 && base[PAGE] == 41 && base[2*PAGE] == 24);
    CHECK(ordinary[0] == 12 && ordinary[PAGE] == 20 && ordinary[3*PAGE] == 24);
    CHECK(!munmap(ordinary, size));
    CHECK(!munmap(base + PAGE, PAGE));
    CHECK(ftruncate(fd, 0) == -1 && errno == EBUSY);
    CHECK(mmap(base + PAGE, PAGE, RW, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0)
          == base + PAGE && base[PAGE] == 12);
    CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE));
    CHECK(mmap(base, PAGE, RW, SHARED, fd, 0) == MAP_FAILED && errno == EPERM);
    CHECK(base[0] == 20 && base[2*PAGE] == 24);
    CHECK(mmap(base, PAGE, PROT_READ, SHARED, fd, 0) == base && base[0] == 12);
    CHECK(!close(fd));
    CHECK(mprotect(base, PAGE, RW) == -1 && errno == EACCES);
    ((volatile unsigned char *)base)[PAGE] = 27;
    CHECK(*(volatile unsigned char *)base == 27);
    CHECK(mmap(base, 3 * PAGE, PROT_NONE, FIXED, -1, 0) == base);
    CHECK(!mprotect(base, 3 * PAGE, RW) && !base[0] && !base[PAGE] && !base[2*PAGE]);
    puts("guest high shared mappings, offsets, relocation and release OK");
}

/* Reserve the full x64 V8 cage plus both guards and the alignment
 * slop used by its POSIX allocator. Use an unaligned address hint so
 * both trims are observable even when the map starts out empty. */
static void wide_browser_mapping(const char *program)
{
    const size_t gib = 1UL << 30, align = 4 * gib, span = 1376 * gib;
    const size_t extra = align - PAGE;
    const int anon = MAP_PRIVATE | MAP_ANONYMOUS;
    struct sysinfo before, after;
    CHECK(!sysinfo(&before));
    void *start = (void *)(1024 * gib + 2 * PAGE);
    unsigned char *p = mmap(start, span + extra, PROT_NONE,
                            anon | MAP_NORESERVE, -1, 0);
    CHECK(p == start);
    uintptr_t base = ((uintptr_t)p + align - 1) & ~(align - 1);
    size_t prefix = base - (uintptr_t)p;
    CHECK(prefix > 0 && prefix < extra);
    CHECK(!munmap(p, prefix));
    p = (unsigned char *)base;
    CHECK(!munmap(p + span, extra - prefix));
    CHECK(!sysinfo(&after) && before.freeram <= after.freeram + (1UL << 20));
    CHECK(mmap(p, span, PROT_NONE, RESERVE, -1, 0) == MAP_FAILED && errno == EEXIST);
    inaccessible(base);
    inaccessible(base + span - PAGE);
    /* Touch adjacent pages straddling a PML4 boundary. Check syscall
     * pre-fault and hardware page faults against the same permissions. */
    unsigned char *mid = (unsigned char *)(1536 * gib - PAGE);
    unsigned char resident[3];
    CHECK(!mincore(mid, 3 * PAGE, resident) && !resident[0] && !resident[1] && !resident[2]);
    CHECK(!mprotect(mid, 3 * PAGE, RW));
    CHECK(syscall(SYS_write, sink, mid, 2 * PAGE) == 2 * PAGE);
    mid[0] = 17;
    mid[PAGE] = 23;
    mid[2 * PAGE] = 42;
    CHECK(!mprotect(mid, 3 * PAGE, PROT_NONE));
    CHECK(!mincore(mid, 3 * PAGE, resident) && resident[0] && resident[1] && resident[2]);
    inaccessible((uintptr_t)mid + PAGE);
    CHECK(!mprotect(mid, 3 * PAGE, RW));
    CHECK(mid[0] == 17 && mid[PAGE] == 23 && mid[2 * PAGE] == 42);
    CHECK(!madvise(mid + PAGE, PAGE, MADV_DONTNEED));
    CHECK(!mincore(mid, 3 * PAGE, resident) && resident[0] && !resident[1] && resident[2]);
    puts("guest mincore pinned, sparse and discarded pages OK");
    CHECK(mid[0] == 17 && !mid[PAGE] && mid[2 * PAGE] == 42);
    mid[PAGE] = 81;
    CHECK(mmap(mid + PAGE, PAGE, RW, FIXED, -1, 0) == mid + PAGE);
    CHECK(mid[0] == 17 && !mid[PAGE] && mid[2 * PAGE] == 42);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(mid[0] == 17 && mid[2 * PAGE] == 42);
        mid[0] = 55;
        CHECK(!munmap(mid + PAGE, 2 * PAGE));
        execl(program, program, "--clean", (char *)NULL);
        CHECK(0);
    }
    wait_ok(pid);
    CHECK(mid[0] == 17 && mid[2 * PAGE] == 42);
    CHECK(!munmap(mid + PAGE, PAGE));
    CHECK(mprotect(mid, 3 * PAGE, PROT_NONE) == -1 && errno == ENOMEM);
    CHECK(mid[0] == 17 && mid[2 * PAGE] == 42);
    CHECK(mmap(mid + PAGE, PAGE, RW, RESERVE, -1, 0) == mid + PAGE);
    CHECK(!mid[PAGE]);
    /* PE section overlays must be possible inside a reserved range.
       A failed, read-only or no-exec replacement must preserve its neighbours. */
    int image = open(program, O_RDONLY | O_CLOEXEC);
    CHECK(image >= 0);
    unsigned char *section = mid + PAGE;
    int fixed = MAP_PRIVATE | MAP_FIXED;
    CHECK(mmap(section, PAGE, RW, fixed, image, 0) == section);
    CHECK(!memcmp(section, "\177ELF", 4) && mid[0] == 17 && mid[2 * PAGE] == 42);
    section[0] = 45;
    CHECK(mmap(section, PAGE, PROT_READ, fixed, -1, 0) == MAP_FAILED && section[0] == 45);
    CHECK(mmap(section, PAGE, PROT_READ, MAP_SHARED | MAP_FIXED, image, 0) == section);
    CHECK(!close(image) && section[0] == 127);
    CHECK(!mprotect(section, PAGE, PROT_NONE) && !mprotect(section, PAGE, PROT_READ));
    CHECK(mprotect(section, PAGE, RW) == -1 && errno == EACCES);
    CHECK(madvise(section, PAGE, MADV_DONTNEED) == -1 && section[0] == 127);
    int sealed = memfd_create("guard", 8); /* MFD_NOEXEC_SEAL */
    CHECK(sealed >= 0 && write(sealed, "guard", 5) == 5);
    CHECK(mmap(section, PAGE, PROT_READ, fixed, sealed, 0) == section);
    CHECK(!close(sealed) && !memcmp(section, "guard", 5) && !section[5]);
    CHECK(!mprotect(section, PAGE, RW));
    CHECK(mprotect(section, PAGE, PROT_READ | PROT_EXEC) == -1 && errno == EACCES);
    CHECK(mid[0] == 17 && mid[2 * PAGE] == 42);
    puts("guest high file overlays and permission preservation OK");
    private_overlay(mid);
    shared_overlay(mid);
    CHECK(!mprotect(mid + PAGE, PAGE, PROT_NONE));
    CHECK(!madvise(mid - PAGE, PAGE * 5, MADV_DONTNEED));
    /* Ordinary PartitionAlloc-style aligned pool, without NORESERVE. */
    unsigned char *pool = mmap(NULL, 64 * gib - PAGE, PROT_NONE, anon, -1, 0);
    CHECK(pool != MAP_FAILED);
    size_t skip = (-(uintptr_t)pool) & (32 * gib - 1);
    CHECK(!mprotect(pool + skip, 32 * gib, RW));
    pool[skip] = 70;
    pool[skip + 32 * gib - 1] = 71;
    CHECK(pool[skip] == 70 && pool[skip + 32 * gib - 1] == 71);
    CHECK(!munmap(pool, 64 * gib - PAGE));
    CHECK(!munmap(p, span));
    inaccessible((uintptr_t)mid);
    CHECK(!sysinfo(&after) && before.freeram <= after.freeram + (2UL << 20));
    CHECK(mmap((void *)((1UL << 47) - PAGE), 2 * PAGE, RW, FIXED, -1, 0) == MAP_FAILED);
    puts("guest V8-size 1376 GiB and PartitionAlloc-size sparse maps OK");
}

int main(int argc, char **argv)
{
    CHECK(getuid() == DESKTOP_UID && sizeof(void *) == 8);
    sink = open("/dev/null", O_RDWR | O_CLOEXEC);
    CHECK(sink >= 0);
    inaccessible(DATA);
    inaccessible(START);
    inaccessible((1536UL << 30) - PAGE);
    if (argc == 2 && !strcmp(argv[1], "--clean")) return 0;
    if (argc == 2 && !strcmp(argv[1], "--check-data")) {
        struct rlimit r;
        CHECK(!getrlimit(RLIMIT_DATA, &r) && r.rlim_cur == DATA_LIMIT && r.rlim_max == DATA_LIMIT);
        CHECK(mmap(NULL, DATA_LIMIT + PAGE, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED &&
              errno == ENOMEM);
        return 0;
    }
    CHECK(argc == 1);
    reduced_data(argv[0]);
    resize_mapping();
    file_fork_mapping();
    for (unsigned i = 0; i < 2; ++i) {
        unsigned char *region = (void *)(i ? 12UL << 30 : 156UL << 20);
        size_t span = 4 * PAGE;
        CHECK(mmap(region, span, PROT_NONE, RESERVE, -1, 0) == region);
        private_overlay(region);
        shared_overlay(region);
        CHECK(!munmap(region, span));
    }
    puts("guest ordinary memfd live views and shared aliases OK");
    wide_browser_mapping(argv[0]);
    protected_page((uintptr_t)MNT_POOL_MIB << 20);
    protected_page((uintptr_t)NATIVE_SPACES_MIB << 20);
    protected_page((uintptr_t)NATIVE_DISK_ALIAS_GIB << 30);
    protected_page(64UL << 30); /* upper RAM supervisor alias */
    protected_page(FB_KERNEL);
    protected_page(FB_KERNEL + FB_WINDOW - PAGE);
    protected_page(FB_USER);
    protected_page(START - PAGE);
    protected_page(END);
    protected_page(2UL << 30); /* i386's private window */
    CHECK(mmap((void *)(START - PAGE), 2 * PAGE, RW, FIXED, -1, 0) == MAP_FAILED);
    CHECK(mmap((void *)(END - PAGE), 2 * PAGE, RW, FIXED, -1, 0) == MAP_FAILED);

    void *base = (void *)START;
    void *data = (void *)DATA;
    int fd = object(), blocker = object();
    CHECK(mmap(data, PAGE, PROT_READ, SHARED, fd, 0) == MAP_FAILED);
    CHECK(mmap(base, END - START, PROT_NONE, RESERVE, -1, 0) == base);
    CHECK(mmap(data, PAGE, PROT_NONE, RESERVE, -1, 0) == MAP_FAILED && errno == EEXIST);
    inaccessible(DATA);
    for (unsigned i = 0; i < 8; ++i) {
        void *first = (void *)(START + i * (2UL << 20));
        CHECK(!mprotect(first, PAGE, RW));
        CHECK(!*(volatile uint32_t *)first);
        *(volatile uint32_t *)first = i + 1;
    }
    void *teb = (void *)(DATA - 0x20000);
    CHECK(mmap(teb, 0x20000, RW, FIXED, -1, 0) == teb);
    CHECK(!*(volatile uint32_t *)teb);
    *(volatile uint32_t *)teb = 41;
    CHECK(mprotect(teb, PAGE, PROT_EXEC) == -1);
    CHECK(mmap(data, PAGE, PROT_EXEC, FIXED, -1, 0) == MAP_FAILED);
    CHECK(mmap(data, PAGE, PROT_READ, FIXED, -1, 0) == data);
    volatile const uint32_t *reader = data;
    CHECK(!*reader);
    CHECK(mmap(data, PAGE, RW, SHARED, fd, 0) == MAP_FAILED);
    CHECK(mmap(data, PAGE, PROT_EXEC, SHARED, fd, 0) == MAP_FAILED);
    CHECK(mmap(data, 2 * PAGE, PROT_READ, SHARED, fd, 0) == MAP_FAILED);
    CHECK(mmap(data, PAGE, PROT_READ, SHARED, fd, PAGE) == MAP_FAILED);
    CHECK(mmap(data, PAGE, PROT_READ, SHARED, sink, 0) == MAP_FAILED);
    CHECK(mmap(teb, PAGE, PROT_READ, SHARED, fd, 0) == MAP_FAILED);
    CHECK(!*reader && *(volatile uint32_t *)teb == 41);
    volatile uint32_t *writer = mmap(NULL, PAGE, RW, MAP_SHARED, fd, 0);
    CHECK(writer != MAP_FAILED);
    *writer = 42;
    CHECK(mmap(data, PAGE, PROT_READ, SHARED, fd, 0) == data && *reader == 42);
    CHECK(mprotect(data, PAGE, RW) == -1);
    CHECK(mprotect(data, PAGE, PROT_EXEC) == -1);
    CHECK(syscall(SYS_read, sink, DATA, 1) == -1 && errno == EFAULT);
    CHECK(syscall(SYS_write, sink, DATA, 1) == 1);
    CHECK(madvise(data, PAGE, MADV_DONTNEED) == -1);
    CHECK(mmap(teb, 0x21000, RW, FIXED, -1, 0) == MAP_FAILED && *reader == 42);

    /* A neighboring object blocks in-place growth on a clean SHM pool.
       Both the sleeping parent and child must follow any relocation. */
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(*reader == 42 && *(volatile uint32_t *)teb == 41);
        *(volatile uint32_t *)teb = 99;
        CHECK(!mprotect(data, PAGE, PROT_NONE));
        CHECK(!ftruncate(fd, 16 * PAGE));
        inaccessible(DATA);
        CHECK(!mprotect(data, PAGE, PROT_READ));
        CHECK(!close(fd));
        *writer = 43;
        CHECK(*reader == 43);
        execl(argv[0], argv[0], "--clean", (char *)NULL);
        CHECK(0);
    }
    wait_ok(pid);
    CHECK(*reader == 43 && *writer == 43 && *(volatile uint32_t *)teb == 41);
    for (unsigned i = 0; i < 8; ++i)
        CHECK(*(volatile uint32_t *)(START + i * (2UL << 20)) == i + 1);
    CHECK(!munmap((void *)writer, PAGE));
    CHECK(ftruncate(fd, 0) == -1 && errno == EBUSY);
    CHECK(!munmap(base, END - START));
    inaccessible(DATA);
    inaccessible(START);
    CHECK(!ftruncate(fd, 0));
    CHECK(!close(fd) && !close(blocker));
    CHECK(mmap(data, PAGE, RW, RESERVE, -1, 0) == data);
    CHECK(!*reader && !munmap(data, PAGE));
    puts("guest lowvm OK");
    return 0;
}
