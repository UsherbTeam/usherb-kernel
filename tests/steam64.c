/* SPDX-License-Identifier: GPL-2.0-only */
/* Disposable offline test only. Install a checked amd64 bootstrap into a
 * new guest directory, then ask its own glibc loader to list dependencies.
 * The actual startup is a separate run through xsession and steam-probe. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../desktop.h"

#define ROOT DESKTOP_HOME "/.local/share/Steam"
#define CLIENT ROOT "/steamrt64/steam"
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "steam64 prep: line %d failed (%s), errno %d\n", \
            __LINE__, #expr, errno); return 1; } } while (0)

int main(int argc, char **argv)
{
    static const char header[] = "USHERB-STEAM64\n";
    static unsigned char buf[128 * 1024];
    char path[80];
    struct stat st;
    CHECK(argc == 2 && (!strcmp(argv[1], "1792618285") || !strcmp(argv[1], "1797911173")));
    CHECK(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID &&
          getgid() == DESKTOP_UID && getegid() == DESKTOP_UID);
    umask(0077);
    snprintf(path, sizeof path, "/opt/audit/steam64-%s", argv[1]);
    int src = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    CHECK(src >= 0 && !fstat(src, &st) && S_ISREG(st.st_mode) && !(st.st_mode & 0111));
    off_t size = st.st_size - (off_t)(sizeof header - 1);
    CHECK(size >= 64 && size <= (16 << 20));
    CHECK(read(src, buf, sizeof header - 1) == (ssize_t)sizeof header - 1 &&
          !memcmp(buf, header, sizeof header - 1));
    /* Require a new Steam installation, never touch an existing one. */
    const char *dirs[] = {DESKTOP_HOME "/.local", DESKTOP_HOME "/.local/share"};
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; ++i) {
        CHECK(!mkdir(dirs[i], 0700) || errno == EEXIST);
        CHECK(!lstat(dirs[i], &st) && S_ISDIR(st.st_mode) && st.st_uid == DESKTOP_UID);
    }
    CHECK(!mkdir(ROOT, 0700) && !mkdir(ROOT "/steamrt64", 0700));
    /* Model a previously updated installation, including the two
       spellings used for the links on opposite sides of its restart. */
    CHECK(!mkdir(DESKTOP_HOME "/.steam", 0700) || errno == EEXIST);
    CHECK(!symlink(ROOT "/", DESKTOP_HOME "/.steam/root"));
    CHECK(!symlink(ROOT, DESKTOP_HOME "/.steam/steam"));
    int dst = open(CLIENT, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0700);
    CHECK(dst >= 0);
    off_t copied = 0;
    while (copied < size) {
        ssize_t n = read(src, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n > 0 && n <= size - copied);
        for (ssize_t pos = 0; pos < n;) {
            ssize_t out = write(dst, buf + pos, n - pos);
            if (out < 0 && errno == EINTR) continue;
            CHECK(out > 0);
            pos += out;
        }
        copied += n;
    }
    CHECK(!close(src) && !close(dst));
    /* Usherb checks the native-disk allowlist at X_OK and again on exec. */
    CHECK(!access(CLIENT, X_OK) && !chdir(ROOT));
    printf("Steam amd64 %s staged on empty Home, UID %u\n", argv[1], (unsigned)getuid());
    fflush(stdout);
    char *args[] = {CLIENT, NULL};
    char *env[] = {"HOME=" DESKTOP_HOME, "LANG=C", "TMPDIR=" DESKTOP_TMP,
                   "LD_LIBRARY_PATH=" ROOT "/steamrt64:" ROOT "/ubuntu12_64:/lib/x86_64-linux-gnu:/lib32",
                   "LD_TRACE_LOADED_OBJECTS=1", NULL};
    execve(CLIENT, args, env);
    perror("steam64 prep: execve");
    return 126;
}
