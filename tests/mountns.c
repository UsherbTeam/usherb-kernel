/* SPDX-License-Identifier: GPL-2.0-only */
/* Native guest test. Run as desktopuser /usr/bin/mountns. The two
 * pivot_root sequences follow bubblewrap v0.9.0 bubblewrap.c and
 * bind-mount.c. The parent creates and removes its own Home fixture. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "mountns line %d failed (%s), errno %d\n", __LINE__, #x, errno); \
    _exit(1); } } while (0)
#define ELF_FILE "/bin/userns64"
#define BIND_FLAGS (MS_SILENT | MS_BIND | MS_REC)
#define RESTRICTED (MS_NOSUID | MS_NODEV)

static void verify_flock(const char *one, const char *two)
{
    int a = open(one, O_RDONLY | O_NONBLOCK);
    int b = open(two, O_RDONLY | O_NONBLOCK);
    int alias = dup(a);
    CHECK(a >= 0 && b >= 0 && alias >= 0);
    CHECK(!flock(a, LOCK_SH | LOCK_NB) && !flock(b, LOCK_SH | LOCK_NB));
    CHECK(flock(a, LOCK_EX | LOCK_NB) == -1 && errno == EAGAIN);
    CHECK(!flock(b, LOCK_EX | LOCK_NB) && !flock(b, LOCK_UN));
    CHECK(!flock(a, LOCK_EX | LOCK_NB) && !close(a));
    CHECK(flock(b, LOCK_EX | LOCK_NB) == -1 && errno == EAGAIN);
    CHECK(!close(alias) && !flock(b, LOCK_EX | LOCK_NB) && !close(b));
}

static int dir(const char *path)
{
    int fd = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0);
    return fd;
}

static void write_all(const char *path, const char *s, int flags)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC | flags, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, s, strlen(s)) == (ssize_t)strlen(s));
    CHECK(!close(fd));
}

/* A shared read must survive close and fork without granting write
   permission, even if a different alias has a writable descriptor. */
static void shared_reads(int writer)
{
    int reader = open("/freeze/sub/new", O_RDONLY);
    CHECK(reader >= 0);
    volatile unsigned char *view = mmap(NULL, 4096, PROT_READ, MAP_SHARED, reader, 0);
    CHECK(view != MAP_FAILED && view[0] == 'o' && view[15] == 0);
    CHECK(mmap(NULL, 4096, PROT_WRITE, MAP_SHARED, reader, 0) == MAP_FAILED && errno == EACCES);
    CHECK(!close(reader));
    CHECK(mprotect((void *)view, 4096, PROT_WRITE | PROT_READ) == -1 && errno == EACCES);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(pwrite(writer, "Z", 1, 15) == 1 && view[15] == 'Z');
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0 && view[15] == 'Z');
    CHECK(ftruncate(writer, 0) == -1 && errno == EBUSY);
    CHECK(pwrite(writer, "Y", 1, 8192) == 1);
    volatile unsigned char *more = mmap(NULL, 12288, PROT_READ, MAP_SHARED, writer, 0);
    CHECK(more != MAP_FAILED && more[15] == 'Z' && !more[4096] && more[8192] == 'Y');
    CHECK(pwrite(writer, "R", 1, 15) == 1 && more[15] == 'R' && view[15] == 'R');
    CHECK(!munmap((void *)more, 12288) && !munmap((void *)view, 4096));
    CHECK(!ftruncate(writer, 128));
}

/* The same inode is also reachable through a read-only mount. Check
 * that write permission, lifetime and coherency follow the right alias. */
