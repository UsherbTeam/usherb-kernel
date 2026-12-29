/* SPDX-License-Identifier: GPL-2.0-only */
/* Built twice (PIE and ET_EXEC) against Ubuntu's i386 glibc. */
#define _GNU_SOURCE
#include <errno.h>
#include <dirent.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/statfs.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <stdio.h>
#include <unistd.h>

_Static_assert(sizeof(void *) == 4, "expected i386 pointers");

/* Use unredirected, narrow glibc interfaces like legacy i386 loaders.
   Compare the very same entries against their 64-bit stat records. */
static int manifests(void)
{
    DIR *dir = opendir("/usr/share/vulkan/icd.d");
    if (!dir) return 0;
    int seen = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) seen = 0;
            break;
        }
        if (strncmp(entry->d_name, "lvp_icd", 7)) continue;
        struct stat st;
        struct stat64 wide;
        if (!entry->d_ino ||
            fstatat(dirfd(dir), entry->d_name, &st, 0) ||
            fstatat64(dirfd(dir), entry->d_name, &wide, 0) ||
            !S_ISREG(st.st_mode) || entry->d_ino != st.st_ino ||
            st.st_ino != wide.st_ino || st.st_size <= 0) {
            seen = 0;
            break;
        }
        seen = 1;
    }
    return !closedir(dir) && seen;
}

int main(int argc, char **argv)
{
    if (argc != 1 || !argv[0] || getpid() <= 1) return 2;
    /* Check that the loader set up TLS before returning to main. */
    errno = 0;
    if (close(-1) != -1 || errno != EBADF) return 3;
    /* Linux scales all memory fields together once byte counts overflow
       i386. Verify against the same physical pool exported by procfs. */
    struct sysinfo ram;
    _Static_assert(sizeof ram == 64, "i386 sysinfo");
    char line[29] = {0};
    int proc = open("/proc/meminfo", O_RDONLY);
    if (proc < 0 || read(proc, line, 28) != 28 || close(proc) || sysinfo(&ram)) return 9;
    unsigned long long total = (unsigned long long)ram.totalram * ram.mem_unit;
    if (!total || total != (strtoull(line + 16, NULL, 10) << 10) ||
        ram.mem_unit != (total > UINT32_MAX ? 4096U : 1U) ||
        ram.freeram > ram.totalram || !ram.procs) return 10;
    /* The additional x86-64 windows cannot wrap into i386 private memory. */
    int pool = memfd_create("compat", MFD_CLOEXEC);
    if (pool < 0 || ftruncate(pool, 4096)) return 11;
    void *view[64];
    for (unsigned i = 0; i < 64; ++i) {
        view[i] = mmap(NULL, 4096, PROT_READ, MAP_SHARED, pool, 0);
        if ((uintptr_t)view[i] != (3UL << 30) + (i << 24)) return 12;
    }
    if (mmap(NULL, 4096, PROT_READ, MAP_SHARED, pool, 0) != MAP_FAILED ||
        errno != ENOMEM || close(pool)) return 13;
    for (unsigned i = 0; i < 64; ++i) if (munmap(view[i], 4096)) return 14;
    if (!manifests()) return 15;
    puts("i386 readdir and stat Vulkan ICD inode OK");
    printf("i386 application RAM %llu MiB\n", total >> 20);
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
