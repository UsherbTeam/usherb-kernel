/* SPDX-License-Identifier: GPL-2.0-only */
/* Native guest. Run under desktopuser on a disposable M3 Home volume.
   Invoke "stage", reboot with the same Home, then invoke "verify". */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../desktop.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "guest hardlinks line %d failed (%s), errno %d\n", \
            __LINE__, #expr, errno); \
    exit(1); \
} } while (0)

#define FIXTURE DESKTOP_HOME "/.usherb-m3-hardlinks-071"
#define SCRATCH DESKTOP_TMP "/.usherb-m3-hardlinks-071"
#define SOURCE FIXTURE "/original"
#define FIRST FIXTURE "/nested/first"
#define SECOND FIXTURE "/second"
#define RGB "/etc/X11/rgb.txt"
#define DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
#define NEW_FLAGS (O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC)

/* Stored in the file itself so a reboot cannot silently change its inode. */
struct record {
    char signature[32];
    uint64_t device, inode;
    char state[8];
};

static struct record expected(const struct stat *st)
{
    return (struct record) {
        .signature = "Usherb M3 guest hardlinks 0.7.1",
        .device = st->st_dev, .inode = st->st_ino, .state = "ready"
    };
}

static void missing(const char *path)
{
    struct stat st;
    CHECK(lstat(path, &st) == -1 && errno == ENOENT);
}

static int denied(void)
{
    return errno == EACCES || errno == EPERM || errno == EXDEV;
}

static void check_file(const char *path, const struct record *want, unsigned links)
{
    struct stat st, fdstat;
    CHECK(!lstat(path, &st) && S_ISREG(st.st_mode) && st.st_uid == DESKTOP_UID);
    CHECK(st.st_dev == want->device && st.st_ino == want->inode && st.st_nlink == links);
    CHECK(st.st_size == (off_t)sizeof *want);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    CHECK(fd >= 0 && !fstat(fd, &fdstat));
    CHECK(fdstat.st_dev == st.st_dev && fdstat.st_ino == st.st_ino &&
          fdstat.st_nlink == links && fdstat.st_size == st.st_size);
    struct record got;
    CHECK(read(fd, &got, sizeof got) == (ssize_t)sizeof got);
    CHECK(!memcmp(&got, want, sizeof got));
    CHECK(!close(fd));
}

static void literal(int dir, const char *name, const char *target)
{
    struct stat st;
    CHECK(!fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) && S_ISLNK(st.st_mode));
    char buf[64];
    memset(buf, '?', sizeof buf);
    size_t n = strlen(target);
    CHECK(n < sizeof buf && readlinkat(dir, name, buf, sizeof buf) == (ssize_t)n);
    CHECK(!memcmp(buf, target, n) && buf[n] == '?');
}

static void check_links(int dir, const struct record *want)
{
    struct stat st;
    literal(dir, "relative", "second");
    CHECK(!fstatat(dir, "relative", &st, 0) && S_ISREG(st.st_mode));
    CHECK(st.st_dev == want->device && st.st_ino == want->inode && st.st_nlink == 2);
    literal(dir, "rgb.txt", RGB);
    /* A missing host file alone must not make the confinement check pass. */
    CHECK(openat(dir, "rgb.txt", O_RDONLY | O_CLOEXEC) == -1 && denied());
    CHECK(fstatat(dir, "rgb.txt", &st, 0) == -1 && denied());
}

static void boundaries(int dir)
{
    struct stat st;
    CHECK(!stat("/etc/passwd", &st) && S_ISREG(st.st_mode));
    CHECK(link("/etc/passwd", FIXTURE "/etc-link") == -1 && (denied() || errno == EROFS));
    missing(FIXTURE "/etc-link");
    CHECK(linkat(dir, "relative", dir, "symlink-copy", 0) == -1 &&
          (denied() || errno == ELOOP || errno == EOPNOTSUPP));
    missing(FIXTURE "/symlink-copy");
    CHECK(linkat(dir, "nested", dir, "dir-copy", 0) == -1 && (denied() || errno == EISDIR));
    missing(FIXTURE "/dir-copy");

    /* Both trees are writable by this UID. Test the boundary both ways. */
    CHECK(!mkdir(SCRATCH, 0700));
    int fd = open(SCRATCH "/source", NEW_FLAGS, 0600);
    CHECK(fd >= 0 && !close(fd));
    CHECK(link(SECOND, SCRATCH "/from-home") == -1 && denied());
    CHECK(link(SCRATCH "/source", FIXTURE "/from-tmp") == -1 && denied());
    missing(SCRATCH "/from-home");
    missing(FIXTURE "/from-tmp");
    CHECK(!unlink(SCRATCH "/source") && !rmdir(SCRATCH));
}