static void shared_writes(void)
{
    const char *path = "/state/sub/new";
    int fd = open(path, O_RDWR);
    int ro = open("/freeze/sub/new", O_RDONLY);
    CHECK(fd >= 0 && ro >= 0);
    volatile unsigned char *rw = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(rw != MAP_FAILED && !close(fd));
    volatile unsigned char *reader = mmap(NULL, 4096, PROT_READ, MAP_SHARED, ro, 0);
    CHECK(reader != MAP_FAILED && *reader == 'o');
    CHECK(mmap(NULL, 4096, PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES);
    CHECK(mprotect((void *)reader, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    CHECK(mprotect((void *)rw, 4096, PROT_EXEC | PROT_READ) == -1 && errno == EACCES);
    CHECK(mount(NULL, "/state", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) == -1 &&
          errno == EPERM);
    CHECK(umount2("/state", MNT_DETACH) == -1 && errno == EPERM);
    rw[7] = 'V';
    rw[4095] = 123; /* above EOF */
    char c = 0;
    CHECK(reader[7] == 'V' && pread(ro, &c, 1, 7) == 1 && c == 'V');
    unsigned char *copy = mmap(NULL, 128, PROT_READ | PROT_WRITE, MAP_PRIVATE, ro, 0);
    CHECK(copy != MAP_FAILED && copy[7] == 'V');
#ifdef __x86_64__
    void *place = (void *)(2UL << 40);
    unsigned char *high = mmap(place, 4096, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_FIXED_NOREPLACE, ro, 0);
    CHECK(high == place && high[7] == 'V');
    high[7] = 'T';
    CHECK(reader[7] == 'V' && !munmap(high, 4096));
#endif
    copy[7] = 'P';
    CHECK(reader[7] == 'V' && !munmap(copy, 128));
    CHECK(msync((void *)rw, 4096, MS_SYNC | MS_ASYNC) == -1 && errno == EINVAL);
    CHECK(msync((void *)rw, 8192, MS_SYNC) == -1 && errno == ENOMEM);
    CHECK(!msync((void *)rw, 128, MS_SYNC));
    struct stat s;
    CHECK(!fstat(ro, &s) && s.st_size == 128);
    fd = open(path, O_RDWR);
    CHECK(fd >= 0 && !ftruncate(fd, 4096) && !rw[4095]);
    CHECK(!mprotect((void *)rw, 4096, PROT_READ));
    CHECK(!mprotect((void *)rw, 4096, PROT_READ | PROT_WRITE));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        rw[118] = 'A';
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status && reader[118] == 'A');
    CHECK(!fsync(fd) && pwrite(fd, "B", 1, 119) == 1 && rw[119] == 'B');
    rw[120] = 'C';
    CHECK(!munmap((void *)rw, 4096) && !munmap((void *)reader, 4096));
    char buf[3];
    CHECK(pread(ro, buf, 3, 118) == 3 && !memcmp(buf, "ABC", 3));
    CHECK(pread(ro, &c, 1, 7) == 1 && c == 'V');
    /* Only the exiting child owns this writable mapping. */
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        rw = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        CHECK(rw != MAP_FAILED && !close(fd));
        rw[12] = 'E';
        _exit(0);
    }
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(pread(ro, &c, 1, 12) == 1 && c == 'E');
    CHECK(!ftruncate(fd, 128) && !close(ro) && !close(fd));
}

/* SQLite's unix VFS grows a read-only shared view with MREMAP_MAYMOVE.
   The original descriptor can be gone by then. Exercise a nonzero file
   offset, relocation under competing allocations, COW-free aliasing and
   the final partial page without exposing the next page. */
static void remap_file(int writer)
{
    const size_t page = 4096, offset = 4096, end = (17UL << 20) + 77;
    CHECK(!ftruncate(writer, offset + page));
    CHECK(pwrite(writer, "M", 1, offset) == 1);
    int ro = open("/freeze/sub/new", O_RDONLY);
    CHECK(ro >= 0);
    unsigned char *view = mmap(NULL, page, PROT_READ, MAP_SHARED, ro, offset);
    CHECK(view != MAP_FAILED && view[0] == 'M' && !close(ro));
    int other = open("/freeze/data", O_RDONLY);
    CHECK(other == ro);
    unsigned char *gap = mmap(NULL, page, PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(gap != MAP_FAILED);
    gap[19] = 90;
    CHECK(mremap(view, page, page + 1, MREMAP_MAYMOVE) == MAP_FAILED && errno == EFAULT);
    CHECK(view[0] == 'M');
    CHECK(pwrite(writer, "N", 1, offset + end - 1) == 1);
    unsigned char *more = mremap(view, page, end, MREMAP_MAYMOVE);
    CHECK(more != MAP_FAILED && more[0] == 'M' && more[page] == 0 &&
          more[end - 1] == 'N' && more[end] == 0 && gap[19] == 90);
    CHECK(pwrite(writer, "R", 1, offset + end - 1) == 1 && more[end - 1] == 'R');
    CHECK(mprotect(more, end, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    CHECK(mremap(more, end, end + page, MREMAP_MAYMOVE) == MAP_FAILED && errno == EFAULT);
    CHECK(more[end - 1] == 'R');
    CHECK(!munmap(more, end) && !munmap(gap, page) && !close(other));
    CHECK(!ftruncate(writer, page));
    unsigned char *rw = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, writer, 0);
    CHECK(rw != MAP_FAILED);
    rw[40] = 33;
    CHECK(!ftruncate(writer, 65 * page));
    rw = mremap(rw, page, 65 * page, MREMAP_MAYMOVE);
    CHECK(rw != MAP_FAILED && rw[40] == 33 && !rw[64 * page]);
    rw[64 * page] = 42;
    CHECK(!msync(rw, 65 * page, MS_SYNC) && !munmap(rw, 65 * page));
    unsigned char byte;
    CHECK(pread(writer, &byte, 1, 64 * page) == 1 && byte == 42);
    CHECK(!ftruncate(writer, 128));
    static const char message[] = "guest file mremap, closed descriptor, offset and sparse growth OK\n";
    CHECK(write(1, message, sizeof message - 1) == (ssize_t)sizeof message - 1);
}

/* Repeated loader mappings must not see an older inode revision, a
   modified private copy, or bytes retained from an unrelated page. */
static void image_reuse(void)
{
    const char *path = "/state/sub/image";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 8192) && pwrite(fd, "A", 1, 0) == 1);
    int alias = open("/freeze/sub/image", O_RDONLY);
    CHECK(alias >= 0);
    unsigned char *a = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, fd, 0);
    unsigned char *b = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, alias, 0);
    CHECK(a != MAP_FAILED && b != MAP_FAILED && a[0] == 'A' && b[0] == 'A');
    CHECK(!mprotect(a, 4096, PROT_READ | PROT_WRITE));
    a[0] = 'D';
    CHECK(b[0] == 'A' && !munmap(a, 8192));
    /* The last mapping can now become writable without a private copy. */
    CHECK(!mprotect(b, 8192, PROT_READ | PROT_WRITE));
    b[0] = 'B';
    b[4096] = 'C';
    a = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(a != MAP_FAILED && a[0] == 'A' && !a[4096]);
    CHECK(!munmap(b, 8192));
    CHECK(pwrite(fd, "P", 1, 0) == 1);
    b = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, alias, 0);
    CHECK(b != MAP_FAILED && b[0] == 'P' && a[0] == 'A');
    /* A shared dirtied page is visible to a new private mapping before
       msync. A writer may have been attached after the first snapshot. */
    volatile unsigned char *rw = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(rw != MAP_FAILED);
    rw[0] = 'W';
    unsigned char *c = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, alias, 0);
    CHECK(c != MAP_FAILED && c[0] == 'W' && b[0] == 'P');
    CHECK(!munmap((void *)rw, 8192) && !munmap(c, 8192));
    c = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, alias, 0);
    CHECK(c != MAP_FAILED && c[0] == 'W');
    CHECK(!close(fd) && !close(alias) && !unlink(path));
    fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 8192) && pwrite(fd, "R", 1, 0) == 1);
    unsigned char *d = mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(d != MAP_FAILED && d[0] == 'R' && a[0] == 'A' && b[0] == 'P' && c[0] == 'W');
    CHECK(!munmap(a, 8192) && !munmap(b, 8192) && !munmap(c, 8192) && !munmap(d, 8192));
    CHECK(!close(fd) && !unlink(path));
}

/* Cross the end of a shared writer's view, a sparse hole, the Home
   block boundary and a short last page in a single private mmap. */
static void image_prefix(void)
{
    enum { page = 4096, last = 64 * page, length = last + 19, extent = last + page };
    const char *path = "/state/sub/partial-image";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, length));
    CHECK(pwrite(fd, "AB", 2, page - 1) == 2 && pwrite(fd, "C", 1, length - 1) == 1);
    int ro = open("/freeze/sub/partial-image", O_RDONLY);
    CHECK(ro >= 0);
    volatile unsigned char *live = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(live != MAP_FAILED && live[page - 1] == 'A');
    live[page - 1] = 'D';
    unsigned char *view = mmap(NULL, extent, PROT_READ, MAP_PRIVATE, ro, 0);
    CHECK(view != MAP_FAILED && view[page - 1] == 'D' && view[page] == 'B' &&
          view[2 * page] == 0 && view[length - 1] == 'C' && view[length] == 0);
    unsigned char bytes[2];
    CHECK(pread(ro, bytes, 2, page - 1) == 2 && !memcmp(bytes, "DB", 2));
    live[page - 1] = 'E';
    unsigned char *after = mmap(NULL, extent, PROT_READ | PROT_WRITE, MAP_PRIVATE, ro, 0);
    CHECK(after != MAP_FAILED && after[page - 1] == 'E' && view[page - 1] == 'D');
    after[page] = 'F';
    CHECK(live[page - 1] == 'E' && view[page] == 'B');
    CHECK(!munmap((void *)live, page) && !munmap(view, extent) && !munmap(after, extent));
    CHECK(pread(ro, bytes, 2, page - 1) == 2 && !memcmp(bytes, "EB", 2));
    CHECK(!close(ro) && !close(fd) && !unlink(path));
    static const char message[] = "guest private image overlay, sparse disk tail and short page OK\n";
    CHECK(write(1, message, sizeof message - 1) == (ssize_t)sizeof message - 1);
}

static void starts_with(const char *path, const char *s)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    char data[32];
    CHECK(fd >= 0 && strlen(s) <= sizeof data);
    CHECK(read(fd, data, strlen(s)) == (ssize_t)strlen(s) && !memcmp(data, s, strlen(s)));
    CHECK(!close(fd));
}

