/* SPDX-License-Identifier: GPL-2.0-only */
/* Native desktop's per-process MAP_SHARED limit and Gecko-style memfd pools. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <sched.h>
#include <sys/syscall.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "shmwindow FAIL line %d: %s (errno %d)\n", \
                __LINE__, #test, errno); \
        _exit(1); \
    } \
} while (0)

enum { SLOTS = 256, LAST = SLOTS - 1, PAGE = 4096, SMALL = 512 << 10, WINDOW = 16 << 20 };

static int create(size_t length, int seals)
{
    int fd = memfd_create("shmwindow", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && !ftruncate(fd, length));
    CHECK(!fcntl(fd, F_ADD_SEALS, seals) && fcntl(fd, F_GET_SEALS) == seals);
    return fd;
}

static unsigned char *map(int fd, size_t length)
{
    unsigned char *p = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED && (uintptr_t)p >= (3UL << 30));
    CHECK(!p[0] && !p[length - 1]);
    return p;
}

static void full(int fd)
{
    /* A second mapping of an existing fd uses no new file or storage. */
    void *result = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0);
    if (result != MAP_FAILED) fprintf(stderr, "unexpected extra slot at %p\n", result);
    CHECK(result == MAP_FAILED && errno == ENOMEM);
}

static void share(unsigned char **p, int fd)
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        full(fd);
        for (int i = 0; i < LAST; ++i) {
            CHECK(p[i][0] == i + 1 && p[i][SMALL - 1] == (unsigned char)(128 + i));
            p[i][0] += 64;
        }
        /* Only the child releases a slot. Use it to view the last page
           of the final window through a read-only alias at a file offset. */
        CHECK(!munmap(p[LAST - 1], SMALL));
        volatile unsigned char *alias = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, WINDOW - PAGE);
        CHECK(alias != MAP_FAILED && alias[PAGE - 1] == 0x9a);
        CHECK(!close(fd));
        volatile unsigned char *shared = p[LAST];
        shared[WINDOW - 1] = 0x6d;
        CHECK(alias[PAGE - 1] == 0x6d);
        /* Exit with all slots occupied to exercise teardown. */
        _exit(0);
    }
    int status;
    pid_t done;
    do done = waitpid(pid, &status, 0); while (done == -1 && errno == EINTR);
    CHECK(done == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    full(fd);
    for (int i = 0; i < LAST; ++i)
        CHECK(p[i][0] == (unsigned char)(i + 65) &&
              p[i][SMALL - 1] == (unsigned char)(128 + i));
    CHECK(p[LAST][WINDOW - 1] == 0x6d);
}

/* Growing a mapped Gecko-style pool must keep shared aliases usable even
   when a second buffer occupies its next physical page. */
static void grow_mapped(void)
{
    int fd = create(2 * PAGE, F_SEAL_SHRINK);
    int neighbor = create(PAGE, 0);
    unsigned char *base = map(fd, 2 * PAGE), *guard = map(neighbor, PAGE);
    base[PAGE + 12] = 0x5a;
    guard[0] = 0x7d;
    char path[64];
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    int ro = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(ro >= 0);
    unsigned char *view = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, ro, PAGE);
    CHECK(view != MAP_FAILED && view[12] == 0x5a && !close(ro));
    int ready[2];
    CHECK(!pipe(ready));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        struct timespec limit = {10, 0};
        CHECK(!close(ready[0]) && !close(fd));
        CHECK(write(ready[1], "r", 1) == 1);
        CHECK(!syscall(SYS_futex, view, FUTEX_WAIT, 0, &limit, NULL, 0));
        CHECK(view[12] == 0x5a && view[13] == 0xc3);
        base[PAGE + 14] = 0x6b;
        _exit(0);
    }
    char byte;
    CHECK(!close(ready[1]) && read(ready[0], &byte, 1) == 1 && !close(ready[0]));
    CHECK(!fallocate(fd, 0, 0, 5 * PAGE));
    CHECK(guard[0] == 0x7d && view[12] == 0x5a);
    CHECK(mprotect(view, PAGE, PROT_WRITE) == -1 && errno == EACCES);
    base[PAGE + 13] = 0xc3;
    long woke = 0;
    for (unsigned i = 0; i < 10000 && !woke; ++i) {
        woke = syscall(SYS_futex, base + PAGE, FUTEX_WAKE, 1, NULL, NULL, 0);
        if (!woke) sched_yield();
    }
    CHECK(woke == 1);
    int status;
    pid_t done;
    do done = waitpid(pid, &status, 0); while (done == -1 && errno == EINTR);
    CHECK(done == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(view[14] == 0x6b && base[PAGE + 14] == 0x6b);
    base = mremap(base, 2 * PAGE, 5 * PAGE, MREMAP_MAYMOVE);
    CHECK(base != MAP_FAILED && base[PAGE + 12] == 0x5a);
    for (unsigned i = 2 * PAGE; i < 5 * PAGE; ++i) CHECK(!base[i]);
    CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_GROW));
    CHECK(fallocate(fd, 0, 0, 6 * PAGE) == -1 && errno == EPERM);
    CHECK(!munmap(view, PAGE) && !munmap(base, 5 * PAGE) && !munmap(guard, PAGE));
    CHECK(!close(fd) && !close(neighbor));
}