static void stage(void)
{
    missing(SCRATCH);
    /* mkdir and O_EXCL refuse a preexisting fixture, even on a repeated run. */
    CHECK(!mkdir(FIXTURE, 0700));
    int dir = open(FIXTURE, DIR_FLAGS);
    CHECK(dir >= 0 && !mkdirat(dir, "nested", 0700));
    int sub = openat(dir, "nested", DIR_FLAGS);
    CHECK(sub >= 0);
    int fd = openat(dir, "original", NEW_FLAGS, 0600);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st) && st.st_nlink == 1 && st.st_ino);
    struct record want = expected(&st), start = want;
    memcpy(start.state, "pending", sizeof start.state);
    CHECK(write(fd, &start, sizeof start) == (ssize_t)sizeof start && !close(fd));
    CHECK(!linkat(dir, "original", sub, "first", 0));
    check_file(SOURCE, &start, 2);
    check_file(FIRST, &start, 2);
    CHECK(!link(FIRST, SECOND));
    CHECK(linkat(dir, "original", sub, "first", 0) == -1 && errno == EEXIST);
    check_file(SECOND, &start, 3);

    fd = openat(sub, "first", O_RDWR | O_NOFOLLOW);
    CHECK(fd >= 0 && write(fd, &want, sizeof want) == (ssize_t)sizeof want);
    CHECK(write(fd, "tail", 4) == 4 && !close(fd));
    CHECK(!stat(SOURCE, &st) && st.st_size == (off_t)sizeof want + 4);
    fd = openat(dir, "second", O_RDWR | O_NOFOLLOW);
    char tail[4];
    CHECK(fd >= 0 && pread(fd, tail, sizeof tail, sizeof want) == 4 && !memcmp(tail, "tail", 4));
    CHECK(!ftruncate(fd, sizeof want) && !fsync(fd) && !close(fd));
    CHECK(!renameat(dir, "original", sub, "first"));
    check_file(SOURCE, &want, 3);
    check_file(FIRST, &want, 3);
    check_file(SECOND, &want, 3);
    CHECK(!close(sub));
    CHECK(!unlink(SOURCE));
    missing(SOURCE);
    check_file(FIRST, &want, 2);
    check_file(SECOND, &want, 2);
    CHECK(!symlinkat("second", dir, "relative"));
    CHECK(!symlinkat(RGB, dir, "rgb.txt"));
    check_links(dir, &want);
    boundaries(dir);
    check_file(FIRST, &want, 2);
    check_file(SECOND, &want, 2);
    CHECK(!close(dir));
}

static void verify(void)
{
    /* Validate names, owner, original device/inode and the fixture signature
       before removing anything. No recursive deletion and no open targets. */
    struct stat st;
    CHECK(!lstat(FIXTURE, &st) && S_ISDIR(st.st_mode) && st.st_uid == DESKTOP_UID);
    int dir = open(FIXTURE, DIR_FLAGS);
    CHECK(dir >= 0);
    CHECK(!fstatat(dir, "nested", &st, AT_SYMLINK_NOFOLLOW) &&
          S_ISDIR(st.st_mode) && st.st_uid == DESKTOP_UID);
    missing(SOURCE);
    CHECK(!lstat(FIRST, &st) && S_ISREG(st.st_mode));
    struct record want = expected(&st);
    check_file(FIRST, &want, 2);
    check_file(SECOND, &want, 2);
    check_links(dir, &want);
    CHECK(!unlinkat(dir, "relative", 0) && !unlinkat(dir, "rgb.txt", 0));
    CHECK(!unlink(FIRST));
    missing(FIRST);
    check_file(SECOND, &want, 1);
    CHECK(!unlink(SECOND));
    CHECK(!unlinkat(dir, "nested", AT_REMOVEDIR));
    CHECK(!close(dir) && !rmdir(FIXTURE));
    missing(FIXTURE);
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "stage") && strcmp(argv[1], "verify"))) {
        fputs("Usage: guest_hardlinks stage|verify\n", stderr);
        return 2;
    }
    CHECK(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID);
    if (!strcmp(argv[1], "stage")) stage();
    else verify();
    printf("guest hardlinks %s OK\n", argv[1]);
    return 0;
}
