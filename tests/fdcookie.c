/* SPDX-License-Identifier: GPL-2.0-only */
/* Emulate a child closing inherited descriptors while walking /proc/self/fd. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "fdcookietest FAIL line %d: %s\n", __LINE__, #test); \
        return 1; \
    } \
} while (0)

static int walk(const char *path)
{
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(dir >= 0);
    enum { COUNT = 7 };
    int files[COUNT];
    for (int i = 0; i < COUNT; ++i) {
        files[i] = open("/dev/null", O_RDONLY);
        CHECK(files[i] >= 0);
    }
    CHECK(close(files[2]) == 0); /* leave a hole before starting */
    files[2] = -1;
    int seen = 0;
    off64_t last = 0;
    for (;;) {
        struct dirent64 d;
        /* One x86-64 record at a time for fd numbers up to 999. */
        long n = syscall(SYS_getdents64, dir, &d, 24);
        if (!n) break;
        CHECK(n == 24 && d.d_reclen == n && d.d_off > last);
        last = d.d_off;
        if (d.d_name[0] == '.') continue;
        CHECK(d.d_type == DT_LNK);
        int fd = atoi(d.d_name);
        for (int i = 0; i < COUNT; ++i) if (files[i] == fd) {
            struct stat st;
            CHECK(fstatat(dir, d.d_name, &st, AT_SYMLINK_NOFOLLOW) == 0);
            CHECK(S_ISLNK(st.st_mode) && st.st_ino == d.d_ino);
            CHECK(close(fd) == 0);
            files[i] = -1;
            ++seen;
        }
    }
    CHECK(seen == COUNT - 1);
    CHECK(close(dir) == 0);
    return 0;
}

int main(void)
{
    if (walk("/proc/self/fd") || walk("/dev/fd")) return 1;
    puts("fdcookietest OK");
    return 0;
}
