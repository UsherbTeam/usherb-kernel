/* SPDX-License-Identifier: GPL-2.0-only */
/* Disposable guest only. Enter Valve's client container, then use its
 * instance-specific launch service for one fixed offline PE64 invocation.
 * /run/host is the Usherb guest's own desktop volume. Nothing is run on
 * the computer hosting the VM. No application, license or login is created. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

#define TEST "/usr/bin/steamrt-pe64test"
#define TOOL "/usr/lib/usherb/steam-pe64"
#define PROFILE_VDF STEAM_PROFILE_ROOT "/compatibilitytools.d/usherb-pe64.vdf"
#define LAUNCHER "/usr/bin/steam-runtime-launch-client"
#define BRIDGE TOOL "/steamrt4/beacon"
#define FROM_HOST "/usr/lib/pressure-vessel/from-host"
#define SERVICE "com.steampowered.PressureVessel.LaunchAlongsideSteam.Instance"
#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "SteamRT PE64 check failed at line %d, errno %d\n", __LINE__, errno); \
    return 1; } } while (0)

enum { VDF_LIMIT = 4096 };

/* Both the exact installed descriptor and the system tool's own manifest
 * must be visible after the pivot. Never execute a path provided by Home. */
static int read_vdf(const char *path, char *out, int personal)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return 0;
    struct stat st = {0};
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 &&
             st.st_size < VDF_LIMIT && (!personal || (st.st_uid == DESKTOP_UID &&
             st.st_nlink == 1 && !(st.st_mode & 0077)));
    size_t n = 0;
    while (ok && n < VDF_LIMIT) {
        ssize_t got = read(fd, out + n, VDF_LIMIT - n);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) ok = 0;
        if (got <= 0) break;
        n += (size_t)got;
    }
    close(fd);
    if (!ok || n != (size_t)st.st_size || memchr(out, 0, n)) return 0;
    out[n] = 0;
    return 1;
}

/* The generated VDF subset contains braces, strings and whitespace only.
 * A wildcard stands for the single, non-empty localized display label. */
static int tokens(const char *s, const char *const *expected)
{
    for (;;) {
        s += strspn(s, " \r\n\t");
        const char *want = *expected++;
        if (!want) return !*s;
        if (*want == '{' || *want == '}') {
            if (*s++ != *want) return 0;
            continue;
        }
        if (*s++ != '"') return 0;
        size_t n = strcspn(s, "\"\\\r\n");
        if (!n || s[n] != '"' ||
            (*want != '*' && (n != strlen(want) || memcmp(s, want, n)))) return 0;
        s += n + 1;
    }
}

static int installed(void)
{
    static const char *const descriptor[] = {
        "compatibilitytools", "{", "compat_tools", "{", "usherb-pe64", "{",
        "install_path", TOOL, "display_name", "*", "from_oslist", "windows",
        "to_oslist", "linux", "}", "}", "}", NULL
    };
    static const char *const manifest[] = {
        "manifest", "{", "version", "2", "commandline", "/proton %verb%", "}", NULL
    };
    char a[VDF_LIMIT], b[VDF_LIMIT];
    return read_vdf(PROFILE_VDF, a, 1) &&
           read_vdf("/run/host" TOOL "/compatibilitytool.vdf", b, 0) &&
           !strcmp(a, b) && tokens(a, descriptor) &&
           read_vdf("/run/host" TOOL "/toolmanifest.vdf", b, 0) && tokens(b, manifest) &&
           !access("/run/host" TOOL "/proton", X_OK);
}

/* The client launcher forwards the game's standard output across D-Bus.
 * Only emit known markers in order. Never copy arbitrary replies, the
 * environment or bus metadata to the diagnostic console. */
static int game_report(char *output, size_t length)
{
    static const char *const stages[] = {
        "SteamRT4 approved PE64 handoff OK",
        "SLR4 approved game mediator in private GAME profile OK",
        "SLR4 private game profile OK",
        "SLR4 private headless X11 mountpoint OK",
        "SLR4 amd64 pivot OK, glibc 2.41",
        "SLR4 amd64 X11 EGL GLX Vulkan symbols OK",
        "Steam Linux Runtime 4 amd64 ABI OK",
        "SLR4 approved PE64 after pivot SHA256 OK",
        "SLR4 isolated Proton 11 runinprefix starting",
        "SLR4 private C drive only OK",
        "SLR4 Proton 11 runinprefix Beacon Run five moves exit 74 OK",
    };
    unsigned seen = 0, count = sizeof stages / sizeof *stages;
    if (memchr(output, 0, length)) return 0;
    output[length] = 0;
    for (char *line; (line = strsep(&output, "\n")); ) {
        for (unsigned i = 0; i < count; ++i) {
            if (strcmp(line, stages[i])) continue;
            if (i != seen) return 0;
            puts(stages[seen++]);
            break;
        }
    }
    if (seen != count)
        fprintf(stderr, "SteamRT PE64 paired stages %u of %u\n", seen, count);
    return seen == count;
}

