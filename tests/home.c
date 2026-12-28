/* SPDX-License-Identifier: GPL-2.0-only */
/* Run "hometest write" on a disposable disk, then "hometest read" after
   booting a new VM process with that same disk. The read pass never writes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "hometest FAIL line %d: %s (errno %d)\n", \
                __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

#define HOME "/home/desktop"
#define STAGE HOME "/.hometest-new"
#define SAVED HOME "/.hometest-saved"
#define NAME "/sparse.bin"

enum { KEEP = 52 };
static off_t limit, start;
static long block_size;
static int extended;
static const unsigned char tail[] = {0xff, 0, 'E', 0x80, 'N', 0, 'D', 0x7f};
static unsigned char pattern[128];

static unsigned long available(void)
{
    struct statfs s;
    CHECK(statfs(HOME, &s) == 0);
    CHECK((s.f_bsize == 32768 || s.f_bsize == 131072) && s.f_blocks == 64512);
    CHECK(s.f_frsize == s.f_bsize);
    CHECK((s.f_files == 9216 || s.f_files == 36864 || s.f_files == 61440) && s.f_ffree < s.f_files);
    if (!block_size) printf("Home names %lu\n", (unsigned long)s.f_files);
    extended = s.f_files >= 36864;
    if (!block_size) {
        block_size = s.f_bsize;
        start = block_size - 63;
        limit = (off_t)block_size * 65536;
    }
    CHECK(s.f_bsize == block_size);
    CHECK(s.f_bavail <= s.f_bfree && s.f_bfree < s.f_blocks);
    return s.f_bfree;
}

static void missing(const char *path)
{
    struct stat s;
    CHECK(stat(path, &s) == -1 && errno == ENOENT);
}

static void verify(int fd)
{
    struct stat s;
    CHECK(fstat(fd, &s) == 0 && S_ISREG(s.st_mode) && s.st_size == limit);
    CHECK(lseek(fd, 0, SEEK_END) == limit);
    CHECK(s.st_blksize == block_size && s.st_blocks == 2 * block_size / 512);

    unsigned char buf[128], expected[128] = {0};
    memcpy(expected, pattern, KEEP);
    CHECK(pread(fd, buf, sizeof buf, start) == (ssize_t)sizeof buf);
    CHECK(memcmp(buf, expected, sizeof buf) == 0);

    /* A hole at an offset beyond 1 GiB must read as zeros. */
    memset(expected, 0, sizeof expected);
    memset(buf, 0xff, sizeof buf);
    CHECK(pread(fd, buf, sizeof buf, limit * 3 / 4) == (ssize_t)sizeof buf);
    CHECK(memcmp(buf, expected, sizeof buf) == 0);

    CHECK(pread(fd, buf, sizeof buf, limit - (off_t)sizeof tail) == (ssize_t)sizeof tail);
    CHECK(memcmp(buf, tail, sizeof tail) == 0);
    CHECK(read(fd, buf, sizeof buf) == 0); /* pread left the cursor at EOF */
    CHECK(lseek(fd, 0, SEEK_DATA) == 0);
    CHECK(lseek(fd, 0, SEEK_HOLE) == block_size);
    CHECK(lseek(fd, block_size, SEEK_DATA) == limit - block_size);
    CHECK(lseek(fd, limit - 1, SEEK_HOLE) == limit);
    CHECK(lseek(fd, limit, SEEK_DATA) == -1 && errno == ENXIO);
    if (extended) {
        CHECK(s.st_atim.tv_sec == 1700000000 && s.st_atim.tv_nsec == 123456789);
        CHECK(s.st_mtim.tv_sec == 4200000000LL && s.st_mtim.tv_nsec == 654321);
        struct statx sx;
        CHECK(!statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &sx));
        CHECK((sx.stx_mask & (STATX_ATIME | STATX_MTIME)) == (STATX_ATIME | STATX_MTIME));
        CHECK(sx.stx_mtime.tv_sec == s.st_mtim.tv_sec && sx.stx_mtime.tv_nsec == 654321);
        CHECK(sx.stx_atime.tv_nsec == 123456789 && sx.stx_ctime.tv_sec == s.st_ctim.tv_sec);
    }
}