static const char *mountinfo(int proc)
{
    int fd = openat(proc, "self/mountinfo", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    static char buf[16384];
    size_t used = 0;
    for (;;) {
        CHECK(used < sizeof buf - 1);
        ssize_t n = read(fd, buf + used, sizeof buf - 1 - used);
        CHECK(n >= 0);
        if (!n) break;
        used += n;
    }
    buf[used] = 0;
    CHECK(!close(fd));
    return buf;
}

/* The fourth mountinfo field may be "/newroot" for a bind-mounted
   subdirectory. Visibility is described by the fifth field. */
static int mounted(const char *records, const char *target, int readonly)
{
    while (*records) {
        const char *end = strchr(records, '\n');
        CHECK(end);
        const char *p = records;
        for (int i = 0; i < 4; ++i) {
            const char *next = memchr(p, ' ', end - p);
            CHECK(next);
            p = next + 1;
        }
        size_t n = strlen(target);
        if ((size_t)(end - p) > n && p[n] == ' ' && !memcmp(p, target, n))
            return !readonly || !strncmp(p + n + 1, "ro", 2);
        records = end + 1;
    }
    return 0;
}

static void readonly_usr(int proc, const char *procdir, const char *src, const char *dest)
{
    CHECK(!mkdir(dest, 0755));
    CHECK(!mount(src, dest, NULL, BIND_FLAGS, NULL));
    int fd = dir(dest);
    char path[128], actual[128];
    snprintf(path, sizeof path, "%s/self/fd/%d", procdir, fd);
    CHECK(readlink(path, actual, sizeof actual) == (ssize_t)strlen(dest));
    CHECK(!memcmp(actual, dest, strlen(dest)));
    CHECK(!close(fd));
    CHECK(mounted(mountinfo(proc), dest, 0));
    CHECK(!mount("none", dest, NULL,
                 MS_SILENT | MS_REMOUNT | MS_BIND | MS_RDONLY | RESTRICTED, NULL));
    CHECK(mounted(mountinfo(proc), dest, 1));
}

static char scratch[] = DESKTOP_HOME "/mnt-write-XXXXXX";
static char state[256];

static char sample[] = DESKTOP_HOME "/mnt-probe-XXXXXX";

/* The linker cache is written to a temporary name, then renamed twice.
   This checks holes, truncation, symbolic replacements and NX snapshots. */
static void tmp_cache(void)
{
    const char *path = "/tmp/files/cache", *next = "/tmp/files/cache~";
    int fd = open(next, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(lseek(fd, 32768, SEEK_SET) == 32768 && write(fd, "end", 3) == 3);
    CHECK(!ftruncate(fd, 32769) && !fallocate(fd, 0, 32769, 2));
    CHECK(!fallocate(fd, 0, 0, 16));
    CHECK(fallocate(fd, 0, 0, 0) == -1 && errno == EINVAL);
    char value[3];
    CHECK(pread(fd, value, 3, 32768) == 3 && !memcmp(value, "e\0\0", 3));
    CHECK(!symlink("private", path));
    CHECK(renameat2(AT_FDCWD, next, AT_FDCWD, path, RENAME_NOREPLACE) < 0 && errno == EEXIST);
    CHECK(!renameat(AT_FDCWD, next, AT_FDCWD, path));
    CHECK(rename(path, "/tmp/alias/cache2") == -1 && errno == EXDEV);
    CHECK(rename("/tmp/alias/cache", "/tmp/alias/cache2") == -1 && errno == EROFS);
    CHECK(rename(path, "/tmp/other") == 0 && !rename("/tmp/other", path));
    CHECK(write(fd, "!", 1) == 1 && !close(fd));
    starts_with("/tmp/files/private", "isolated");
    fd = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    unsigned char *map = mmap(NULL, 32772, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(map != MAP_FAILED && !map[16384] && map[32768] == 'e' && map[32771] == '!');
    CHECK(mprotect(map, 4096, PROT_READ | PROT_EXEC) < 0 && errno == EACCES);
    CHECK(mmap(NULL, 4096, PROT_EXEC, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EACCES);
    CHECK(!close(fd) && !truncate(path, 0) && !unlink(path));
    CHECK(map[32771] == '!' && !munmap(map, 32772));
    for (int i = 0; i < 4; ++i) {
        fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
        CHECK(fd >= 0 && !ftruncate(fd, 32772));
        CHECK(pread(fd, value, 3, 32768) == 3 && !memcmp(value, "\0\0\0", 3));
        CHECK(!close(fd) && !unlink(path));
    }
    puts("guest tmpfs cache replacement OK");
}

/* A container can start a second sandbox. Copy the topology, keep
   the live backing of inherited tmpfs mounts and hold protections when
   ownership changes. No change to a mount point may reach the parent. */
static void nested_tree(void)
{
    CHECK(!mkdir("/tmp/base", 0700));
    write_all("/tmp/base/original", "parent", O_CREAT | O_EXCL);
    int inherited = open("/tmp/files/shared", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(inherited >= 0);
    CHECK(lseek(inherited, 8192, SEEK_SET) == 8192 && write(inherited, "A", 1) == 1);
    pid_t pid = syscall(SYS_clone, CLONE_NEWNS | SIGCHLD, 0, 0, 0, 0);
    CHECK(pid >= 0);
    if (!pid) {
        char c;
        /* Use a newly resolved path in this view. The old handle
           keeps its original namespace serial. */
        CHECK(close(inherited) == 0);
        int fd = open("/tmp/files/shared", O_RDWR);
        CHECK(fd >= 0 && pread(fd, &c, 1, 8192) == 1 && c == 'A');
        CHECK(lseek(fd, 8192, SEEK_SET) == 8192 && write(fd, "B", 1) == 1);
        CHECK(!close(fd));
        CHECK(!rename("/tmp/files/shared", "/tmp/files/renamed"));
        starts_with("/tmp/alias/private", "isolated");
        CHECK(!mount("tmpfs", "/tmp/base", "tmpfs", RESTRICTED, NULL));
        CHECK(access("/tmp/base/original", F_OK) == -1 && errno == ENOENT);
        write_all("/tmp/base/data", "nested", O_CREAT | O_EXCL);
        CHECK(!unshare(CLONE_NEWUSER | CLONE_NEWNS));
        write_all("/proc/self/uid_map", "0 0 1\n", 0);
        write_all("/proc/self/gid_map", "0 0 1\n", 0);
        CHECK(!getuid() && !getgid());
        starts_with("/tmp/base/data", "nested");
        struct statfs parent, own;
        CHECK(!statfs("/tmp/alias", &parent) && !statfs("/tmp/base", &own));
        CHECK(parent.f_type == 0x01021994 && own.f_type == 0x01021994);
        CHECK((parent.f_flags & MS_RDONLY) && !(own.f_flags & MS_RDONLY));
        CHECK(parent.f_ffree < own.f_ffree);
        CHECK(umount2("/tmp/base", MNT_DETACH) == -1 && errno == EINVAL);
        CHECK(umount2("/tmp/alias", MNT_DETACH) == -1 && errno == EINVAL);
        CHECK(!mount(NULL, "/tmp/alias", NULL, MS_REMOUNT | MS_BIND, NULL));
        CHECK(open("/tmp/alias/private", O_WRONLY | O_TRUNC) == -1 && errno == EROFS);
        CHECK(!mkdir("/tmp/base/scratch", 0700));
        CHECK(!mount("tmpfs", "/tmp/base/scratch", "tmpfs", RESTRICTED, NULL));
        write_all("/tmp/base/scratch/data", "inner", O_CREAT | O_EXCL);
        CHECK(!umount2("/tmp/base/scratch", MNT_DETACH));
        CHECK(access("/tmp/base/scratch/data", F_OK) == -1 && errno == ENOENT);
        starts_with("/tmp/alias/link", "isolated");
        write_all("/tmp/files/new", "published", O_CREAT | O_EXCL);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    char c;
    CHECK(pread(inherited, &c, 1, 8192) == 1 && c == 'B' && !close(inherited));
    CHECK(!unlink("/tmp/files/renamed"));
    starts_with("/tmp/files/new", "published");
    starts_with("/tmp/base/original", "parent");
    CHECK(access("/tmp/base/data", F_OK) == -1 && errno == ENOENT);
    CHECK(!unlink("/tmp/files/new") && !unlink("/tmp/base/original") && !rmdir("/tmp/base"));
    /* private_tree ends with _exit(). Its stdio buffer is not flushed. */
    static const char ok[] =
        "guest nested mount views, shared tmpfs and inherited restrictions OK\n";
    CHECK(write(STDOUT_FILENO, ok, sizeof ok - 1) == (ssize_t)(sizeof ok - 1));
}

static void private_tree(int proc, int syncfd)
{
    int stale = dir("/etc");
    int inherited = open(state, O_WRONLY);
    CHECK(inherited >= 0);
    CHECK(!unshare(CLONE_NEWUSER | CLONE_NEWNS));
    write_all("/proc/self/uid_map", "0 1000 1\n", 0);
    write_all("/proc/self/setgroups", "deny\n", 0);
    write_all("/proc/self/gid_map", "0 1000 1\n", 0);
    CHECK(!getuid() && !getgid());
    CHECK(write(inherited, "X", 1) == -1);
    CHECK(open(state, O_WRONLY | O_TRUNC) == -1);
    CHECK(open("/etc/shadow", O_RDONLY) == -1);
    CHECK(!mount(NULL, "/", NULL, MS_SILENT | MS_SLAVE | MS_REC, NULL));
    CHECK(!mount("tmpfs", "/tmp", "tmpfs", RESTRICTED, NULL));
    CHECK(strstr(mountinfo(proc), " - tmpfs "));
    CHECK(!mkdir("/tmp/files", 0700));
    write_all("/tmp/files/private", "isolated", O_CREAT | O_EXCL);
    starts_with("/tmp/files/private", "isolated");
    CHECK(!symlink("private", "/tmp/files/link"));
    starts_with("/tmp/files/link", "isolated");
    CHECK(!symlink("loop", "/tmp/files/loop"));
    CHECK(open("/tmp/files/loop", O_RDONLY) == -1 && errno == ELOOP);
    CHECK(!mkdir("/tmp/alias", 0700));
    int alias = dir("/tmp/alias");
    char fdpath[64];
    snprintf(fdpath, sizeof fdpath, "/proc/self/fd/%d", alias);
    CHECK(!mount("/tmp/files", fdpath, NULL, BIND_FLAGS, NULL));
    CHECK(!close(alias));
    alias = dir("/tmp/alias");
    unsigned long long attr[] = {MS_RDONLY | RESTRICTED, 0, 0, 0};
    CHECK(!syscall(SYS_mount_setattr, alias, "", AT_EMPTY_PATH | 0x8000, attr, sizeof attr));
    CHECK(open("/tmp/alias/private", O_WRONLY | O_TRUNC) == -1 && errno == EROFS);
    starts_with("/tmp/alias/link", "isolated");
    tmp_cache();
    nested_tree();
    CHECK(!close(alias));
    CHECK(!umount2("/tmp/alias", MNT_DETACH));
    starts_with("/tmp/files/private", "isolated");
    readonly_usr(proc, "/proc", "/usr", "/tmp/bin");
    starts_with("/tmp/bin" ELF_FILE, "\177ELF");
    CHECK(open("/tmp/bin" ELF_FILE, O_WRONLY) == -1);
    CHECK(mkdir("/tmp/bin/forbidden", 0700) == -1);
    int noexec = open("/tmp/bin" ELF_FILE, O_RDONLY);
    CHECK(noexec >= 0);
    CHECK(!mount("none", "/tmp/bin", NULL, MS_REMOUNT | MS_BIND | MS_NOEXEC | MS_RDONLY, NULL));
    CHECK(access("/tmp/bin" ELF_FILE, X_OK) == -1 && errno == EACCES);
    CHECK(mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, noexec, 0) == MAP_FAILED &&
          errno == EACCES);
    void *bytes = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, noexec, 0);
    CHECK(bytes != MAP_FAILED && !close(noexec));
    CHECK(mprotect(bytes, 4096, PROT_READ | PROT_EXEC) == -1 && errno == EACCES);
    CHECK(!munmap(bytes, 4096));

    CHECK(!chdir("/tmp"));
    CHECK(!mkdir("newroot", 0755));
    CHECK(!mount("newroot", "newroot", NULL, MS_MGC_VAL | BIND_FLAGS, NULL));
    CHECK(!mkdir("oldroot", 0755));
    CHECK(!syscall(SYS_pivot_root, "/tmp", "oldroot"));
    CHECK(!chdir("/"));
    starts_with("/oldroot/etc/passwd", "root:");
    CHECK(open("/oldroot/etc/shadow", O_RDONLY) == -1);
    readonly_usr(proc, "/oldroot/proc", "/oldroot/usr", "/newroot/usr");
    /* SteamRT's shared-home setup first binds /home and then its child.
       Repeating mkdirat on a visible target must not grant write rights. */
    CHECK(!mkdir("/newroot/homes", 0755));
    CHECK(!mount("/oldroot/home", "/newroot/homes", NULL, BIND_FLAGS, NULL));
    int rootfd = dir("/newroot");
    CHECK(mkdirat(rootfd, "homes", 0755) == -1 && errno == EEXIST);
    int homes = openat(rootfd, "homes", O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(homes >= 0);
    CHECK(mkdirat(homes, "guest", 0755) == -1 && errno == EEXIST);
    CHECK(mkdirat(homes, "unrelated-user", 0700) == -1 && errno == EACCES);
    CHECK(!close(homes) && !close(rootfd));
    CHECK(!mount("/oldroot" DESKTOP_HOME, "/newroot/homes/guest", NULL, BIND_FLAGS, NULL));
    CHECK(mkdir("/newroot/homes/guest/before-detach", 0700) == -1 && errno == EACCES);
    CHECK(!umount2("/newroot/homes/guest", MNT_DETACH));
    /* Preserve an explicit /home bind and an identical nested mount of
       the session directory. The parent's other names remain protected. */
    CHECK(!mount("/oldroot" DESKTOP_HOME, "/newroot/homes/guest", NULL, BIND_FLAGS, NULL));
    CHECK(!mkdir("/newroot/shared", 0700));
    CHECK(!mount("/oldroot/home", "/newroot/shared", NULL, BIND_FLAGS, NULL));
    char source[256];
    snprintf(source, sizeof source, "/oldroot%s", sample);
    CHECK(!mkdir("/newroot/runtime", 0755));
    CHECK(!mount(source, "/newroot/runtime", NULL, BIND_FLAGS, NULL));
    CHECK(!mount("none", "/newroot/runtime", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL));
    snprintf(source, sizeof source, "/oldroot%s", scratch);
    char nested[256];
    snprintf(nested, sizeof nested, "/newroot/homes%s", scratch + 5);
    CHECK(!mount(source, nested, NULL, BIND_FLAGS, NULL));
    CHECK(!mkdir("/newroot/state", 0700));
    int pinned = dir(source);
    snprintf(fdpath, sizeof fdpath, "/oldroot/proc/self/fd/%d", pinned);
    CHECK(!mount(fdpath, "/newroot/state", NULL, BIND_FLAGS, NULL));
    CHECK(!close(pinned));
    CHECK(!mkdir("/newroot/detach", 0700));
    CHECK(!mount(source, "/newroot/detach", NULL, BIND_FLAGS, NULL));
    CHECK(!mkdir("/newroot/freeze", 0700));
    CHECK(!mount(source, "/newroot/freeze", NULL, BIND_FLAGS, NULL));
    CHECK(!mkdir("/newroot/proc", 0755));
    CHECK(!mount("/oldroot/proc", "/newroot/proc", NULL, BIND_FLAGS, NULL));
    CHECK(!mount("oldroot", "oldroot", NULL, MS_SILENT | MS_PRIVATE | MS_REC, NULL));
    CHECK(!umount2("oldroot", MNT_DETACH));
    CHECK(open("/oldroot/etc/passwd", O_RDONLY) == -1);

    int old = open("/", O_DIRECTORY | O_RDONLY);
    CHECK(old >= 0 && !chdir("/newroot"));
    CHECK(!syscall(SYS_pivot_root, ".", "."));
    CHECK(!fchdir(old));
    CHECK(!umount2(".", MNT_DETACH));
    CHECK(!chdir("/"));
    CHECK(openat(old, "files/private", O_RDONLY) == -1);
    CHECK(openat(stale, "passwd", O_RDONLY) == -1);
    snprintf(fdpath, sizeof fdpath, "/proc/%d/fd/%d/passwd", getpid(), stale);
    CHECK(open(fdpath, O_RDONLY) == -1);
    snprintf(fdpath, sizeof fdpath, "/proc/%d/fd/%d/files/private", getpid(), old);
    CHECK(open(fdpath, O_RDONLY) == -1);
    CHECK(!close(stale) && !close(old) && !close(proc));
    /* The previous executable belonged to a now-detached initial
       mount. A new /usr bind is not evidence that it is the same view. */
    CHECK(open("/proc/self/exe", O_RDONLY) == -1);
    CHECK(readlink("/proc/self/exe", fdpath, sizeof fdpath) == -1);

    starts_with("/usr" ELF_FILE, "\177ELF");
    CHECK(open("/etc/passwd", O_RDONLY) == -1);
    CHECK(open("/../etc/passwd", O_RDONLY) == -1);
    CHECK(open("/proc/self/root/etc/passwd", O_RDONLY) == -1);
    CHECK(open("/oldroot/etc/passwd", O_RDONLY) == -1);
    CHECK(open("/files/private", O_RDONLY) == -1);
    starts_with("/runtime/link", "runtime");
    starts_with("/runtime/elf", "\177ELF");
    CHECK(open("/runtime/hidden", O_RDONLY) == -1);
    CHECK(open("/sys/devices/system/cpu/online", O_RDONLY) == -1);
    CHECK(open("/runtime/outside", O_RDONLY) == -1);
    CHECK(open("/runtime/link", O_WRONLY | O_TRUNC) == -1 && errno == EROFS);
    CHECK(open(DESKTOP_HOME, O_DIRECTORY | O_RDONLY) == -1);
    CHECK(write(inherited, "X", 1) == -1 && !close(inherited));
    int handle = open("/detach/data", O_WRONLY);
    CHECK(handle >= 0 && !umount2("/detach", MNT_DETACH));
    CHECK(write(handle, "X", 1) == -1 && !close(handle));
    handle = open("/freeze/data", O_WRONLY);
    CHECK(handle >= 0 && !mount("none", "/freeze", NULL,
                                MS_REMOUNT | MS_BIND | MS_RDONLY, NULL));
    struct statfs before, ro, rw;
    CHECK(!fstatfs(handle, &before) && (before.f_flags & MS_RDONLY));
    CHECK(!statfs("/freeze/data", &ro) && (ro.f_flags & MS_RDONLY));
    CHECK(!statfs("/state/data", &rw) && !(rw.f_flags & MS_RDONLY));
    CHECK(ro.f_type == rw.f_type && before.f_type == ro.f_type &&
          ro.f_bsize == rw.f_bsize && ro.f_blocks == rw.f_blocks);
    CHECK(fchmod(handle, 0600) == -1 && futimens(handle, NULL) == -1);
    CHECK(fallocate(handle, 0, 0, 4096) == -1);
    CHECK(write(handle, "X", 1) == -1 && ftruncate(handle, 0) == -1 && !close(handle));
    CHECK(open("/freeze/data", O_WRONLY | O_TRUNC) == -1);
    CHECK(open("/state/../runtime/data", O_WRONLY | O_TRUNC) == -1);
    CHECK(open("/state/alias", O_WRONLY | O_TRUNC) == -1);
    CHECK(open("/state/escape", O_WRONLY | O_TRUNC) == -1);
    starts_with("/state/data", "before");
    /* An administrator sees an active writer as busy. Verify this
       before dropping capabilities, then separately test EPERM. */
    handle = open("/state/writer", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(handle >= 0 && !ftruncate(handle, 4096));
    void *hold = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, handle, 0);
    CHECK(hold != MAP_FAILED && !close(handle));
    CHECK(mount(NULL, "/state", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) == -1 &&
          errno == EBUSY);
    CHECK(umount2("/state", MNT_DETACH) == -1 && errno == EBUSY);
    CHECK(!munmap(hold, 4096) && !unlink("/state/writer"));
    proc = dir("/proc");
    const char *info = mountinfo(proc);
    CHECK(mounted(info, "/usr", 1));
    CHECK(!mounted(info, "/oldroot", 0) && !mounted(info, "/newroot", 0));
    CHECK(!close(proc));

    struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct caps[2] = {0};
    CHECK(!syscall(SYS_capset, &h, caps));
    CHECK(mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL) == -1 && errno == EPERM);
    CHECK(umount2("/usr", MNT_DETACH) == -1 && errno == EPERM);
    /* An explicit writable user bind remains useful after the sandbox
       drops CAP_SYS_ADMIN. Writes must reach the original directory. */
    CHECK(!mkdir("/state/sub", 0700));
    char identity[256], shared[256];
    snprintf(identity, sizeof identity, "/homes%s/proof", scratch + 5);
    snprintf(shared, sizeof shared, "/shared%s/proof", scratch + 5);
    CHECK(mkdir("/shared/another-user", 0700) == -1 && errno == EACCES);
    CHECK(chmod("/shared/guest", 0777) == -1);
    write_all(identity, "visible", O_CREAT | O_EXCL);
    starts_with(shared, "visible");
    char view[256], through[256];
    snprintf(view, sizeof view, "/homes%s-view", scratch + 5);
    snprintf(through, sizeof through, "/homes%s-view/proof", scratch + 5);
    CHECK(!symlink(strrchr(scratch, '/') + 1, view));
    starts_with(through, "visible");
    CHECK(open(through, O_WRONLY | O_TRUNC) == -1);
    CHECK(unlink(through) == -1);
    CHECK(!unlink(view));
    starts_with(identity, "visible");
    CHECK(!unlink(shared));
    write_all("/state/sub/../parent", "local", O_CREAT | O_EXCL);
    CHECK(!symlink("../parent", "/state/sub/relative"));
    starts_with("/state/sub/relative", "local");
    CHECK(symlink("../../../parent", "/state/sub/outside") == -1);
    CHECK(symlink("/state/parent", "/state/sub/absolute") == -1);
    CHECK(symlink("data", "/freeze/ro") == -1);
    CHECK(open("/state/sub/relative", O_WRONLY | O_TRUNC) == -1);
    CHECK(open("/state/../state/parent", O_WRONLY | O_TRUNC) == -1);
    CHECK(unlink("/freeze/sub/relative") == -1);
    CHECK(!unlink("/state/sub/relative"));
    starts_with("/state/parent", "local");
    CHECK(!unlink("/state/parent"));
    write_all("/state/sub/new", "ok", O_CREAT | O_EXCL);
    starts_with("/state/sub/new", "ok");
    CHECK(rename("/state/sub/new", "/freeze/data") == -1);
    CHECK(rename("/state/sub/new", "/state/alias") == -1);
    CHECK(rename("/state/alias", "/state/sub/new") == -1);
    starts_with("/state/sub/new", "ok");
    struct sockaddr_un u = {.sun_family = AF_UNIX, .sun_path = "/freeze/socket"};
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(sock >= 0 && bind(sock, (struct sockaddr *)&u, sizeof u) < 0 && !close(sock));
    handle = open("/state/sub/new", O_RDWR);
    CHECK(handle >= 0 && !fallocate(handle, 0, 0, 4096));
    shared_reads(handle);
    shared_writes();
    remap_file(handle);
    image_reuse();
    image_prefix();
    CHECK(!fchmod(handle, 0640) && !futimens(handle, NULL) && !close(handle));
    CHECK(!chmod("/state/sub/new", 0600) && !utimensat(AT_FDCWD, "/state/sub/new", NULL, 0));
    CHECK(chmod("/freeze/data", 0600) == -1 && utimensat(AT_FDCWD, "/freeze/data", NULL, 0) == -1);
    CHECK(!unlink("/state/sub/new"));
    CHECK(mkfifo("/freeze/test-pipe", 0600) == -1);
    CHECK(!mkfifo("/state/test-pipe", 0600));
    CHECK(!access("/state/test-pipe", W_OK));
    verify_flock("/state/test-pipe", "/freeze/test-pipe");
    verify_flock("/state/sub", "/freeze/sub");
    verify_flock("/runtime/data", "/state/alias");
    handle = open("/freeze/test-pipe", O_RDONLY | O_NONBLOCK);
    CHECK(handle >= 0 && fchmod(handle, 0700) == -1 && !close(handle));
    handle = open("/state/test-pipe", O_RDWR);
    CHECK(handle >= 0 && !fchmod(handle, 0600) && !close(handle));
    CHECK(open("/freeze/test-pipe", O_WRONLY | O_NONBLOCK) == -1);
    CHECK(unlink("/freeze/test-pipe") == -1);
    CHECK(!unlink("/state/test-pipe"));
    /* Home keeps the cwd busy even when it is reached by a bind alias.
       Closing the last fd must not drop a separate cwd reference. */
    int sub = dir("/state/sub");
    CHECK(!chdir("/state/sub"));
    struct stat proc_here, real_here;
    CHECK(!stat("/proc/self/cwd", &proc_here) && !stat(".", &real_here));
    CHECK(proc_here.st_dev == real_here.st_dev && proc_here.st_ino == real_here.st_ino);
    CHECK(readlink("/proc/self/cwd", fdpath, sizeof fdpath) == 10 &&
          !memcmp(fdpath, "/state/sub", 10));
    CHECK(open("/proc/self/cwd/hidden", O_CREAT | O_EXCL | O_RDWR, 0600) == -1);
    CHECK(rmdir("/state/sub") == -1 && errno == EBUSY);
    CHECK(!chdir("/") && !close(sub) && !rmdir("/state/sub"));
    write_all("/state/data", "after", O_TRUNC);
    starts_with("/freeze/data", "after");
    starts_with("/usr" ELF_FILE, "\177ELF");
    CHECK(!mkdir("/state/held", 0700));
    int held = dir("/state/held");
    CHECK(!fchdir(held) && !close(held));
    char cwd[64], ch;
    CHECK(getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/state/held"));
    CHECK(write(syncfd, "r", 1) == 1 && read(syncfd, &ch, 1) == 1);
}

static void initial_tree(int proc, const struct stat *before)
{
    struct stat now;
    CHECK(!stat("/tmp", &now) && now.st_dev == before->st_dev && now.st_ino == before->st_ino);
    CHECK(!stat(DESKTOP_HOME, &now) && now.st_uid == DESKTOP_UID);
    CHECK(!mounted(mountinfo(proc), "/tmp/bin", 0));
    starts_with("/etc/passwd", "root:");
    starts_with("/usr" ELF_FILE, "\177ELF");
}

/* A real pathname listener, never an abstract fallback. The client
   sees exactly the one socket bind under an otherwise private /tmp. */
#define ENDPOINT "/tmp/usherb-endpoint"
#define ORIGINAL ENDPOINT "/listener"
#define INSIDE "/tmp/.X11-unix/X42"
#define NEIGHBOUR "/tmp/usherb-neighbour"

static void socket_client(void)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = INSIDE};
    struct stat st;
    CHECK(!stat(INSIDE, &st) && S_ISSOCK(st.st_mode));
    CHECK(!access(INSIDE, W_OK));
    int path = open(INSIDE, O_PATH | O_RDWR | O_TRUNC);
    int flag = 1;
    CHECK(path >= 0 && fcntl(path, F_GETFL) == O_PATH);
    CHECK(fchmod(path, 0600) == -1 && errno == EBADF);
    CHECK(ioctl(path, FIONBIO, &flag) < 0 && errno == EBADF);
    CHECK(!close(path));
    CHECK(stat(NEIGHBOUR, &st) < 0 && errno == ENOENT);
    CHECK(stat(ORIGINAL, &st) < 0 && errno == ENOENT);
    CHECK(unlink(INSIDE) < 0);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0 && !connect(fd, (struct sockaddr *)&addr, sizeof addr));
    CHECK(write(fd, "X", 1) == 1 && !close(fd));
}

/* Run both the Ubuntu and Steam Runtime copies of bwrap. The O_PATH
   descriptors must never act like a reference to the listening endpoint. */
static void bind_socket(char *helper)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = ORIGINAL};
    struct stat gone;
    CHECK(!mkdir(ENDPOINT, 0700));
    CHECK(open(ORIGINAL, O_PATH | O_CREAT, 0600) == -1 && errno == ENOENT);
    CHECK(stat(ORIGINAL, &gone) == -1 && errno == ENOENT);
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(listener >= 0 && !bind(listener, (struct sockaddr *)&addr, sizeof addr));
    CHECK(!listen(listener, 2));
    write_all(NEIGHBOUR, "private", O_CREAT | O_EXCL);
    int fd = open(ORIGINAL, O_PATH | O_CLOEXEC);
    CHECK(fd >= 0);
    struct stat a, b;
    CHECK(!stat(ORIGINAL, &a) && S_ISSOCK(a.st_mode));
    CHECK(!fstat(fd, &b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino);
    CHECK(!fstatat(fd, "", &b, AT_EMPTY_PATH) && S_ISSOCK(b.st_mode));
    CHECK(fcntl(fd, F_GETFL) == O_PATH && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    char c;
    CHECK(read(fd, &c, 1) == -1 && errno == EBADF);
    CHECK(write(fd, "Y", 1) == -1 && errno == EBADF);
    CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == EBADF);
    CHECK(open(ORIGINAL, O_PATH | O_DIRECTORY) < 0 && errno == ENOTDIR);
    CHECK(open(ORIGINAL, O_RDONLY) == -1 && errno == EACCES);
    CHECK(unlink(ORIGINAL) < 0 && errno == EBUSY);
    int copy = dup(fd);
    CHECK(copy >= 0 && !close(fd) && !close(copy));

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        execl(helper, helper, "--ro-bind", "/usr", "/usr",
              "--ro-bind-try", "/bin", "/bin", "--ro-bind-try", "/lib", "/lib",
              "--ro-bind-try", "/lib64", "/lib64", "--bind", "/proc", "/proc",
              "--tmpfs", "/tmp", "--dir", "/tmp/.X11-unix",
              "--ro-bind", ORIGINAL, INSIDE,
              "--", "/usr/bin/mountns", "--socket-client", (char *)NULL);
        perror("bwrap pathname socket");
        _exit(127);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    int peer = accept(listener, NULL, NULL);
    CHECK(peer >= 0 && read(peer, &c, 1) == 1 && c == 'X');
    CHECK(!close(peer) && !close(listener));
    CHECK(rmdir(ENDPOINT) == -1 && errno == EBUSY);
    CHECK(!mkdir(ENDPOINT "-other", 0700));
    CHECK(rename(ENDPOINT "-other", ENDPOINT) == -1 && errno == EBUSY);
    CHECK(!unlink(ORIGINAL) && !unlink(NEIGHBOUR));
    CHECK(!rename(ENDPOINT "-other", ENDPOINT) && !rmdir(ENDPOINT));
    puts("guest private X11 socket bind OK");
}

/* A short visible address can be backed by a longer /tmp/guest name.
   The socket ABI must never expose (or truncate to) its backing path. */
static void private_socket(void)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = "/tmp/"}, out;
    memset(a.sun_path + 5, 'x', sizeof a.sun_path - 6);
    socklen_t len = sizeof out;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0 && !bind(fd, (struct sockaddr *)&a, sizeof a));
    CHECK(!getsockname(fd, (struct sockaddr *)&out, &len) && len == sizeof a);
    CHECK(!strcmp(out.sun_path, a.sun_path) && !listen(fd, 1));
    int client = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(client >= 0 && !connect(client, (struct sockaddr *)&a, sizeof a));
    CHECK(write(client, "S", 1) == 1);
    int peer = accept(fd, NULL, NULL);
    char c;
    CHECK(peer >= 0 && read(peer, &c, 1) == 1 && c == 'S');
    CHECK(!unlink(a.sun_path));
    CHECK(!close(peer) && !close(client) && !close(fd));
}