/* Two 128 MiB objects and a 4 KiB guard leave less than a third
   object free. An unsuccessful growth must not publish the new length
   or break the existing mapping. The retry has to move its backing. */
static void pressure(void)
{
    size_t max = 8 * WINDOW;
    int a = create(max, 0), b = create(max, 0);
    int guard = create(PAGE, 0), fd = create(PAGE, 0);
    unsigned char *p = map(fd, PAGE), *q = map(guard, PAGE);
    p[23] = 45;
    q[9] = 87;
    CHECK(ftruncate(fd, max) == -1 && errno == ENOSPC);
    CHECK(lseek(fd, 0, SEEK_END) == PAGE && p[23] == 45 && q[9] == 87);
    CHECK(!close(b) && !ftruncate(fd, max));
    CHECK(p[23] == 45 && q[9] == 87);
    unsigned char *alias = mmap(NULL, max, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(alias != MAP_FAILED && alias[23] == 45 && !alias[max-1]);
    p[23] = 46;
    CHECK(alias[23] == 46);
    CHECK(!munmap(alias, max) && !munmap(p, PAGE) && !munmap(q, PAGE));
    CHECK(!close(fd) && !close(guard) && !close(a));
    puts("shared memory exhaustion, rollback and relocation OK");
}

/* Fill the end of the i386 bank with a three-slot mapping, then force
   two different relocations. Slot 64 follows a 44 GiB virtual gap. */
static void grow_across_banks(void)
{
    unsigned char *held[64];
    int small = create(PAGE, 0), fd = create(8 * WINDOW, F_SEAL_SHRINK);
    for (unsigned i = 0; i < 61; ++i) held[i] = map(small, PAGE);
    unsigned char *p = map(fd, 3 * WINDOW);
    CHECK((uintptr_t)p == (4UL << 30) - 3 * WINDOW);
    p[3 * WINDOW - 1] = 77;
    CHECK(mremap(p, 3 * WINDOW, 4 * WINDOW, 0) == MAP_FAILED && errno == ENOMEM);
    CHECK(p[3 * WINDOW - 1] == 77);
    p = mremap(p, 3 * WINDOW, 4 * WINDOW, MREMAP_MAYMOVE);
    CHECK((uintptr_t)p == (48UL << 30) && p[3 * WINDOW - 1] == 77);
    /* The three low slots vacated by mremap are first in allocation
       order. Check that they are reusable and now occupy them, so the
       next allocation really does obstruct growth of the high view. */
    for (unsigned i = 61; i < 64; ++i) {
        held[i] = map(small, PAGE);
        CHECK((uintptr_t)held[i] == (3UL << 30) + (size_t)i * WINDOW);
    }
    unsigned char *neighbor = map(small, PAGE);
    CHECK((uintptr_t)neighbor == (48UL << 30) + 4 * WINDOW);
    neighbor[11] = 91;
    CHECK(mremap(p, 4 * WINDOW, 8 * WINDOW, 0) == MAP_FAILED && errno == ENOMEM);
    p = mremap(p, 4 * WINDOW, 8 * WINDOW, MREMAP_MAYMOVE);
    CHECK(p != MAP_FAILED && p[3 * WINDOW - 1] == 77 && neighbor[11] == 91);
    p[8 * WINDOW - 1] = 53;
    CHECK(pwrite(fd, p + 8 * WINDOW - 1, 1, 0) == 1 && p[0] == 53);
    CHECK(!mprotect(p, 8 * WINDOW, PROT_READ));
    CHECK(pread(fd, p + 7 * WINDOW, 1, 0) == -1 && errno == EFAULT);
    CHECK(!munmap(p, 8 * WINDOW) && !munmap(neighbor, PAGE));
    for (unsigned i = 0; i < 64; ++i) CHECK(!munmap(held[i], PAGE));
    CHECK(!close(fd) && !close(small));
    puts("shared memory growth across 4 GiB gap and occupied slots OK");
}

int main(void)
{
    pressure();
    grow_across_banks();
    grow_mapped();
    unsigned char *p[SLOTS];
    /* Exercise the same growth and shared futex path across the 4 GiB
       boundary without creating another object for each retained mapping. */
    int hold = create(PAGE, 0);
    for (int i = 0; i < 63; ++i) p[i] = map(hold, PAGE);
    grow_mapped();
    for (int i = 0; i < 63; ++i) CHECK(!munmap(p[i], PAGE));
    CHECK(!close(hold));
    const int fixed = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    for (int i = 0; i < LAST; ++i) {
        int fd = create(SMALL, fixed);
        p[i] = map(fd, SMALL);
        uintptr_t expected = i < 64 ? (3UL << 30) + (size_t)i * WINDOW :
                                      (48UL << 30) + (size_t)(i - 64) * WINDOW;
        CHECK((uintptr_t)p[i] == expected);
        CHECK(!close(fd));
        p[i][0] = i + 1;
        p[i][SMALL - 1] = 128 + i;
    }

    /* Even discounting all aliases, the physical data exceeds the old 96 MiB. */
    struct sysinfo info;
    CHECK(!sysinfo(&info) && info.sharedram * info.mem_unit >= (size_t)LAST * SMALL);
    /* Allocate last so there is contiguous backing for in-place growth. */
    int fd = create(PAGE, F_SEAL_SHRINK);
    unsigned char *last = map(fd, PAGE);
    last[PAGE - 1] = 0x37;
    full(fd);
    CHECK(mremap(last, PAGE, WINDOW, MREMAP_MAYMOVE) == MAP_FAILED);
    CHECK(!ftruncate(fd, WINDOW));
    last = mremap(last, PAGE, WINDOW, MREMAP_MAYMOVE);
    CHECK(last != MAP_FAILED && last[PAGE - 1] == 0x37);
    p[LAST] = last;
    CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_GROW));
    CHECK(ftruncate(fd, PAGE) == -1 && errno == EPERM);
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) == -1 && errno == EBUSY);
    for (size_t offset = PAGE; offset < WINDOW; offset += PAGE) {
        CHECK(!last[offset]);
        last[offset] = 1 + offset / PAGE % 251;
    }
    /* Exercise kernel copy-in/copy-out at the high end of the last slot. */
    volatile unsigned char *shared = last;
    shared[WINDOW - 1] = 0x9a;
    CHECK(pwrite(fd, last + WINDOW - 1, 1, 0) == 1 && shared[0] == 0x9a);
    CHECK(pread(fd, last + WINDOW - 2, 1, PAGE - 1) == 1 && last[WINDOW - 2] == 0x37);
    CHECK(!mprotect(last, WINDOW, PROT_READ));
    CHECK(pread(fd, last + WINDOW - 1, 1, 0) == -1 && errno == EFAULT);
    CHECK(!mprotect(last, WINDOW, PROT_READ | PROT_WRITE));
    share(p, fd);
    for (size_t offset = PAGE; offset < WINDOW; offset += PAGE)
        CHECK(last[offset] == 1 + offset / PAGE % 251);

    /* Any leaked mapping, including the child's alias, prevents sealing. */
    CHECK(!munmap(last, WINDOW));
    CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SEAL));
    CHECK(mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED &&
          errno == EPERM);
    CHECK(!close(fd));
    for (int i = 0; i < LAST; ++i) CHECK(!munmap(p[i], SMALL));

    /* Refill every slot with a fresh zeroed object after fork and cleanup. */
    for (int i = 0; i < SLOTS; ++i) {
        fd = create(PAGE, fixed);
        p[i] = map(fd, PAGE);
        p[i][0] = i + 1;
        CHECK(!close(fd));
    }
    for (int i = 0; i < SLOTS; ++i)
        CHECK(p[i][0] == (unsigned char)(i + 1) && !munmap(p[i], PAGE));
    puts("shmwindow OK");
    return 0;
}
