/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional, disposable Game Runtime diagnostic. No Steam client or credentials.
 * /run/host is pressure-vessel's view of the Usherb guest, never the CI host. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/vfs.h>
#include <unistd.h>
#include "../desktop.h"

#define RUNTIME GAME_HOME "/SteamLinuxRuntime_4"
#define GUEST "/run/host/usr/bin/"
#define ABI64 GUEST "slr4-abi"
#define ABI32 GUEST "slr4-abi32"
#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "SLR4 check failed at line %d, errno %d\n", __LINE__, errno); \
    return 1; } } while (0)

static int isolated(void)
{
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID) return 0;
#ifdef __x86_64__
    if (syscall(USHERB_IS_STEAM) != 0 || syscall(USHERB_IS_GAME) != 1) return 0;
#endif
    return access(STEAM_HOME, F_OK) && access(DESKTOP_HOME, F_OK) &&
           !access(GAME_HOME, X_OK) && getenv("HOME") && !strcmp(getenv("HOME"), GAME_HOME) &&
           !getenv("SteamAppId") && !getenv("STEAM_COMPAT_APP_ID");
}

#ifdef __x86_64__
static int storage(const char *phase)
{
    struct statfs fs;
    CHECK(!statfs(GAME_HOME, &fs) && fs.f_type == 0x55534842 &&
          fs.f_bsize == 131072 && fs.f_files == 61440 && fs.f_blocks == 64512 &&
          fs.f_bavail <= fs.f_blocks && fs.f_ffree <= fs.f_files);
    printf("SLR4 M4 %s free blocks %llu inodes %llu\n", phase,
           (unsigned long long)fs.f_bavail, (unsigned long long)fs.f_ffree);
    return 0;
}
#endif

#ifdef SLR4_SUPERVISOR
#include "slr4_display.h"

#define TOOL "/usr/lib/usherb/steam-pe64"
#define BRIDGE TOOL "/steamrt4/beacon"
#define PROGRAM "/usr/lib/wine/x86_64-windows/beacon.exe"
#define WINDOW_PROGRAM "/usr/lib/wine/x86_64-windows/gdi.exe"
#define WINDOW_BRIDGE TOOL "/steamrt4/gdi"

static int launch_graphics(pid_t server)
{
    (void)server;
    pid_t parent = getpid(), client = fork();
    if (!client) {
        slr4_guard(parent);
        execl(RUNTIME "/run", RUNTIME "/run", "--", ABI64, "--graphics", (char *)NULL);
        perror("SLR4 graphical run");
        _exit(126);
    }
    int status = -1;
    pid_t done = -1;
    if (client > 0) {
        do done = waitpid(client, &status, 0); while (done < 0 && errno == EINTR);
    }
    printf("SLR4 graphical runtime wait %d\n", status);
    return client > 0 && done == client && WIFEXITED(status) && !WEXITSTATUS(status);
}

