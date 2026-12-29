/* SPDX-License-Identifier: GPL-2.0-only */
/* This test is linked without the Ubuntu crt entry, which would add
   __libc_start_main@GLIBC_2.34. Call the ordinary Xlib ABI available
   inside Valve's pinned SteamRT 3c (glibc 2.31) container. */
#define _GNU_SOURCE
#include <gnu/libc-version.h>
#include <dbus/dbus.h>
#include <locale.h>
#include <fcntl.h>
#include <errno.h>
#include <dlfcn.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/vfs.h>
#include <sys/un.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../fb3d.h"

/* wait status is only eight bits. A failing check on line 256 must
 * never look like success. Report only the compiled-in file and line. */
#define LINE_STR_(n) #n
#define LINE_STR(n) LINE_STR_(n)
#define CHECK(ok) do { if (!(ok)) { \
    static const char what[] = "SteamRT check failed " __FILE__ " line " LINE_STR(__LINE__) "\n"; \
    if (write(2, what, sizeof what - 1) < 0) _exit(1); \
    _exit(1 + ((__LINE__ - 1) % 255)); \
} } while (0)

/* Use the version available with both the Runtime and provider libc. */
extern void *open_lib(const char *, int);
extern void *symbol(void *, const char *);
extern int close_lib(void *);
__asm__(".symver open_lib,dlopen@GLIBC_2.2.5");
__asm__(".symver symbol,dlsym@GLIBC_2.2.5");
__asm__(".symver close_lib,dlclose@GLIBC_2.2.5");

static void shared_library(void)
{
    void *lib = open_lib("/home/steam/.local/share/Steam/steamrt64/steam-test.so", RTLD_NOW);
    CHECK(lib);
    void *alias = open_lib("/home/steam/.steam/root/steamrt64/steam-test.so", RTLD_NOW);
    CHECK(alias && alias == lib);
    int (*test)(size_t, size_t) = symbol(lib, "usherb_dso_check");
    CHECK(test && test(25U << 20, (2U << 20) - 1) == 42);
    /* A second descriptor maps the same library. Keep the explicit
       alias live so a separate mapping by the child can reuse its pages. */
    int fd = open("/home/steam/.steam/root/steamrt64/steam-test.so", O_RDONLY);
    size_t bytes = 25U << 20;
    CHECK(fd >= 0);
    unsigned char *view = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(view != MAP_FAILED && view[0] == 127);
    /* Run actual PIC after fork while retaining the read-only segment,
       with a different value in the child's private BSS. */
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        unsigned char *copy = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE, fd, 0);
        CHECK(copy != MAP_FAILED && !memcmp(copy, view, bytes));
        CHECK(!mprotect(copy, 4096, PROT_READ | PROT_WRITE));
        copy[0] = 77;
        CHECK(view[0] == 127 && copy[0] == 77 && !munmap(copy, bytes));
        CHECK(test(25U << 20, (2U << 20) - 1) == 0 && test(25U << 20, 1) == 42);
        CHECK(!close_lib(lib) && !close_lib(alias));
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(view[0] == 127 && !munmap(view, bytes) && !close(fd));
    char child[64];
    int n = snprintf(child, sizeof child, "SteamRT DSO child %d\n", pid);
    CHECK(n > 0 && n < (int)sizeof child && write(1, child, n) == n);
    CHECK(!close_lib(lib));
    CHECK(test(25U << 20, (2U << 20) - 1) == 0 && test(25U << 20, 1) == 42);
    CHECK(!close_lib(alias));
    static const char ok[] = "SteamRT 25 MiB dlopen, alias and private BSS OK\n";
    CHECK(write(1, ok, sizeof ok - 1) > 0);
}

