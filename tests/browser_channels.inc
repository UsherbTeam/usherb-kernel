/* SPDX-License-Identifier: GPL-2.0-only */
static void browser_channels(void)
{
    enum { length = (25U << 20) + 16, cut = 16U << 20 };
    static const char *names[] = {"/dev/shm/.browser-request", "/dev/shm/.browser-response"};
    unsigned char *view[2];
    for (int i = 0; i < 2; ++i) {
        int fd = open(names[i], O_CREAT | O_EXCL | O_RDWR, 0600);
        CHECK(fd >= 0 && !ftruncate(fd, length));
        view[i] = mmap(0, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        CHECK(view[i] != MAP_FAILED && !close(fd));
        view[i][0] = 100 + i;
        view[i][cut - 1] = 11 + i;
        view[i][cut] = 21 + i;
        view[i][length - 1] = 31 + i;
    }
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        for (int i = 0; i < 2; ++i) {
            CHECK(!munmap(view[i], length));
            int fd = open(names[i], i ? O_RDWR : O_RDONLY);
            CHECK(fd >= 0 && !unlink(names[i]));
            unsigned char *page = mmap(0, 4096, PROT_READ, MAP_SHARED, fd, 0);
            unsigned char *all = mmap(0, length, PROT_READ | (i ? PROT_WRITE : 0), MAP_SHARED, fd, 0);
            CHECK(page != MAP_FAILED && all != MAP_FAILED && !close(fd));
            CHECK(page[0] == 100 + i && all[cut - 1] == 11 + i && all[cut] == 21 + i);
            CHECK(all[length - 1] == 31 + i);
            if (!i) {
                CHECK(mprotect(all, length, PROT_WRITE) == -1 && errno == EACCES);
            } else {
                all[0] = 88;
                CHECK(page[0] == 88);
                all[length - 1] = 42;
            }
            CHECK(!munmap(page, 4096) && !munmap(all, length));
        }
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(view[0][0] == 100 && view[0][length - 1] == 31);
    CHECK(view[1][0] == 88 && view[1][length - 1] == 42);
    CHECK(!munmap(view[0], length) && !munmap(view[1], length));
    static const char ok[] = "SteamRT two independent 25 MiB IPC channels OK\n";
    CHECK(write(1, ok, sizeof ok - 1) > 0);
}