/* Run the real Steam Runtime helper after the same per-process /tmp
   transition as the launcher. Ordinary desktopuser lacks this alias. */
static void steam_tmp(char *helper)
{
    CHECK(!syscall(USHERB_PRIVATE_TMP));
    struct stat logical, backing;
    CHECK(!stat("/tmp", &logical) && !stat(DESKTOP_TMP, &backing));
    CHECK(S_ISDIR(logical.st_mode) && logical.st_uid == DESKTOP_UID);
    CHECK(logical.st_dev == backing.st_dev && logical.st_ino == backing.st_ino);
    CHECK(!setenv("TMPDIR", "/tmp", 1));
    char file[] = DESKTOP_TMP "/steam-tmp-XXXXXX";
    int fd = mkstemp(file);
    CHECK(fd >= 0 && !close(fd));
    char visible[sizeof file + sizeof "/tmp/"];
    snprintf(visible, sizeof visible, "/tmp/%s", strrchr(file, '/') + 1);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        char *probe[] = {helper, "--ro-bind", "/usr", "/usr",
                         "--ro-bind-try", "/bin", "/bin",
                         "--ro-bind-try", "/lib", "/lib",
                         "--ro-bind-try", "/lib64", "/lib64",
                         "--bind", "/proc", "/proc", "--bind", "/tmp", "/tmp",
                         "--", "/usr/bin/mountns", "--tmp-client", visible, NULL};
        execv(probe[0], probe);
        perror("steam tmp exec");
        _exit(127);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(!unlink(file));
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    bind_socket(helper);
    puts("guest private Steam tmp OK");
}