static void verify_peer(Display *d)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = "/tmp/.X11-unix/X0"};
    struct ucred xl, fs;
    socklen_t len = sizeof xl;
    const char *name = DisplayString(d);
    CHECK(name && name[0] == ':' && name[1] >= '0' && name[1] <= '9' &&
          (!name[2] || !strcmp(name + 2, ".0")));
    a.sun_path[strlen(a.sun_path) - 1] = name[1];
    CHECK(!getsockopt(ConnectionNumber(d), SOL_SOCKET, SO_PEERCRED, &xl, &len) &&
          len == sizeof xl && xl.uid == 1000 && xl.pid > 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0 && !connect(fd, (struct sockaddr *)&a, sizeof a));
    CHECK(!getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &fs, &len) && len == sizeof fs &&
          fs.uid == xl.uid && fs.pid == xl.pid && !close(fd));
}

static int write_test(const char *path)
{
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0) return 0;
    CHECK(write(fd, "1", 1) == 1 && !close(fd) && !unlink(path));
    return 1;
}

static void mounts(void)
{
    struct statfs ro, rw;
    int tool = open("/usr/bin/dirname", O_RDONLY | O_CLOEXEC);
    CHECK(tool >= 0 && !syscall(SYS_fstatfs, tool, &ro) && (ro.f_flags & 1));
    CHECK(!close(tool));
    CHECK(!syscall(SYS_statfs, "/run/user/1000", &rw) && !(rw.f_flags & 1));
    char buf[32768];
    int fd = open("/proc/self/mountinfo", O_RDONLY);
    if (fd < 0) return;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    CHECK(!close(fd));
    if (n <= 0) return;
    buf[n] = 0;
    for (char *line = buf, *end; (end = strchr(line, '\n')); line = end + 1) {
        *end = 0;
        char *col = line;
        for (int i = 0; i < 4 && col; ++i) {
            col = strchr(col, ' ');
            if (col) ++col;
        }
        if (!col) continue;
        char *opts = strchr(col, ' ');
        if (!opts) continue;
        *opts++ = 0;
        static const char *const paths[] = {"/usr", "/bin", "/home", "/home/steam",
            "/tmp", "/home/steam/.local", "/home/steam/.local/share",
            "/home/steam/.local/share/Steam", "/run/user/1000"};
        for (unsigned j = 0; j < sizeof paths / sizeof *paths; ++j) {
            if (strcmp(col, paths[j])) continue;
            const char *label = !strncmp(opts, "ro", 2) ? " ro\n" : " rw\n";
            CHECK(write(1, "SteamRT mount ", 14) == 14 &&
                  write(1, paths[j], strlen(paths[j])) > 0 && write(1, label, 4) == 4);
        }
    }
}

static void helpers(void)
{
    pid_t pid;
    char *args[] = {"sh", "-c", "exit 37", NULL};
    char *env[] = {"PATH=/usr/bin:/bin", NULL};
    int status = -1;
    CHECK(!posix_spawn(&pid, "/bin/sh", NULL, NULL, args, env));
    CHECK(waitpid(pid, &status, 0) == pid && status == (37 << 8));
    char *bash[] = {"bash", "--noprofile", "--norc", "-c",
                    "test \"$(/usr/bin/dirname /usr/bin/env)\" = /usr/bin", NULL};
    CHECK(!posix_spawn(&pid, "/bin/bash", NULL, NULL, bash, env));
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    const char *path = "/usr/bin/steam-runtime-launch-client";
    if (!access(path, F_OK)) {
        char *launch[] = {"steam-runtime-launch-client", "--help", NULL};
        CHECK(!posix_spawn(&pid, path, NULL, NULL, launch, env));
        CHECK(waitpid(pid, &status, 0) == pid && !status);
        static const char launched[] = "SteamRT launch-client OK\n";
        CHECK(write(1, launched, sizeof launched - 1) > 0);
    }
    static const char ok[] = "SteamRT sh, bash and dirname OK\n";
    CHECK(write(1, ok, sizeof ok - 1) > 0);
}

/* Exercise the runtime's own libdbus, using only the public ABI. Verify
 * the daemon sees this specific connection, not just a well-known name. */