static int launch_approved(void)
{
    /* Launch the ordinary compatibility tool on the client side. The
     * only runtime selection is a per-program mediator on the system disk.
     * AppID 0 is reserved for the bundled program, without an account. */
    CHECK(!access(BRIDGE, X_OK) && !access(TOOL "/proton", X_OK) &&
          !access(PROGRAM, R_OK) && !clearenv() &&
          !setenv("STEAM_COMPAT_CLIENT_INSTALL_PATH", STEAM_PROFILE_ROOT, 1) &&
          !setenv("STEAM_COMPAT_DATA_PATH", STEAM_PROFILE_ROOT "/steamapps/compatdata/0", 1) &&
          !setenv("STEAM_COMPAT_APP_ID", "0", 1));
    puts("SLR4 invoking the installed PE64 compatibility tool");
    execl(TOOL "/proton", TOOL "/proton", "waitforexitandrun", PROGRAM, (char *)NULL);
    perror("SLR4 compatibility tool");
    return 126;
}

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    int graphics = argc == 2 && !strcmp(argv[1], "--graphics");
    int launcher = argc == 2 && !strcmp(argv[1], "--launcher");
    int receiving = 0;
    int window = argc == 3 && !strcmp(argv[2], WINDOW_PROGRAM);
    int approved = argc == 3 && !strcmp(argv[1], "waitforexitandrun") &&
                   (window || !strcmp(argv[2], PROGRAM));
    CHECK(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID &&
          getgid() == DESKTOP_UID && getegid() == DESKTOP_UID);
    if (approved) {
        char exe[512] = {0};
        const char *compat = getenv("STEAM_COMPAT_DATA_PATH");
        CHECK(readlink("/proc/self/exe", exe, sizeof exe - 1) > 0 &&
              !strcmp(exe, window ? WINDOW_BRIDGE : BRIDGE) && isolated() && compat &&
              !strcmp(compat, GAME_HOME "/.local/share/Steam/steamapps/compatdata/0") &&
              !getenv("DBUS_SESSION_BUS_ADDRESS") && !getenv("DISPLAY") &&
              !getenv("XAUTHORITY") && !access(argv[2], R_OK));
        struct stat input;
        CHECK(!fstat(STDIN_FILENO, &input));
        receiving = S_ISFIFO(input.st_mode);
        CHECK(!window || receiving);
        if (receiving) {
            /* The ordinary profile transition retains only an anonymous
             * read pipe. Never accept a directory or a client-side file.
             * The isolated local-copy test starts without the old fixture. */
            struct stat previous;
            CHECK((fcntl(0, F_GETFL) & O_ACCMODE) == O_RDONLY &&
                  lstat(RUNTIME, &previous) < 0 && errno == ENOENT);
        }
        puts("SLR4 approved game mediator in private GAME profile OK");
    } else {
        CHECK((argc == 1 || graphics || launcher) && syscall(USHERB_IS_STEAM) == 1 &&
              syscall(USHERB_IS_GAME) == 0 && !syscall(USHERB_PRIVATE_TMP));
        if (launcher) return launch_approved();
        CHECK(!syscall(USHERB_ENTER_GAME) && syscall(USHERB_IS_GAME) == 1 &&
              !syscall(USHERB_PRIVATE_TMP));
    }
    umask(0077);
    if (receiving) {
        struct statfs space;
        CHECK(!chdir(GAME_HOME) && !statfs(GAME_HOME, &space) &&
              space.f_bavail >= 13501 && space.f_ffree >= 17124);
    } else {
        CHECK(!chdir(RUNTIME) && !access("run", X_OK));
    }
    /* The compatibility tool clears client-provided names on handoff. */
    const char *user = approved ? "games" : getenv("USER");
    CHECK(user && *user && strlen(user) <= 24 &&
          !user[strspn(user, "abcdefghijklmnopqrstuvwxyz0123456789_-")]);
    char name[25];
    strcpy(name, user);
    CHECK(!clearenv() && !setenv("HOME", GAME_HOME, 1) &&
          !setenv("USER", name, 1) && !setenv("LOGNAME", name, 1) &&
          !setenv("SHELL", "/bin/bash", 1) && !setenv("LANG", "en_US.UTF-8", 1) &&
          !setenv("PATH", "/usr/lib/usherb-runtime/bin:/usr/bin:/bin", 1) &&
          !setenv("TMPDIR", "/tmp", 1) && !setenv("XDG_RUNTIME_DIR", DESKTOP_RUN, 1) &&
          !setenv("XDG_DATA_HOME", GAME_HOME "/.local/share", 1) &&
          !setenv("PRESSURE_VESSEL_GENERATE_LOCALES", "0", 1) &&
          !setenv("PRESSURE_VESSEL_FILESYSTEMS_RW", DESKTOP_RUN, 1) &&
          !setenv("MESA_SHADER_CACHE_DISABLE", "true", 1) &&
          !setenv("LP_NUM_THREADS", "1", 1) && !setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1));
    CHECK(isolated() && !storage("source"));
    puts("SLR4 private game profile OK");
    if (graphics) return slr4_display(launch_graphics);
    if (window) {
        /* Only the extra diagnostic image installs this private observer.
         * It starts Xvfb after handoff and never uses an inherited display. */
        execl("/usr/bin/slr4-x11", "/usr/bin/slr4-x11", (char *)NULL);
        perror("SLR4 window observer");
        return 126;
    }
    /* Valve's flatpak_run_add_x11_args adds --tmpfs /tmp/.X11-unix
     * even without DISPLAY. Supply the mountpoint in our private /tmp
     * without opening a socket or accepting a pre-existing directory. */
    struct stat visible, backing, mountpoint;
    CHECK(!lstat("/tmp", &visible) && !lstat(GAME_TMP, &backing) &&
          S_ISDIR(visible.st_mode) && S_ISDIR(backing.st_mode) &&
          visible.st_dev == backing.st_dev && visible.st_ino == backing.st_ino &&
          visible.st_uid == DESKTOP_UID && !(visible.st_mode & 0077) &&
          !mkdir("/tmp/.X11-unix", 0700) && !lstat(GAME_TMP "/.X11-unix", &mountpoint) &&
          S_ISDIR(mountpoint.st_mode) && mountpoint.st_uid == DESKTOP_UID &&
          (mountpoint.st_mode & 07777) == 0700);
    puts("SLR4 private headless X11 mountpoint OK");
    if (receiving) {
        execl("/usr/bin/python3.12", "/usr/bin/python3.12", "-I", "-B", "-S",
              "/usr/share/usherb/slr4_local.py", "--receive", (char *)NULL);
        perror("SLR4 private importer");
        return 126;
    }
    execl(RUNTIME "/run", RUNTIME "/run", "--", ABI64,
          approved ? "--approved" : "--inside", (char *)NULL);
    perror("SLR4 run");
    return 126;
}

#else
#include <dlfcn.h>
#include <gnu/libc-version.h>
#include <spawn.h>
#include <sys/auxv.h>
#include "../sha256.h"

#ifdef __x86_64__
#define ARCH "amd64"
#define BINARY ABI64
#else
#define ARCH "i386"
#define BINARY ABI32
#endif