static void prepare(void)
{
    unsigned long before = available();
    CHECK(before >= 4);
    missing(SAVED);
    struct stat attr;
    mode_t old_mask = umask(0077);
    CHECK(mkdir(STAGE, 0777) == 0);
    umask(old_mask);
    CHECK(stat(STAGE, &attr) == 0 && (attr.st_mode & 0777) == 0700);
    CHECK(chmod(STAGE, 0710) == 0);
    int fd = open(STAGE "/new", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    CHECK(fchmod(fd, 0640) == 0);
    CHECK(pwrite(fd, pattern, sizeof pattern, start) == (ssize_t)sizeof pattern);
    CHECK(available() == before - 2);

    /* A v2 pwrite across 4 GiB must neither wrap the inode size nor alias
       a low logical block. Discard these blocks in the following truncate. */
    if (limit > ((off_t)4 << 30)) {
        off_t crossing = ((off_t)4 << 30) - 63;
        unsigned char buf[sizeof pattern];
        CHECK(pwrite(fd, pattern, sizeof pattern, crossing) == (ssize_t)sizeof pattern);
        CHECK(lseek(fd, 0, SEEK_END) == crossing + (off_t)sizeof pattern);
        CHECK(available() == before - 4);
        CHECK(pread(fd, buf, sizeof buf, crossing) == (ssize_t)sizeof buf);
        CHECK(!memcmp(buf, pattern, sizeof buf));
        CHECK(pread(fd, buf, sizeof buf, 0) == (ssize_t)sizeof buf);
        for (size_t i = 0; i < sizeof buf; ++i) CHECK(buf[i] == 0);
    }

    /* Discard the second block and part of the first, then regrow. */
    CHECK(ftruncate(fd, start + KEEP) == 0);
    CHECK(ftruncate(fd, limit) == 0);
    CHECK(available() == before - 1);
    CHECK(lseek(fd, -(off_t)sizeof tail, SEEK_END) == limit - (off_t)sizeof tail);
    CHECK(write(fd, tail, sizeof tail) == (ssize_t)sizeof tail);
    CHECK(available() == before - 2);
    CHECK(ftruncate(fd, limit + 1) == -1 && errno == EFBIG);
    CHECK(pwrite(fd, tail, 1, limit) == -1 && errno == EFBIG);
    if (extended) {
        struct timespec times[2] = {{1700000000, 123456789}, {4200000000LL, 0}};
        CHECK(!futimens(fd, times));
        times[0].tv_nsec = UTIME_OMIT;
        times[1].tv_nsec = 654321;
        CHECK(!utimensat(AT_FDCWD, STAGE "/new", times, 0));
        times[1].tv_nsec = 1000000000;
        CHECK(utimensat(AT_FDCWD, STAGE "/new", times, 0) == -1 && errno == EINVAL);
    }
    CHECK(fsync(fd) == 0);

    /* Rename both the open file and its parent. Keep using the same fd. */
    struct stat old, now;
    CHECK(fstat(fd, &old) == 0);
    CHECK(rename(STAGE "/new", STAGE NAME) == 0);
    missing(STAGE "/new");
    CHECK(rename(STAGE, SAVED) == 0);
    CHECK(stat(SAVED NAME, &now) == 0);
    CHECK(old.st_dev == now.st_dev && old.st_ino == now.st_ino);
    verify(fd);
    CHECK(close(fd) == 0);

    int tmp = open(SAVED "/discard", O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(tmp >= 0);
    if (extended) {
        CHECK(fallocate(tmp, 0, 0, block_size + 42) == 0);
        CHECK(available() == before - 4);
        CHECK(ftruncate(tmp, 1) == 0 && available() == before - 3);
    }
    CHECK(write(tmp, tail, sizeof tail) == (ssize_t)sizeof tail);
    CHECK(close(tmp) == 0);
    CHECK(available() == before - 3);
    CHECK(unlink(SAVED "/discard") == 0);
    CHECK(available() == before - 2);
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "write") && strcmp(argv[1], "read")))
        return 2;
    for (unsigned i = 0; i < sizeof pattern; ++i) pattern[i] = (unsigned char)(i * 197);
    int writing = !strcmp(argv[1], "write");
    if (writing) prepare();
    CHECK(available() <= 64512 - 2);
    missing(STAGE);
    missing(SAVED "/discard");
    struct stat attr;
    CHECK(stat(SAVED, &attr) == 0 && (attr.st_mode & 0777) == 0710);
    CHECK(stat(SAVED NAME, &attr) == 0 && (attr.st_mode & 0777) == 0640);
    int fd = open(SAVED NAME, O_RDONLY);
    CHECK(fd >= 0);
    verify(fd);
    CHECK(close(fd) == 0);
    printf("Home capacity %ld GiB, block %ld KiB\n", (long)(limit >> 30), block_size >> 10);
    puts(writing ? "hometest write OK" : "hometest read OK");
    return 0;
}