static void bus_client(void)
{
    DBusConnection *bus = dbus_bus_get_private(DBUS_BUS_SESSION, NULL);
    CHECK(bus);
    dbus_connection_set_exit_on_disconnect(bus, FALSE);
    const char *self = dbus_bus_get_unique_name(bus);
    CHECK(self && self[0] == ':');
    for (int ping = 0; ping < 2; ++ping) {
        DBusMessage *call = dbus_message_new_method_call(
            DBUS_SERVICE_DBUS, DBUS_PATH_DBUS,
            ping ? DBUS_INTERFACE_PEER : DBUS_INTERFACE_DBUS, ping ? "Ping" : "ListNames");
        CHECK(call);
        DBusMessage *reply = dbus_connection_send_with_reply_and_block(bus, call, 5000, NULL);
        dbus_message_unref(call);
        CHECK(reply && dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN);
        CHECK(dbus_message_has_signature(reply, ping ? "" : "as"));
        if (!ping) {
            char **names = NULL;
            int count = 0, found = 0, daemon = 0;
            CHECK(dbus_message_get_args(reply, NULL, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING,
                                        &names, &count, DBUS_TYPE_INVALID));
            for (int i = 0; i < count; ++i) {
                if (!strcmp(names[i], self)) found = 1;
                if (!strcmp(names[i], DBUS_SERVICE_DBUS)) daemon = 1;
            }
            dbus_free_string_array(names);
            CHECK(found && daemon);
        }
        dbus_message_unref(reply);
    }
    dbus_connection_close(bus);
    dbus_connection_unref(bus);
    static const char ok[] = "SteamRT libdbus unique name and Peer.Ping OK\n";
    CHECK(write(1, ok, sizeof ok - 1) == (ssize_t)sizeof ok - 1);
}

/* This child already lives in Valve's mount namespace. Verify session
 * bus discovery and EXTERNAL authentication from that side of Bubblewrap.
 * Never print the abstract address, GUID, environment or reply. */
static int bus_method(int ping)
{
    const char *address = getenv("DBUS_SESSION_BUS_ADDRESS");
    static const char prefix[] = "unix:abstract=usherb-";
    CHECK(address && !strncmp(address, prefix, sizeof prefix - 1));
    char *args[] = { "/run/host/usr/bin/dbus-send", "--session", "--print-reply",
        "--reply-timeout=5000", "--dest=org.freedesktop.DBus", "/org/freedesktop/DBus",
        ping ? "org.freedesktop.DBus.Peer.Ping" : "org.freedesktop.DBus.ListNames", NULL };
    int p[2];
    CHECK(!pipe2(p, O_CLOEXEC));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(p[0]);
        /* Only the provider's CLI needs the matching private ABI.
         * Do not change the library search path for games or Steam. */
        if (setenv("LD_LIBRARY_PATH", "/run/host/usr/lib/usherb-runtime/dbus", 1) ||
            dup2(p[1], 1) < 0 || dup2(p[1], 2) < 0) _exit(125);
        close(p[1]);
        execv(args[0], args);
        _exit(126);
    }
    close(p[1]);
    char reply[4096] = {0}, more[256];
    size_t used = 0;
    for (;;) {
        ssize_t n = read(p[0], more, sizeof more);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n >= 0);
        if (!n) break;
        size_t size = (size_t)n;
        if (size >= sizeof reply - used) size = sizeof reply - used - 1;
        memcpy(reply + used, more, size);
        used += size;
    }
    close(p[0]);
    pid_t done;
    int status = -1;
    do done = waitpid(pid, &status, 0); while (done < 0 && errno == EINTR);
    CHECK(done == pid);
    int ok = !status && strstr(reply, "method return") &&
             (ping || (strstr(reply, "\"org.freedesktop.DBus\"") && strstr(reply, "\":1.")));
    const char *method = ping ? "Peer.Ping" : "ListNames";
    char line[160];
    int n = snprintf(line, sizeof line, "SteamRT private D-Bus %s %s\n", method, ok ? "OK" : "failed");
    CHECK(n > 0 && (size_t)n < sizeof line && write(1, line, n) == n);
    if (!ok) {
        static const char *reasons[] = {
            "Failed to open connection", "Failed to register", "Failed to connect", "No such file",
            "No such device", "Invalid argument", "Unable to autolaunch", "No reply", "Disconnected",
            "Permission denied", "Connection refused", "Connection reset", "Not supported", "NoReply",
            "Connection timed out", "Did not receive a reply", "Cannot allocate memory", "Not connected",
            "org.freedesktop.DBus.Error.AccessDenied", "UnknownMethod", "UnknownObject", "UnknownInterface",
            "authentication", "credentials", "machine-id", "Failed to read", "Could not parse",
            "Failed to parse", "Too many open files", "error while loading shared libraries",
            "undefined symbol", "LIBDBUS_PRIVATE_", "not found", "Usage:", "method return"
        };
        n = snprintf(line, sizeof line, "SteamRT D-Bus wait %d response length %zu\n", status, used);
        CHECK(n > 0 && (size_t)n < sizeof line && write(1, line, n) == n);
        for (unsigned i = 0; i < sizeof reasons / sizeof reasons[0]; ++i) {
            if (!strstr(reply, reasons[i])) continue;
            n = snprintf(line, sizeof line, "SteamRT D-Bus category %s\n", reasons[i]);
            CHECK(n > 0 && (size_t)n < sizeof line && write(1, line, n) == n);
        }
    }
    return ok;
}

