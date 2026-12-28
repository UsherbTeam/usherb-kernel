/* SPDX-License-Identifier: GPL-2.0-only */
/* Native guest test. Run as desktopuser /usr/bin/devshm. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

enum { PAGE = 4096, BYTES = PAGE * 2 };
static char name[64], path[96], nested[112];
static pid_t parent;
static int owned = -1;

static int same_file(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static void failure(int line, const char *test)
{
    int error = errno;
    if (getpid() == parent && owned >= 0) {
        struct stat fdinfo, info;
        if (!fstat(owned, &fdinfo) && !stat(path, &info) && same_file(&fdinfo, &info))
            shm_unlink(name);
    }
    fprintf(stderr, "devshm line %d failed (%s), errno %d\n", line, test, error);
    _exit(1);
}

#define CHECK(expr) do { if (!(expr)) failure(__LINE__, #expr); } while (0)
#define NOEXEC(expr) CHECK((expr) && (errno == EACCES || errno == EPERM))

static void missing(void)
{
    CHECK(shm_open(name, O_RDONLY, 0) == -1 && errno == ENOENT);
    CHECK(open(nested, O_RDONLY) == -1 && errno == ENOENT);
}

static struct stat identity(int fd)
{
    struct stat info, fdinfo;
    CHECK(!stat(path, &info) && !fstat(fd, &fdinfo));
    CHECK(S_ISREG(info.st_mode) && S_ISREG(fdinfo.st_mode));
    CHECK(info.st_size == BYTES && fdinfo.st_size == BYTES);
    CHECK(same_file(&info, &fdinfo));
    return info;
}

static void child(int inherited, unsigned char *old, const struct stat *expected)
{
    /* Neither the inherited mapping nor its descriptor may satisfy this test. */
    CHECK(!munmap(old, BYTES) && !close(inherited));
    int ro = shm_open(name, O_RDONLY, 0);
    CHECK(ro >= 0);
    struct stat info = identity(ro);
    CHECK(same_file(&info, expected));
    unsigned char *p = mmap(NULL, BYTES, PROT_READ, MAP_SHARED, ro, 0);
    CHECK(p != MAP_FAILED && p[17] == 0x31 && p[BYTES - 1] == 0x74);
    CHECK(mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED &&
          errno == EACCES);
    CHECK(!close(ro));
    int rw = shm_open(name, O_RDWR, 0);
    CHECK(rw >= 0);
    unsigned char *q = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
    CHECK(q != MAP_FAILED && q[17] == 0x31 && q[BYTES - 1] == 0x74);
    CHECK(!close(rw));
    q[PAGE + 29] = 0xb7;
    CHECK(p[PAGE + 29] == 0xb7);
    CHECK(!munmap(q, BYTES) && !munmap(p, BYTES));
    _exit(0);
}

static void anonymous_shared(void)
{
    int flags = MAP_SHARED | MAP_ANONYMOUS;
    unsigned char *p = mmap(NULL, BYTES - 1, PROT_READ | PROT_WRITE,
                            flags | MAP_NORESERVE, -1, 0);
    CHECK(p != MAP_FAILED && !p[12] && !p[PAGE + 1]);
    p[12] = 37;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(p[12] == 37);
        p[PAGE + 1] = 91;
        CHECK(!munmap(p, BYTES));
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(p[PAGE + 1] == 91);
    NOEXEC(mprotect(p, BYTES, PROT_READ | PROT_EXEC) < 0);
    CHECK(mmap(p, BYTES, PROT_READ, flags | MAP_FIXED, -1, 0) == MAP_FAILED);
    CHECK(p[12] == 37 && !munmap(p, BYTES));
    p = mmap(NULL, BYTES, PROT_READ, flags | MAP_POPULATE, -1, 0);
    CHECK(p != MAP_FAILED && !p[12] && !p[PAGE + 1]);
    CHECK(!munmap(p, BYTES));
    puts("guest anonymous shared fork OK");
}

int main(void)
{
    CHECK(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID);
    parent = getpid();
    snprintf(name, sizeof name, "/usherb-devshm-%ld", (long)parent);
    snprintf(path, sizeof path, "/dev/shm%s", name);
    snprintf(nested, sizeof nested, "%s/nested", path);
    struct statfs fs;
    CHECK(!statfs("/dev/shm", &fs) && fs.f_type == TMPFS_MAGIC);
    anonymous_shared();
    missing();
    int fd = owned = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    CHECK(shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600) == -1 && errno == EEXIST);
    CHECK(open(nested, O_RDONLY) == -1 && errno == ENOTDIR);
    CHECK(!ftruncate(fd, BYTES));
    struct stat first = identity(fd);
    /* A named object must survive closing its only descriptor. */
    CHECK(!close(fd));
    owned = -1;
    fd = owned = shm_open(name, O_RDWR, 0);
    CHECK(fd >= 0);
    struct stat reopened = identity(fd);
    CHECK(same_file(&first, &reopened));
    int rx = PROT_READ | PROT_EXEC;
    NOEXEC(mmap(NULL, BYTES, rx, MAP_SHARED, fd, 0) == MAP_FAILED);
    NOEXEC(mmap(NULL, BYTES, rx, MAP_PRIVATE, fd, 0) == MAP_FAILED);
    unsigned char *old = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(old != MAP_FAILED);
    NOEXEC(mprotect(old, BYTES, rx) == -1);
    old[17] = 0x31;
    old[BYTES - 1] = 0x74;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) child(fd, old, &first);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(old[PAGE + 29] == 0xb7);
    CHECK(!shm_unlink(name));
    owned = -1;
    missing();

    int fresh = owned = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fresh >= 0 && !ftruncate(fresh, BYTES));
    struct stat second = identity(fresh), stale;
    CHECK(!same_file(&first, &second));
    CHECK(!fstat(fd, &stale) && same_file(&first, &stale));
    unsigned char *p = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fresh, 0);
    CHECK(p != MAP_FAILED && !p[17] && !p[PAGE + 29] && !p[BYTES - 1]);
    p[17] = 0x99;
    CHECK(old[17] == 0x31 && old[PAGE + 29] == 0xb7 && old[BYTES - 1] == 0x74);
    unsigned char byte = 0x56;
    CHECK(pwrite(fd, &byte, 1, 17) == 1 && old[17] == 0x56 && p[17] == 0x99);
    CHECK(!close(fd));
    CHECK(!shm_unlink(name));
    owned = -1;
    CHECK(!close(fresh));
    missing();
    CHECK(old[17] == 0x56 && p[17] == 0x99);
    CHECK(!munmap(old, BYTES) && !munmap(p, BYTES));
    puts("guest devshm OK");
    return 0;
}
