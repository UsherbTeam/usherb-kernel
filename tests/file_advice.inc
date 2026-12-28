/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise glibc's 32-bit and 64-bit length ABIs and the short i386
 * system call. Advice does not imply a write or an offset change. */
static void file_advice(void)
{
    int fd = memfd_create("advice", MFD_CLOEXEC), ends[2];
    CHECK(fd >= 0 && write(fd, "ok", 2) == 2);
    const int hints[] = { POSIX_FADV_NORMAL, POSIX_FADV_RANDOM, POSIX_FADV_SEQUENTIAL,
                          POSIX_FADV_WILLNEED, POSIX_FADV_DONTNEED, POSIX_FADV_NOREUSE };
    for (unsigned i = 0; i < sizeof hints / sizeof hints[0]; ++i) {
        CHECK(!posix_fadvise(fd, 0, 0, hints[i]));
        CHECK(!posix_fadvise64(fd, 1LL << 33, 1LL << 34, hints[i]));
    }
#ifdef __i386__
    CHECK(!syscall(250, fd, 0, 1, 0x80000000u, POSIX_FADV_RANDOM));
    CHECK(syscall(250, fd, 0, 0, 2, 6) == -1 && errno == EINVAL);
#endif
    CHECK(posix_fadvise64(fd, 0, -1, POSIX_FADV_NORMAL) == EINVAL);
    CHECK(posix_fadvise(fd, 0, 2, 6) == EINVAL);
    char c = 0;
    CHECK(lseek(fd, 0, SEEK_CUR) == 2 && pread(fd, &c, 1, 0) == 1 && c == 'o');
    CHECK(!close(fd));
    CHECK(posix_fadvise(fd, 0, 1, POSIX_FADV_NORMAL) == EBADF);
    CHECK(!pipe(ends));
    CHECK(posix_fadvise(ends[0], 0, 0, POSIX_FADV_NORMAL) == ESPIPE);
    CHECK(!close(ends[0]) && !close(ends[1]));
    fd = open("/usr", O_PATH | O_DIRECTORY);
    CHECK(fd >= 0 && posix_fadvise(fd, 0, 1, POSIX_FADV_NORMAL) == EBADF);
    CHECK(!close(fd));
    puts("File advice, 64-bit ranges, descriptor errors and untouched contents OK");
}