/* Xlib caches locale and input methods the first time they are used.
 * Compare clean starts before and after each piece of initialization,
 * without touching the actual Steam client's focus or sending input. */
static void input_methods(void)
{
    static const char *names[] = { "C", "en_US.UTF-8", "C.UTF-8" };
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            int lang = setlocale(LC_ALL, names[i]) != NULL;
            int supported = XSupportsLocale() != 0;
            Display *d = XOpenDisplay(NULL);
            CHECK(d);
            XIM method = XOpenIM(d, NULL, NULL, NULL);
            int raw = method != NULL;
            if (method) XCloseIM(method);
            int local = XSetLocaleModifiers("@im=local") != NULL;
            method = XOpenIM(d, NULL, NULL, NULL);
            int configured = method != NULL;
            if (method) XCloseIM(method);
            XCloseDisplay(d);
            char line[128];
            int n = snprintf(line, sizeof line, "SteamRT XIM %s locale %d support %d raw %d modifiers %d open %d\n",
                             names[i], lang, supported, raw, local, configured);
            CHECK(n > 0 && (size_t)n < sizeof line && write(1, line, n) == n);
            CHECK(lang && supported && raw && local && configured);
            _exit(0);
        }
        int status = -1;
        pid_t done;
        do done = waitpid(child, &status, 0); while (done < 0 && errno == EINTR);
        CHECK(done == child && !status);
    }
    static const char *paths[] = { "compose.dir", "locale.dir", "locale.alias", "C/XLC_LOCALE",
        "iso8859-1/Compose", "en_US.UTF-8/XLC_LOCALE", "en_US.UTF-8/Compose" };
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; ++i) {
        char file[128], line[160];
        int n = snprintf(file, sizeof file, "/run/host/usr/share/X11/locale/%s", paths[i]);
        CHECK(n > 0 && (size_t)n < sizeof file);
        n = snprintf(line, sizeof line, "SteamRT XIM %s runtime %d provider %d\n", paths[i],
                     !access(file + strlen("/run/host"), R_OK), !access(file, R_OK));
        CHECK(n > 0 && (size_t)n < sizeof line && write(1, line, n) == n);
    }
}

/* Query the same render path the game sees after pivot_root. No primitive,
 * display open or extra bind mount. This can only establish accessibility. */