/* Replicate Pressure Vessel's link layout inside a private mount tree.
   pv-adverb may still start the child if ldconfig fails, so checking
   exit status alone is not sufficient. */
#define LDSO "/var/pressure-vessel/ldso"

static void cache_client(void)
{
    struct stat st, etc;
    CHECK(!lstat(LDSO "/ld.so.conf", &st) && S_ISREG(st.st_mode));
    starts_with("/etc/ld.so.conf", "/lib/x86_64-linux-gnu\n");
    CHECK(!lstat(LDSO "/ld.so.cache", &st) && S_ISREG(st.st_mode) && st.st_size > 4096);
    CHECK(!stat("/etc/ld.so.cache", &etc) && st.st_size == etc.st_size && st.st_ino == etc.st_ino);
    int fd = open("/etc/ld.so.cache", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    char *map = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    const char *path = "/lib/x86_64-linux-gnu/libgcc_s.so.1";
    CHECK(map != MAP_FAILED && memmem(map, st.st_size, path, strlen(path) + 1));
    CHECK(!close(fd) && !munmap(map, st.st_size));
    puts("guest pv-adverb linker cache OK");
}

static void adverb_child(void)
{
    int ready[2];
    CHECK(!pipe(ready));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(ready[0]);
        CHECK(write(ready[1], "r", 1) == 1);
        close(ready[1]);
        for (;;) pause();
    }
    char c;
    close(ready[1]);
    CHECK(read(ready[0], &c, 1) == 1 && c == 'r');
    printf("guest pv-adverb background pid %d\n", pid);
    fflush(stdout);
    _exit(42);
}

