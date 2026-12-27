/* SPDX-License-Identifier: GPL-2.0-only */
/* Guest ABI test, run on the QEMU CPU configured with +rdrand. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "urandomtest FAIL line %d: %s (errno %d)\n", \
                __LINE__, #test, errno); \
        return 1; \
    } \
} while (0)

int main(void)
{
    const char *path = "/dev/urandom";
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    CHECK(fd >= 0);
    struct stat s;
    CHECK(fstat(fd, &s) == 0 && S_ISCHR(s.st_mode));
    CHECK(major(s.st_rdev) == 1 && minor(s.st_rdev) == 9);
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    /* One file read can span many getrandom calls, including a short tail. */
    unsigned char a[4099], b[4099];
    CHECK(getrandom(a, 16, GRND_INSECURE | GRND_NONBLOCK) == 16);
    CHECK(getrandom(a, 16, GRND_INSECURE | GRND_RANDOM) == -1 && errno == EINVAL);
    CHECK(getrandom(a, 16, 8) == -1 && errno == EINVAL);
    CHECK(read(fd, a, 0) == 0);
    CHECK(read(fd, a, sizeof a) == (ssize_t)sizeof a);
    CHECK(read(fd, b, sizeof b) == (ssize_t)sizeof b);
    CHECK(memcmp(a, b, sizeof a) != 0);
    CHECK(write(fd, "x", 1) == -1 && errno == EBADF);
    CHECK(close(fd) == 0);
    CHECK(open(path, O_WRONLY) == -1 && errno == EACCES);
    puts("urandomtest OK");
    return 0;
}
