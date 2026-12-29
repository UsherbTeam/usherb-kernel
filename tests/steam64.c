/* SPDX-License-Identifier: GPL-2.0-only */
/* Disposable offline test only. Install a checked amd64 bootstrap into a
 * new guest directory, then ask its own glibc loader to list dependencies.
 * The actual startup is a separate run through xsession and steam-probe. */
#define _GNU_SOURCE
#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../desktop.h"

#define ROOT STEAM_HOME "/.local/share/Steam"
#define CLIENT ROOT "/steamrt64/steam"
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "steam64 prep: line %d failed (%s), errno %d\n", \
            __LINE__, #expr, errno); return 1; } } while (0)

/* The immutable input envelopes are created only after the archive hash and
 * exact member names have been checked. Destination paths are fixed here. */
static int stage(const char *version, const char *name)
{
    static const char header[] = "USHERB-STEAM64\n";
    static unsigned char buf[128 * 1024];
    char path[160], dest[160];
    struct stat st;
    int program = !strcmp(name, "steamrt64/steam");
    int len = snprintf(path, sizeof path, "/opt/audit/steam64-%s%s%s", version,
                     program ? "" : "-ui/", program ? "" : name);
    CHECK(len > 0 && len < (int)sizeof path);
    len = snprintf(dest, sizeof dest, ROOT "/%s", name);
    CHECK(len > 0 && len < (int)sizeof dest);
    printf("Steam audit staging %s\n", name);
    int src = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    CHECK(src >= 0 && !fstat(src, &st) && S_ISREG(st.st_mode) && !(st.st_mode & 0111));
    off_t size = st.st_size - (off_t)(sizeof header - 1);
    CHECK(size >= 8 && size <= (program ? 16 << 20 : 32 << 20));
    CHECK(read(src, buf, sizeof header - 1) == (ssize_t)sizeof header - 1 &&
          !memcmp(buf, header, sizeof header - 1));
    int dst = open(dest, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, program ? 0700 : 0600);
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
    return 0;
}

int main(int argc, char **argv)
{
    static const char *const ui[] = {
        "clientui/fonts/GoNotoKurrent-Regular.ttf",
        "clientui/fonts/GoNotoKurrent-Bold.ttf",
        "clientui/fonts/clientui.uifont",
        "public/steambootstrapper_english.txt",
    };
    struct stat st;
    CHECK(argc == 3 && (!strcmp(argv[1], "1792618285") || !strcmp(argv[1], "1797911173")));
    CHECK(!strcmp(argv[2], "xwin") || !strcmp(argv[2], "sdl"));
    CHECK(syscall(USHERB_IS_STEAM) == 1);
    CHECK(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID &&
          getgid() == DESKTOP_UID && getegid() == DESKTOP_UID);
    umask(0077);
    /* Require a new Steam installation, never touch an existing one. */
    const char *dirs[] = {STEAM_HOME "/.local", STEAM_HOME "/.local/share"};
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; ++i) {
        CHECK(!mkdir(dirs[i], 0700) || errno == EEXIST);
        CHECK(!lstat(dirs[i], &st) && S_ISDIR(st.st_mode) && st.st_uid == DESKTOP_UID);
    }
    CHECK(!mkdir(ROOT, 0700) && !mkdir(ROOT "/steamrt64", 0700));
    /* Model a previously updated installation, including the two
       spellings used for the links on opposite sides of its restart. */
    CHECK(!mkdir(STEAM_HOME "/.steam", 0700) || errno == EEXIST);
    CHECK(!symlink(ROOT "/", STEAM_HOME "/.steam/root"));
    CHECK(!symlink(ROOT, STEAM_HOME "/.steam/steam"));
    CHECK(!mkdir(ROOT "/public", 0700) && !mkdir(ROOT "/clientui", 0700) &&
          !mkdir(ROOT "/clientui/fonts", 0700));
    CHECK(!stage(argv[1], "steamrt64/steam"));
    for (unsigned i = 0; i < sizeof ui / sizeof ui[0]; ++i)
        CHECK(!stage(argv[1], ui[i]));
    /* Exercise the native X11 fallback in a separate fresh VM so that a
     * working SDL run cannot hide a crash in the original configuration. */
    if (!strcmp(argv[2], "sdl")) {
        CHECK(!stage(argv[1], "steamrt64/libSDL3.so.0"));
        CHECK(!stage(argv[1], "steamrt64/libSDL3_ttf.so.0"));
        /* Resolve under the same uid and loader as the client. A failed
           dlopen is actionable even when the updater silently tries Xlib. */
        const char *libs[] = { ROOT "/steamrt64/libSDL3.so.0", ROOT "/steamrt64/libSDL3_ttf.so.0" };
        for (unsigned i = 0; i < 2; ++i) {
            void *handle = dlopen(libs[i], RTLD_NOW | RTLD_GLOBAL);
            if (!handle) fprintf(stderr, "Steam audit dlopen %s: %s\n", libs[i], dlerror());
            else printf("Steam audit dlopen OK %s\n", libs[i]);
        }
    }
    /* Usherb checks the native-disk allowlist at X_OK and again on exec. */
    CHECK(!access(CLIENT, X_OK) && !chdir(ROOT));
    printf("Steam amd64 %s staged on empty Home, UID %u\n", argv[1], (unsigned)getuid());
    fflush(stdout);
    char *args[] = {CLIENT, NULL};
    char *env[] = {"HOME=" STEAM_HOME, "LANG=C", "TMPDIR=" STEAM_TMP,
                   "LD_LIBRARY_PATH=" ROOT "/steamrt64:" ROOT "/ubuntu12_64:/lib/x86_64-linux-gnu:/lib32",
                   "LD_TRACE_LOADED_OBJECTS=1", NULL};
    execve(CLIENT, args, env);
    perror("steam64 prep: execve");
    return 126;
}