/* Bound each child lifetime and keep the result pipe one-way. A timeout,
 * signal, short write or another process's exit is never success. */
static int run(char *const args[], int expected, const char *message)
{
    int pipes[2];
    CHECK(!pipe2(pipes, O_CLOEXEC));
    pid_t parent = getpid(), child = fork();
    CHECK(child >= 0);
    if (!child) {
        int sink = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (sink < 3 || prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) ||
            getppid() != parent || dup2(sink, 0) < 0 ||
            dup2(pipes[1], 1) < 0 || dup2(sink, 2) < 0) _exit(125);
        execv(args[0], args);
        _exit(126);
    }
    close(pipes[1]);
    int status;
    pid_t exited = 0;
    unsigned budget = message ? 7200 : 18000;
    for (unsigned i = 0; i < budget; ++i) {
        exited = waitpid(child, &status, WNOHANG);
        if (exited == child || (exited < 0 && errno != EINTR)) break;
        usleep(25000);
    }
    if (exited == 0 || (exited < 0 && errno == EINTR)) {
        kill(child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    }
    CHECK(exited == child);
    int flags = fcntl(pipes[0], F_GETFL);
    CHECK(flags >= 0 && !fcntl(pipes[0], F_SETFL, flags | O_NONBLOCK));
    char received[8193];
    size_t n = 0;
    while (n < sizeof received - 1) {
        ssize_t got = read(pipes[0], received + n, sizeof received - 1 - n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        n += (size_t)got;
    }
    close(pipes[0]);
    int ok = n < sizeof received - 1 &&
             (message ? (n == strlen(message) && !memcmp(message, received, n)) :
              (expected == 74 && game_report(received, n)));
    if (!WIFEXITED(status) || WEXITSTATUS(status) != expected || !ok) {
        /* Do not leak diagnostics, D-Bus addresses or environment strings. */
        fprintf(stderr, "SteamRT PE64 %s wait status %d, output bytes %zu\n",
                expected ? "client" : "install", status, n);
        return 1;
    }
    return 0;
}

static int inside(int paired)
{
    char exe[512] = {0};
    CHECK(readlink("/proc/self/exe", exe, sizeof exe - 1) > 0 &&
          !strcmp(exe, "/run/host" TEST) &&
          !access(FROM_HOST "/libexec/steam-runtime-tools-0/pv-adverb", R_OK));
    CHECK(!getenv("DISPLAY") && !getenv("XAUTHORITY") && !getenv("WAYLAND_DISPLAY"));
    puts("SteamRT PE64 pressure-vessel pivot OK");
    CHECK(installed());
    puts("SteamRT PE64 compatibilitytools.d and toolmanifest OK");

    /* srt-client-container exports the unique service it started. Select
     * only that service, never an ambient fallback or a general host API. */
    const char *service = getenv("SRT_LAUNCHER_SERVICE_ALONGSIDE_STEAM");
    CHECK(service && !strncmp(service, SERVICE, sizeof SERVICE - 1));
    const char *instance = service + sizeof SERVICE - 1;
    size_t n = strspn(instance, "0123456789");
    CHECK(n && n <= 10 && !instance[n] && getenv("DBUS_SESSION_BUS_ADDRESS"));
    char bus[128];
    int length = snprintf(bus, sizeof bus, "--bus-name=%s", service);
    CHECK(length > 0 && (size_t)length < sizeof bus);
    /* Reserve the local diagnostics directory 0. No SteamAppId (which
     * denotes a real game process) or Steam session token is forwarded. */
    CHECK(!setenv("STEAM_COMPAT_CLIENT_INSTALL_PATH", STEAM_PROFILE_ROOT, 1) &&
          !setenv("STEAM_COMPAT_DATA_PATH", STEAM_PROFILE_ROOT "/steamapps/compatdata/0", 1) &&
          !setenv("STEAM_COMPAT_APP_ID", "0", 1));
    char *args[] = {
        LAUNCHER, bus, "--clear-env", "--directory=" STEAM_PROFILE_ROOT,
        "--pass-env=STEAM_COMPAT_CLIENT_INSTALL_PATH", "--pass-env=STEAM_COMPAT_DATA_PATH",
        "--pass-env=STEAM_COMPAT_APP_ID", "--", TOOL "/proton", "waitforexitandrun",
        paired ? "/usr/lib/wine/x86_64-windows/beacon.exe" : "/usr/lib/wine/x86_64-windows/argv.exe",
        paired ? NULL : "two words", "", "$HOME; $(exit 9)",
        "say\"hi", "Маяк", NULL
    };
    if (access(args[0], X_OK))
        args[0] = FROM_HOST "/bin/steam-runtime-launch-client";
    CHECK(!access(args[0], X_OK));
    puts("SteamRT PE64 instance launch service selected");
    if (paired) {
        CHECK(!run(args, 74, NULL));
        puts("SteamRT PE64 launch service returned Beacon Run status 74 OK");
    } else {
        CHECK(!run(args, 78, "Wine MSVCRT Unicode argv OK\r\n"));
        puts("SteamRT PE64 waitforexitandrun Unicode argv exit 78 OK");
    }
    return 0;
}

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    CHECK(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID &&
          getgid() == DESKTOP_UID && getegid() == DESKTOP_UID &&
          syscall(USHERB_IS_STEAM) == 1 && syscall(USHERB_IS_GAME) == 0);
    if (argc == 2 && !strcmp(argv[1], "--inside")) return inside(0);
    if (argc == 2 && !strcmp(argv[1], "--inside-paired")) return inside(1);
    int paired = argc == 2 && !strcmp(argv[1], "--game-runtime");
    CHECK((argc == 1 || paired) && !syscall(USHERB_PRIVATE_TMP));
    if (paired) {
        CHECK(!access(BRIDGE, X_OK) && !access(STEAM_PROFILE_TOOL, X_OK) &&
              access(STEAM_PROFILE_ROOT "/steamrt64/steam", F_OK) && errno == ENOENT &&
              access(GAME_HOME, F_OK) && errno == EACCES);
        puts("SteamRT PE64 separate client runtime without Steam executable OK");
    }
    CHECK(!access(STEAM_PROFILE_TOOL, X_OK) && !access(TOOL "/proton", X_OK) &&
          !chdir(STEAM_PROFILE_ROOT));
    umask(0077);
    const char *user = getenv("USER");
    CHECK(user && *user && strlen(user) <= 24 &&
          !user[strspn(user, "abcdefghijklmnopqrstuvwxyz0123456789_-")]);
    char name[25];
    strcpy(name, user);
    CHECK(!clearenv() && !setenv("HOME", STEAM_HOME, 1) &&
          !setenv("USER", name, 1) && !setenv("LOGNAME", name, 1) &&
          !setenv("LANG", "en_US.UTF-8", 1) && !setenv("SHELL", "/bin/bash", 1) &&
          !setenv("PATH", "/usr/lib/usherb-runtime/bin:/usr/bin:/bin", 1) &&
          !setenv("STEAMROOT", STEAM_PROFILE_ROOT, 1) && !setenv("TMPDIR", "/tmp", 1) &&
          !setenv("XDG_RUNTIME_DIR", DESKTOP_RUN, 1) &&
          !setenv("XDG_DATA_HOME", STEAM_HOME "/.local/share", 1) &&
          !setenv("PRESSURE_VESSEL_GENERATE_LOCALES", "0", 1) &&
          !setenv("PRESSURE_VESSEL_FILESYSTEMS_RW", DESKTOP_RUN, 1));
    /* pressure-vessel/flatpak-run-x11.c adds --tmpfs /tmp/.X11-unix
     * even with DISPLAY unset. The guest does not allow bwrap to create
     * mountpoints in a shared /tmp. Prepare only a new private directory
     * before entering the namespace. Never adopt an existing entry. */
    struct stat visible, backing, mountpoint;
    CHECK(!lstat("/tmp", &visible) && !lstat(STEAM_TMP, &backing) &&
          S_ISDIR(visible.st_mode) && S_ISDIR(backing.st_mode) &&
          visible.st_dev == backing.st_dev && visible.st_ino == backing.st_ino &&
          visible.st_uid == DESKTOP_UID && !(visible.st_mode & 0077) &&
          !mkdir("/tmp/.X11-unix", 0700) && !lstat(STEAM_TMP "/.X11-unix", &mountpoint) &&
          S_ISDIR(mountpoint.st_mode) && mountpoint.st_uid == DESKTOP_UID &&
          (mountpoint.st_mode & 07777) == 0700);
    puts("SteamRT PE64 private headless X11 mountpoint OK");
    char *install[] = {TOOL "/proton", "--install", NULL};
    CHECK(!run(install, 0, "Usherb PE64 descriptor installed. Restart Steam to rescan custom tools.\n"));
    puts("SteamRT PE64 descriptor installation OK");
    execl("/usr/bin/desktopbus", "desktopbus", "--", STEAM_PROFILE_TOOL, "--",
          "/run/host" TEST, paired ? "--inside-paired" : "--inside", (char *)NULL);
    return 126;
}