static void pv(char *helper, char *adverb, int cache)
{
    char *args[] = {
        helper, "--ro-bind", "/usr", "/usr", "--ro-bind", "/lib", "/lib",
        "--ro-bind", "/lib64", "/lib64", "--ro-bind-try", "/lib32", "/lib32",
        "--ro-bind", "/sbin", "/sbin", "--ro-bind", "/bin", "/bin",
        "--ro-bind", "/opt/audit", "/opt/audit",
        "--proc", "/proc", "--dev-bind", "/dev", "/dev", "--tmpfs", "/tmp",
        "--dir", "/etc", "--tmpfs", LDSO,
        "--ro-bind", "/etc/ld.so.cache", LDSO "/runtime-ld.so.cache",
        "--ro-bind", "/opt/audit/runtime-ld.so.conf", LDSO "/runtime-ld.so.conf",
        "--symlink", "runtime-ld.so.cache", LDSO "/ld.so.cache",
        "--symlink", "runtime-ld.so.conf", LDSO "/ld.so.conf",
        "--symlink", LDSO "/ld.so.cache", "/etc/ld.so.cache",
        "--symlink", LDSO "/ld.so.conf", "/etc/ld.so.conf",
        "--", adverb, cache ? "--regenerate-ld.so-cache" : "--terminate-with-main",
        cache ? LDSO : "--terminate-timeout=1",
        cache ? "--add-ld.so-path=/lib/x86_64-linux-gnu" : "--terminate-idle-timeout=0",
        "--", "/usr/bin/mountns", cache ? "--cache-client" : "--adverb-child", NULL
    };
    CHECK(!setenv("TMPDIR", "/tmp", 1));
    execv(args[0], args);
    perror("Steam Runtime Bubblewrap");
    _exit(127);
}