static void render_path(void)
{
    int fd = open(USHERB_3D_DEVICE, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        int why = errno;
        CHECK(why == ENODEV || why == ENXIO || why == ENOENT || why == EACCES ||
              why == EPERM || why == EROFS);
        const char *msg = why == ENODEV ? "SteamRT render node unavailable or inactive\n" :
                                          "SteamRT render node absent or restricted\n";
        CHECK(write(1, msg, strlen(msg)) > 0);
        return;
    }
    struct stat st;
    CHECK(!syscall(SYS_fstat, fd, &st) && S_ISCHR(st.st_mode) &&
          st.st_rdev == ((240u << 8) | 1));
    CHECK(open(USHERB_3D_DEVICE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW) == -1 && errno == EACCES);
    CHECK(syscall(SYS_ioctl, fd, 0x4600u, NULL) == -1 && errno == ENOTTY); /* FBIOGET_VSCREENINFO */
    CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED);
    struct fb3d_texture q = {0};
    long rc = syscall(SYS_ioctl, fd, USHERB_FB_3D_TEX, &q);
    CHECK(!q.view.frame.fence);
    CHECK((!rc && q.diagnostics.reason == FB3D_ELIGIBLE) ||
          (rc == -1 && errno == EOPNOTSUPP && q.diagnostics.reason > FB3D_ELIGIBLE));
    CHECK(!close(fd));
    const char *msg = rc ? "SteamRT render node visible, texture unsupported\n" :
                           "SteamRT render node visible, texture query eligible, no draw\n";
    CHECK(write(1, msg, strlen(msg)) > 0);
}

/* Test the actual ICD selection produced by pressure-vessel. Inherit
 * its library and manifest paths without forcing a provider driver. */
static void graphics(void)
{
    static const struct { char *program, *option, *label; } checks[] = {
        {"/run/host/usr/bin/vkcheck", "--x11", "Vulkan 64-bit"},
        {"/run/host/usr/bin/vkcheck32", "--x11", "Vulkan 32-bit"},
        {"/run/host/usr/bin/shift-lane", "--verify", "Shift Lane"},
    };
    int complete = 1;
    for (unsigned i = 0; i < sizeof checks / sizeof checks[0]; ++i) {
        char *args[] = { checks[i].program, checks[i].option, NULL };
        pid_t pid;
        int status = -1;
        int error = posix_spawn(&pid, args[0], NULL, NULL, args, environ);
        if (!error) {
            pid_t done;
            do done = waitpid(pid, &status, 0); while (done < 0 && errno == EINTR);
            if (done != pid) error = errno;
        }
        char report[100];
        int n = snprintf(report, sizeof report, "SteamRT %s spawn %d wait %d\n",
                         checks[i].label, error, status);
        CHECK(n > 0 && (size_t)n < sizeof report && write(1, report, n) == n);
        if (error || status) complete = 0;
    }
    CHECK(complete);
}

#include "browser_sandbox.inc"
#include "browser_profile.inc"
#include "browser_channels.inc"
#include "socket_owners.inc"

