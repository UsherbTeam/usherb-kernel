/* SPDX-License-Identifier: GPL-2.0-only */
/* Native desktop's per-process MAP_SHARED limit and Gecko-style memfd pools. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "shmwindow FAIL line %d: %s (errno %d)\n", \
                __LINE__, #test, errno); \
        _exit(1); \
    } \
} while (0)

enum { SLOTS = 64, LAST = SLOTS - 1, PAGE = 4096, SMALL = 1 << 20, WINDOW = 16 << 20 };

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
            CHECK(p[i][0] == i + 1 && p[i][SMALL - 1] == 128 + i);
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
        /* Exit with all 64 slots occupied to exercise teardown. */
        _exit(0);
    }
    int status;
    pid_t done;
    do done = waitpid(pid, &status, 0); while (done == -1 && errno == EINTR);
    CHECK(done == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    full(fd);
    for (int i = 0; i < LAST; ++i)
        CHECK(p[i][0] == i + 65 && p[i][SMALL - 1] == 128 + i);
    CHECK(p[LAST][WINDOW - 1] == 0x6d);
}

int main(void)
{
    unsigned char *p[SLOTS];
    const int fixed = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    for (int i = 0; i < LAST; ++i) {
        int fd = create(SMALL, fixed);
        p[i] = map(fd, SMALL);
        CHECK((uintptr_t)p[i] == (3UL << 30) + (size_t)i * WINDOW);
        CHECK(!close(fd));
        p[i][0] = i + 1;
        p[i][SMALL - 1] = 128 + i;
    }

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
        CHECK(p[i][0] == i + 1 && !munmap(p[i], PAGE));
    puts("shmwindow OK");
    return 0;
}
