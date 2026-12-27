/* SPDX-License-Identifier: GPL-2.0-only */
/* Built twice (PIE and ET_EXEC) against Ubuntu's i386 glibc. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <stdio.h>
#include <unistd.h>

_Static_assert(sizeof(void *) == 4, "expected i386 pointers");

int main(int argc, char **argv)
{
    if (argc != 1 || !argv[0] || getpid() <= 1) return 2;
    /* Check that the loader set up TLS before returning to main. */
    errno = 0;
    if (close(-1) != -1 || errno != EBADF) return 3;
    puts("elf32dynamic OK");
    /* An i386 installer must be able to see the full free space on Home.
     * Compare the old syscall and the glibc 64-bit path and FD interfaces. */
    struct statfs64 info, byfd;
    _Static_assert(sizeof(info) == 84, "i386 statfs64");
    uint32_t old[17];
    const char *home = getuid() == 1000 ? "/home/guest" : "/home/desktop";
    int fd = open(home, O_RDONLY | O_DIRECTORY);
    if (fd < 0 || statfs64(home, &info) || fstatfs64(fd, &byfd)) return 4;
    if (syscall(SYS_statfs, home, old) || old[1] != (uint32_t)info.f_bsize ||
        old[2] != info.f_blocks || old[4] != info.f_bavail || old[10] != old[1]) return 5;
    if (byfd.f_bsize != info.f_bsize || byfd.f_bavail != info.f_bavail ||
        info.f_bavail > info.f_blocks || info.f_frsize != info.f_bsize) return 6;
    if (syscall(SYS_fstatfs64, fd, sizeof info - 1, &info) != -1 || errno != EINVAL) return 7;
    if (close(fd) != 0) return 8;
    unsigned long long bytes = (unsigned long long)info.f_bsize * info.f_blocks;
    return printf("i386 Home capacity %llu MiB\n", bytes >> 20) < 0;
}