__attribute__((noreturn, force_align_arg_pointer)) void _start(void)
{
    CHECK(getuid() == 1000 && geteuid() == 1000);
    /* Pressure Vessel can select the graphics provider's libc and ld.so.
       Verify the pivot and mounted runtime rather than assuming a libc. */
    const char *ver = gnu_get_libc_version();
    CHECK(ver && strlen(ver) == 4 && ver[0] == '2' && ver[1] == '.' &&
          ver[2] >= '0' && ver[2] <= '9' && ver[3] >= '0' && ver[3] <= '9');
    CHECK(write(1, "SteamRT glibc ", 14) == 14 && write(1, ver, 4) == 4 &&
          write(1, "\n", 1) == 1);
    CHECK(strcmp(ver, "2.31") >= 0);
    CHECK(!access("/run/host/usr/bin/steam-window", R_OK));
    char exe[512] = {0};
    CHECK(readlink("/proc/self/exe", exe, sizeof exe - 1) > 0);
    CHECK(!strcmp(exe, "/run/host/usr/bin/steam-window"));
    CHECK(!access("/proc/self/exe", R_OK));
    CHECK(!access("/usr/lib/pressure-vessel/from-host/libexec/steam-runtime-tools-0/pv-adverb", R_OK));
    mounts();
    const char *run = getenv("XDG_RUNTIME_DIR");
    const char *kind = !run ? "unset" : !strcmp(run, "/tmp") ? "tmp" :
                       !strcmp(run, "/run/user/1000") ? "uid-1000" :
                       !strcmp(run, "/run/user/0") ? "uid-0" : "other";
    const char *result = !run ? "SteamRT runtime directory unset\n" :
                         *run != '/' ? "SteamRT runtime directory is relative\n" :
                         access(run, W_OK) ? "SteamRT runtime directory not writable\n" :
                         "SteamRT runtime directory writable\n";
    unsigned code = run && *run == '/' && access(run, W_OK) ? errno : 0;
    char digits[] = { '0' + code / 100 % 10, '0' + code / 10 % 10, '0' + code % 10, '\n' };
    CHECK(write(1, result, strlen(result)) > 0);
    CHECK(write(1, "SteamRT runtime type ", 21) > 0 &&
          write(1, kind, strlen(kind)) > 0 && write(1, " errno ", 7) > 0 &&
          write(1, digits, sizeof digits) == (long)sizeof digits);
    CHECK(write_test("/tmp/steam-window-write"));
    input_methods();
    CHECK(setlocale(LC_CTYPE, "") && XSupportsLocale() && XSetLocaleModifiers(""));
    Display *d = XOpenDisplay(NULL);
    CHECK(d);
    verify_peer(d);
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 20, 20, 140, 96, 0, 0, 0);
    CHECK(w);
    XMapWindow(d, w);
    GC gc = XCreateGC(d, w, 0, NULL);
    CHECK(gc);
    XSetForeground(d, gc, 0x2479ae);
    XFillRectangle(d, w, gc, 12, 12, 64, 32);
    XSync(d, False);
    XImage *image = XGetImage(d, w, 0, 0, 140, 96, AllPlanes, ZPixmap);
    CHECK(image && XGetPixel(image, 16, 16) == 0x2479ae && !XGetPixel(image, 2, 2));
    XDestroyImage(image);
    XFreeGC(d, gc);
    XIM method = XOpenIM(d, NULL, NULL, NULL);
    CHECK(method);
    XIC ic = XCreateIC(method, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, w, XNFocusWindow, w, NULL);
    CHECK(ic);
    XDestroyIC(ic);
    XCloseIM(method);
    static const char im[] = "SteamRT X11 input context OK\n";
    CHECK(write(1, im, sizeof im - 1) == (long)sizeof im - 1);
    XDestroyWindow(d, w);
    XCloseDisplay(d);
    static const char message[] = "SteamRT 3c X11 draw and readback OK\n";
    CHECK(write(1, message, sizeof message - 1) == (long)sizeof message - 1);
    int created = write_test("/home/steam/.local/share/Steam/logs/.window-probe");
    const char *home = created ?
                       "SteamRT logs direct write OK\n" : "SteamRT logs direct write failed\n";
    CHECK(write(1, home, strlen(home)) > 0);
    helpers();
    CHECK(created);
    CHECK(!access("/home/steam/.steam/root/logs", R_OK));
    CHECK(!access("/home/steam/.steam/steam/logs", R_OK));
    static const char link[] = "SteamRT aliases readable\n";
    CHECK(write(1, link, sizeof link - 1) > 0);
    shared_library();
    browser_channels();
    test_socket_owners();
    probe_browser_sandbox();
    probe_browser_profile();
    struct stat runtime;
    CHECK(run && !strcmp(run, "/run/user/1000"));
    CHECK(!syscall(SYS_newfstatat, AT_FDCWD, run, &runtime, 0));
    CHECK(S_ISDIR(runtime.st_mode) && runtime.st_uid == getuid() && (runtime.st_mode & 0777) == 0700);
    CHECK(!access(run, W_OK) && write_test("/run/user/1000/.window-probe"));
    CHECK(access("/run/user/0", F_OK) == -1);
    static const char ok[] = "SteamRT private XDG runtime directory OK\n";
    CHECK(write(1, ok, sizeof ok - 1) > 0);
    render_path();
    graphics();
    bus_client();
    int listed = bus_method(0);
    int replied = bus_method(1);
    CHECK(listed && replied);
    _exit(0);
}