#include "socket_owners.inc"

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--tcp-owners")) {
        CHECK(getuid() == 1000);
        test_socket_owners();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--cache-client")) {
        cache_client();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--adverb-child")) adverb_child();
    if (argc == 4 && (!strcmp(argv[1], "--pv-cache") || !strcmp(argv[1], "--pv-supervise")))
        pv(argv[2], argv[3], !strcmp(argv[1], "--pv-cache"));
    if (argc == 3 && !strcmp(argv[1], "--tmp-client")) {
        struct stat st;
        CHECK(!stat(argv[2], &st) && S_ISREG(st.st_mode));
        char image[512] = {0};
        CHECK(readlink("/proc/self/exe", image, sizeof image - 1) > 0);
        CHECK(!strcmp(image, "/usr/bin/mountns"));
        starts_with("/proc/thread-self/exe", "\177ELF");
        struct stat proc, real;
        CHECK(!stat("/proc/self/exe", &proc) && !stat(image, &real));
        CHECK(proc.st_dev == real.st_dev && proc.st_ino == real.st_ino);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            starts_with("/proc/self/exe", "\177ELF");
            snprintf(image, sizeof image, "/proc/%d/exe", getppid());
            CHECK(readlink(image, (char *)&proc, sizeof proc) < 0);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && status == 0);
        puts("guest private proc exe and cwd OK");
        write_all("/tmp/after-pivot", "ok", O_CREAT | O_EXCL);
        starts_with("/tmp/after-pivot", "ok");
        CHECK(!renameat2(AT_FDCWD, "/tmp/after-pivot", AT_FDCWD, "/tmp/after-rename",
                         RENAME_NOREPLACE));
        starts_with("/tmp/after-rename", "ok");
        CHECK(!unlink("/tmp/after-rename"));
        private_socket();
        const char *path = "/tmp/test-pipe";
        CHECK(!mkfifo(path, 0600) && !lstat(path, &st) && S_ISFIFO(st.st_mode));
        CHECK(open(path, O_NONBLOCK | O_WRONLY) == -1 && errno == ENXIO);
        int reader = open(path, O_NONBLOCK | O_RDONLY);
        int writer = open(path, O_NONBLOCK | O_WRONLY);
        CHECK(reader >= 0 && writer >= 0 && !unlink(path));
        char c;
        CHECK(write(writer, "Y", 1) == 1 && read(reader, &c, 1) == 1 && c == 'Y');
        CHECK(!close(reader) && !close(writer));
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--socket-client")) {
        socket_client();
        return 0;
    }
    CHECK(getuid() == DESKTOP_UID);
    if (argc == 3 && !strcmp(argv[1], "--steam-tmp")) {
        steam_tmp(argv[2]);
        return 0;
    }
    CHECK(argc == 1);
    CHECK(mount("tmpfs", "/tmp", "tmpfs", RESTRICTED, NULL) == -1 && errno == EPERM);
    int proc = dir("/proc"), pair[2];
    struct stat before;
    CHECK(!stat("/tmp", &before));
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    CHECK(mkdtemp(sample) && mkdtemp(scratch));
    snprintf(state, sizeof state, "%s/data", scratch);
    write_all(state, "before", O_CREAT | O_EXCL);
    char escape[256], alias[256];
    snprintf(alias, sizeof alias, "%s/alias", scratch);
    snprintf(escape, sizeof escape, "%s/escape", scratch);
    char payload[256], linkpath[256], outside[256], moved[256];
    snprintf(payload, sizeof payload, "%s/data", sample);
    snprintf(linkpath, sizeof linkpath, "%s/link", sample);
    snprintf(outside, sizeof outside, "%s/outside", sample);
    snprintf(moved, sizeof moved, "%s-moved", sample);
    write_all(payload, "runtime", O_CREAT | O_EXCL);
    CHECK(!symlink(payload, escape) && !link(payload, alias));
    CHECK(!symlink("data", linkpath));
    CHECK(!symlink("..", outside));
    int base = dir(sample);
    CHECK(flock(base, LOCK_EX | LOCK_NB) == -1 && errno == EBADF);
    CHECK(!symlinkat("/usr" ELF_FILE, base, "elf"));
    CHECK(!symlinkat("/etc/passwd", base, "hidden"));
    CHECK(openat(base, "elf", O_RDONLY) == -1 && errno == EACCES);
    CHECK(openat(base, "hidden", O_RDONLY) == -1 && errno == EACCES);
    CHECK(!close(base));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(pair[0]);
        private_tree(proc, pair[1]);
        _exit(0);
    }
    close(pair[1]);
    char ch;
    CHECK(read(pair[0], &ch, 1) == 1 && ch == 'r');
    initial_tree(proc, &before);
    CHECK(rename(sample, moved) == -1 && errno == EBUSY);
    char held[256];
    snprintf(held, sizeof held, "%s/held", scratch);
    CHECK(rename(held, moved) == -1 && errno == EBUSY);
    CHECK(rmdir(held) == -1 && errno == EBUSY);
    CHECK(write(pair[0], "x", 1) == 1);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    initial_tree(proc, &before);
    starts_with(payload, "runtime");
    starts_with(state, "after");
    CHECK(!rmdir(held)); /* child exit releases the cwd */
    CHECK(!unlink(alias) && !unlink(escape) && !unlink(state) && !rmdir(scratch));
    base = dir(sample);
    CHECK(!unlinkat(base, "elf", 0) && !unlinkat(base, "hidden", 0) && !close(base));
    CHECK(!unlink(outside) && !unlink(linkpath) && !unlink(payload));
    CHECK(!rename(sample, moved) && !rmdir(moved));
    close(pair[0]);
    close(proc);
    puts("guest mountns OK");
    return 0;
}