/* pv-adverb can select a graphics provider's libc. Check the actual pivot
 * and runtime identity separately from the reported glibc ABI. */
static int platform(void)
{
    char path[512] = {0}, data[8192] = {0};
    CHECK(readlink("/proc/self/exe", path, sizeof path - 1) > 0 && !strcmp(path, BINARY));
    CHECK(!access("/usr/lib/pressure-vessel/from-host/libexec/steam-runtime-tools-0/pv-adverb", R_OK));
    int fd = open("/usr/lib/os-release", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    ssize_t n = read(fd, data, sizeof data - 1);
    CHECK(!close(fd) && n > 0 && n < (ssize_t)sizeof data - 1);
    SHA256_HASH actual;
    unsigned char pinned[SHA256_HASH_SIZE + 1];
    Sha256Calculate(data, (uint32_t)n, &actual);
    fd = open("/run/host/usr/share/usherb/slr4-release.sha256", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    n = read(fd, pinned, sizeof pinned);
    CHECK(!close(fd) && n == SHA256_HASH_SIZE && !memcmp(actual.bytes, pinned, SHA256_HASH_SIZE));
    CHECK(getauxval(AT_PAGESZ) == 4096);
    const char *libc = gnu_get_libc_version();
    CHECK(libc && !strncmp(libc, "2.", 2) && strlen(libc) == 4 &&
          strspn(libc + 2, "0123456789") == 2 && strcmp(libc, "2.34") >= 0);
    printf("SLR4 " ARCH " pivot OK, glibc %s\n", libc);
    return 0;
}

static int graphics_abi(void)
{
    static const struct { const char *lib, *symbol; } required[] = {
        { "libX11.so.6", "XOpenDisplay" }, { "libEGL.so.1", "eglGetProcAddress" },
        { "libGL.so.1", "glXGetProcAddressARB" }, { "libvulkan.so.1", "vkGetInstanceProcAddr" },
    };
    for (unsigned i = 0; i < sizeof required / sizeof *required; ++i) {
        void *lib = dlopen(required[i].lib, RTLD_NOW | RTLD_LOCAL);
        if (!lib || !dlsym(lib, required[i].symbol)) {
            fprintf(stderr, "SLR4 " ARCH " missing %s in %s\n", required[i].symbol, required[i].lib);
            return 1;
        }
        CHECK(!dlclose(lib));
    }
    puts("SLR4 " ARCH " X11 EGL GLX Vulkan symbols OK");
    return 0;
}

#ifdef __x86_64__
static int child(const char *binary, const char *option)
{
    char *args[] = { (char *)binary, (char *)option, NULL };
    pid_t pid, done;
    int status = -1;
    int rc = posix_spawn(&pid, binary, NULL, NULL, args, environ);
    if (!rc) {
        do done = waitpid(pid, &status, 0); while (done < 0 && errno == EINTR);
        if (done != pid) rc = errno;
    }
    printf("SLR4 %s spawn %d wait %d\n", strrchr(binary, '/') + 1, rc, status);
    return rc || !WIFEXITED(status) || WEXITSTATUS(status);
}
#endif

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    int graphics = argc == 2 && !strcmp(argv[1], "--graphics");
    int approved = 0, window = 0;
#ifdef USHERB_SLR4_PE
    approved = argc == 2 && !strcmp(argv[1], "--approved");
    window = argc == 2 && !strcmp(argv[1], "--window");
#endif
    CHECK(argc == 2 && (graphics || approved || window || !strcmp(argv[1], "--inside")));
    CHECK(isolated() && !platform() && !graphics_abi());
    puts("Steam Linux Runtime 4 " ARCH " ABI OK");
#ifdef __x86_64__
    CHECK(!storage("pivot"));
    if (!graphics && !window)
        CHECK(!getenv("DISPLAY") && !getenv("XAUTHORITY") && !getenv("WAYLAND_DISPLAY"));
#ifdef USHERB_SLR4_PE
    if (approved || window) {
        /* Preserve the real exit status through pv-adverb and run. */
        const char *program = "/run/host/usr/lib/usherb/slr4-proton11/files/bin/wine";
        execl(program, program, window ? "--window" : "--approved", (char *)NULL);
        perror("SLR4 approved program");
        return 126;
    }
#endif
    CHECK(!child(ABI32, "--inside"));
    const char *option = graphics ? "--x11" : NULL;
    int failures = child(GUEST "vkcheck", option);
    failures += child(GUEST "vkcheck32", option);
    if (graphics) failures += child(GUEST "shift-lane", "--verify");
    CHECK(!failures);
    puts(graphics ? "SLR4 Vulkan X11 and Shift Lane OK" : "SLR4 Vulkan offscreen OK");
#ifdef USHERB_SLR4_PE
    CHECK(!child("/run/host/usr/lib/usherb/slr4-proton11/files/bin/wine", "--probe"));
#endif
    CHECK(!storage("done"));
#endif
    return 0;
}
#endif
