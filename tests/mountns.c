/* SPDX-License-Identifier: GPL-2.0-only */
/* Native guest test. Run as desktopuser /usr/bin/mountns. The two
 * pivot_root sequences follow bubblewrap v0.9.0 bubblewrap.c and
 * bind-mount.c. The parent creates and removes its own Home fixture. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "mountns line %d failed (%s), errno %d\n", __LINE__, #x, errno); \
    _exit(1); } } while (0)
#define ELF_FILE "/bin/userns64"
#define BIND_FLAGS (MS_SILENT | MS_BIND | MS_REC)
#define RESTRICTED (MS_NOSUID | MS_NODEV)

static int dir(const char *path)
{
    int fd = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0);
    return fd;
}

static void write_all(const char *path, const char *s, int flags)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC | flags, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, s, strlen(s)) == (ssize_t)strlen(s));
    CHECK(!close(fd));
}

static void starts_with(const char *path, const char *s)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    char data[32];
    CHECK(fd >= 0 && strlen(s) <= sizeof data);
    CHECK(read(fd, data, strlen(s)) == (ssize_t)strlen(s) && !memcmp(data, s, strlen(s)));
    CHECK(!close(fd));
}

static const char *mountinfo(int proc)
{
    int fd = openat(proc, "self/mountinfo", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    static char buf[16384];
    size_t used = 0;
    for (;;) {
        CHECK(used < sizeof buf - 1);
        ssize_t n = read(fd, buf + used, sizeof buf - 1 - used);
        CHECK(n >= 0);
        if (!n) break;
        used += n;
    }
    buf[used] = 0;
    CHECK(!close(fd));
    return buf;
}

/* The fourth mountinfo field may be "/newroot" for a bind-mounted
   subdirectory. Visibility is described by the fifth field. */
static int mounted(const char *records, const char *target, int readonly)
{
    while (*records) {
        const char *end = strchr(records, '\n');
        CHECK(end);
        const char *p = records;
        for (int i = 0; i < 4; ++i) {
            const char *next = memchr(p, ' ', end - p);
            CHECK(next);
            p = next + 1;
        }
        size_t n = strlen(target);
        if ((size_t)(end - p) > n && p[n] == ' ' && !memcmp(p, target, n))
            return !readonly || !strncmp(p + n + 1, "ro", 2);
        records = end + 1;
    }
    return 0;
}

static void readonly_usr(int proc, const char *procdir, const char *src, const char *dest)
{
    CHECK(!mkdir(dest, 0755));
    CHECK(!mount(src, dest, NULL, BIND_FLAGS, NULL));
    int fd = dir(dest);
    char path[128], actual[128];
    snprintf(path, sizeof path, "%s/self/fd/%d", procdir, fd);
    CHECK(readlink(path, actual, sizeof actual) == (ssize_t)strlen(dest));
    CHECK(!memcmp(actual, dest, strlen(dest)));
    CHECK(!close(fd));
    CHECK(mounted(mountinfo(proc), dest, 0));
    CHECK(!mount("none", dest, NULL,
                 MS_SILENT | MS_REMOUNT | MS_BIND | MS_RDONLY | RESTRICTED, NULL));
    CHECK(mounted(mountinfo(proc), dest, 1));
}

static char scratch[] = DESKTOP_HOME "/mnt-write-XXXXXX";
static char state[256];

static char sample[] = DESKTOP_HOME "/mnt-probe-XXXXXX";

static void private_tree(int proc, int syncfd)
{
    int stale = dir("/etc");
    int inherited = open(state, O_WRONLY);
    CHECK(inherited >= 0);
    CHECK(!unshare(CLONE_NEWUSER | CLONE_NEWNS));
    write_all("/proc/self/uid_map", "0 1000 1\n", 0);
    write_all("/proc/self/setgroups", "deny\n", 0);
    write_all("/proc/self/gid_map", "0 1000 1\n", 0);
    CHECK(!getuid() && !getgid());
    CHECK(write(inherited, "X", 1) == -1);
    CHECK(open(state, O_WRONLY | O_TRUNC) == -1);
    CHECK(open("/etc/shadow", O_RDONLY) == -1);
    CHECK(!mount(NULL, "/", NULL, MS_SILENT | MS_SLAVE | MS_REC, NULL));
    CHECK(!mount("tmpfs", "/tmp", "tmpfs", RESTRICTED, NULL));
    CHECK(strstr(mountinfo(proc), " - tmpfs "));
    CHECK(!mkdir("/tmp/files", 0700));
    write_all("/tmp/files/private", "isolated", O_CREAT | O_EXCL);
    starts_with("/tmp/files/private", "isolated");
    CHECK(!symlink("private", "/tmp/files/link"));
    starts_with("/tmp/files/link", "isolated");
    CHECK(!symlink("loop", "/tmp/files/loop"));
    CHECK(open("/tmp/files/loop", O_RDONLY) == -1 && errno == ELOOP);
    CHECK(!mkdir("/tmp/alias", 0700));
    int alias = dir("/tmp/alias");
    char fdpath[64];
    snprintf(fdpath, sizeof fdpath, "/proc/self/fd/%d", alias);
    CHECK(!mount("/tmp/files", fdpath, NULL, BIND_FLAGS, NULL));
    CHECK(!close(alias));
    alias = dir("/tmp/alias");
    unsigned long long attr[] = {MS_RDONLY | RESTRICTED, 0, 0, 0};
    CHECK(!syscall(SYS_mount_setattr, alias, "", AT_EMPTY_PATH | 0x8000, attr, sizeof attr));
    CHECK(open("/tmp/alias/private", O_WRONLY | O_TRUNC) == -1 && errno == EROFS);
    starts_with("/tmp/alias/link", "isolated");
    CHECK(!close(alias));
    CHECK(!umount2("/tmp/alias", MNT_DETACH));
    starts_with("/tmp/files/private", "isolated");
    readonly_usr(proc, "/proc", "/usr", "/tmp/bin");
    starts_with("/tmp/bin" ELF_FILE, "\177ELF");
    CHECK(open("/tmp/bin" ELF_FILE, O_WRONLY) == -1);
    CHECK(mkdir("/tmp/bin/forbidden", 0700) == -1);

    CHECK(!chdir("/tmp"));
    CHECK(!mkdir("newroot", 0755));
    CHECK(!mount("newroot", "newroot", NULL, MS_MGC_VAL | BIND_FLAGS, NULL));
    CHECK(!mkdir("oldroot", 0755));
    CHECK(!syscall(SYS_pivot_root, "/tmp", "oldroot"));
    CHECK(!chdir("/"));
    starts_with("/oldroot/etc/passwd", "root:");
    CHECK(open("/oldroot/etc/shadow", O_RDONLY) == -1);
    readonly_usr(proc, "/oldroot/proc", "/oldroot/usr", "/newroot/usr");
    /* SteamRT's shared-home setup first binds /home and then its child.
       Repeating mkdirat on a visible target must not grant write rights. */
    CHECK(!mkdir("/newroot/homes", 0755));
    CHECK(!mount("/oldroot/home", "/newroot/homes", NULL, BIND_FLAGS, NULL));
    int rootfd = dir("/newroot");
    CHECK(mkdirat(rootfd, "homes", 0755) == -1 && errno == EEXIST);
    int homes = openat(rootfd, "homes", O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(homes >= 0);
    CHECK(mkdirat(homes, "guest", 0755) == -1 && errno == EEXIST);
    CHECK(mkdirat(homes, "unrelated-user", 0700) == -1 && errno == EACCES);
    CHECK(!close(homes) && !close(rootfd));
    CHECK(!mount("/oldroot" DESKTOP_HOME, "/newroot/homes/guest", NULL, BIND_FLAGS, NULL));
    CHECK(mkdir("/newroot/homes/guest/before-detach", 0700) == -1 && errno == EACCES);
    CHECK(!umount2("/newroot/homes/guest", MNT_DETACH));
    CHECK(!umount2("/newroot/homes", MNT_DETACH));
    char source[256];
    snprintf(source, sizeof source, "/oldroot%s", sample);
    CHECK(!mkdir("/newroot/runtime", 0755));
    CHECK(!mount(source, "/newroot/runtime", NULL, BIND_FLAGS, NULL));
    CHECK(!mount("none", "/newroot/runtime", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL));
    snprintf(source, sizeof source, "/oldroot%s", scratch);
    CHECK(!mkdir("/newroot/state", 0700));
    CHECK(!mount(source, "/newroot/state", NULL, BIND_FLAGS, NULL));
    CHECK(!mkdir("/newroot/detach", 0700));
    CHECK(!mount(source, "/newroot/detach", NULL, BIND_FLAGS, NULL));
    CHECK(!mkdir("/newroot/freeze", 0700));
    CHECK(!mount(source, "/newroot/freeze", NULL, BIND_FLAGS, NULL));
    CHECK(!mkdir("/newroot/proc", 0755));
    CHECK(!mount("/oldroot/proc", "/newroot/proc", NULL, BIND_FLAGS, NULL));
    CHECK(!mount("oldroot", "oldroot", NULL, MS_SILENT | MS_PRIVATE | MS_REC, NULL));
    CHECK(!umount2("oldroot", MNT_DETACH));
    CHECK(open("/oldroot/etc/passwd", O_RDONLY) == -1);

    int old = open("/", O_DIRECTORY | O_RDONLY);
    CHECK(old >= 0 && !chdir("/newroot"));
    CHECK(!syscall(SYS_pivot_root, ".", "."));
    CHECK(!fchdir(old));
    CHECK(!umount2(".", MNT_DETACH));
    CHECK(!chdir("/"));
    CHECK(openat(old, "files/private", O_RDONLY) == -1);
    CHECK(openat(stale, "passwd", O_RDONLY) == -1);
    snprintf(fdpath, sizeof fdpath, "/proc/%d/fd/%d/passwd", getpid(), stale);
    CHECK(open(fdpath, O_RDONLY) == -1);
    snprintf(fdpath, sizeof fdpath, "/proc/%d/fd/%d/files/private", getpid(), old);
    CHECK(open(fdpath, O_RDONLY) == -1);
    CHECK(!close(stale) && !close(old) && !close(proc));

    starts_with("/usr" ELF_FILE, "\177ELF");
    CHECK(open("/etc/passwd", O_RDONLY) == -1);
    CHECK(open("/../etc/passwd", O_RDONLY) == -1);
    CHECK(open("/proc/self/root/etc/passwd", O_RDONLY) == -1);
    CHECK(open("/oldroot/etc/passwd", O_RDONLY) == -1);
    CHECK(open("/files/private", O_RDONLY) == -1);
    starts_with("/runtime/link", "runtime");
    starts_with("/runtime/elf", "\177ELF");
    CHECK(open("/runtime/hidden", O_RDONLY) == -1);
    CHECK(open("/sys/devices/system/cpu/online", O_RDONLY) == -1);
    CHECK(open("/runtime/outside", O_RDONLY) == -1);
    CHECK(open("/runtime/link", O_WRONLY | O_TRUNC) == -1 && errno == EROFS);
    CHECK(open(DESKTOP_HOME, O_DIRECTORY | O_RDONLY) == -1);
    CHECK(write(inherited, "X", 1) == -1 && !close(inherited));
    int handle = open("/detach/data", O_WRONLY);
    CHECK(handle >= 0 && !umount2("/detach", MNT_DETACH));
    CHECK(write(handle, "X", 1) == -1 && !close(handle));
    handle = open("/freeze/data", O_WRONLY);
    CHECK(handle >= 0 && !mount("none", "/freeze", NULL,
                                MS_REMOUNT | MS_BIND | MS_RDONLY, NULL));
    CHECK(write(handle, "X", 1) == -1 && ftruncate(handle, 0) == -1 && !close(handle));
    CHECK(open("/freeze/data", O_WRONLY | O_TRUNC) == -1);
    CHECK(open("/state/../runtime/data", O_WRONLY | O_TRUNC) == -1);
    CHECK(open("/state/alias", O_WRONLY | O_TRUNC) == -1);
    CHECK(open("/state/escape", O_WRONLY | O_TRUNC) == -1);
    starts_with("/state/data", "before");
    proc = dir("/proc");
    const char *info = mountinfo(proc);
    CHECK(mounted(info, "/usr", 1));
    CHECK(!mounted(info, "/oldroot", 0) && !mounted(info, "/newroot", 0));
    CHECK(!close(proc));

    struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct caps[2] = {0};
    CHECK(!syscall(SYS_capset, &h, caps));
    CHECK(mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL) == -1 && errno == EPERM);
    CHECK(umount2("/usr", MNT_DETACH) == -1 && errno == EPERM);
    /* An explicit writable user bind remains useful after the sandbox
       drops CAP_SYS_ADMIN. Writes must reach the original directory. */
    CHECK(!mkdir("/state/sub", 0700));
    write_all("/state/sub/new", "ok", O_CREAT | O_EXCL);
    starts_with("/state/sub/new", "ok");
    CHECK(!unlink("/state/sub/new"));
    /* Home keeps the cwd busy even when it is reached by a bind alias.
       Closing the last fd must not drop a separate cwd reference. */
    int sub = dir("/state/sub");
    CHECK(!chdir("/state/sub"));
    CHECK(rmdir("/state/sub") == -1 && errno == EBUSY);
    CHECK(!chdir("/") && !close(sub) && !rmdir("/state/sub"));
    write_all("/state/data", "after", O_TRUNC);
    starts_with("/freeze/data", "after");
    starts_with("/usr" ELF_FILE, "\177ELF");
    CHECK(!mkdir("/state/held", 0700));
    int held = dir("/state/held");
    CHECK(!fchdir(held) && !close(held));
    char cwd[64], ch;
    CHECK(getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/state/held"));
    CHECK(write(syncfd, "r", 1) == 1 && read(syncfd, &ch, 1) == 1);
}

static void initial_tree(int proc, const struct stat *before)
{
    struct stat now;
    CHECK(!stat("/tmp", &now) && now.st_dev == before->st_dev && now.st_ino == before->st_ino);
    CHECK(!stat(DESKTOP_HOME, &now) && now.st_uid == DESKTOP_UID);
    CHECK(!mounted(mountinfo(proc), "/tmp/bin", 0));
    starts_with("/etc/passwd", "root:");
    starts_with("/usr" ELF_FILE, "\177ELF");
}

/* A real pathname listener, never an abstract fallback. The client
   sees exactly the one socket bind under an otherwise private /tmp. */
#define ORIGINAL "/tmp/usherb-listener"
#define INSIDE "/tmp/.X11-unix/X42"
#define NEIGHBOUR "/tmp/usherb-neighbour"

static void socket_client(void)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = INSIDE};
    struct stat st;
    CHECK(!stat(INSIDE, &st) && S_ISSOCK(st.st_mode));
    CHECK(stat(NEIGHBOUR, &st) < 0 && errno == ENOENT);
    CHECK(stat(ORIGINAL, &st) < 0 && errno == ENOENT);
    CHECK(unlink(INSIDE) < 0);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0 && !connect(fd, (struct sockaddr *)&addr, sizeof addr));
    CHECK(write(fd, "X", 1) == 1 && !close(fd));
}

/* Run both the Ubuntu and Steam Runtime copies of bwrap. The O_PATH
   descriptors must never act like a reference to the listening endpoint. */
static void bind_socket(char *helper)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = ORIGINAL};
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(listener >= 0 && !bind(listener, (struct sockaddr *)&addr, sizeof addr));
    CHECK(!listen(listener, 2));
    write_all(NEIGHBOUR, "private", O_CREAT | O_EXCL);
    int fd = open(ORIGINAL, O_PATH | O_CLOEXEC);
    CHECK(fd >= 0);
    struct stat a, b;
    CHECK(!stat(ORIGINAL, &a) && S_ISSOCK(a.st_mode));
    CHECK(!fstat(fd, &b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino);
    CHECK(!fstatat(fd, "", &b, AT_EMPTY_PATH) && S_ISSOCK(b.st_mode));
    CHECK(fcntl(fd, F_GETFL) == O_PATH && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    char c;
    CHECK(read(fd, &c, 1) == -1 && errno == EBADF);
    CHECK(write(fd, "Y", 1) == -1 && errno == EBADF);
    CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == EBADF);
    CHECK(open(ORIGINAL, O_PATH | O_DIRECTORY) < 0 && errno == ENOTDIR);
    CHECK(open(ORIGINAL, O_RDONLY) == -1 && errno == EACCES);
    CHECK(unlink(ORIGINAL) < 0 && errno == EBUSY);
    int copy = dup(fd);
    CHECK(copy >= 0 && !close(fd) && !close(copy));

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        execl(helper, helper, "--ro-bind", "/usr", "/usr",
              "--ro-bind-try", "/bin", "/bin", "--ro-bind-try", "/lib", "/lib",
              "--ro-bind-try", "/lib64", "/lib64", "--bind", "/proc", "/proc",
              "--tmpfs", "/tmp", "--dir", "/tmp/.X11-unix",
              "--ro-bind", ORIGINAL, INSIDE,
              "--", "/usr/bin/mountns", "--socket-client", (char *)NULL);
        perror("bwrap pathname socket");
        _exit(127);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    int peer = accept(listener, NULL, NULL);
    CHECK(peer >= 0 && read(peer, &c, 1) == 1 && c == 'X');
    CHECK(!close(peer) && !close(listener));
    CHECK(!unlink(ORIGINAL) && !unlink(NEIGHBOUR));
    puts("guest private X11 socket bind OK");
}

/* Run the real Steam Runtime helper after the same per-process /tmp
   transition as the launcher. Ordinary desktopuser lacks this alias. */
static void steam_tmp(char *helper)
{
    CHECK(!syscall(USHERB_PRIVATE_TMP));
    struct stat logical, backing;
    CHECK(!stat("/tmp", &logical) && !stat(DESKTOP_TMP, &backing));
    CHECK(S_ISDIR(logical.st_mode) && logical.st_uid == DESKTOP_UID);
    CHECK(logical.st_dev == backing.st_dev && logical.st_ino == backing.st_ino);
    CHECK(!setenv("TMPDIR", "/tmp", 1));
    char file[] = DESKTOP_TMP "/steam-tmp-XXXXXX";
    int fd = mkstemp(file);
    CHECK(fd >= 0 && !close(fd));
    char visible[sizeof file + sizeof "/tmp/"];
    snprintf(visible, sizeof visible, "/tmp/%s", strrchr(file, '/') + 1);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        char *probe[] = {helper, "--ro-bind", "/usr", "/usr",
                         "--ro-bind-try", "/bin", "/bin",
                         "--ro-bind-try", "/lib", "/lib",
                         "--ro-bind-try", "/lib64", "/lib64",
                         "--bind", "/proc", "/proc", "--bind", "/tmp", "/tmp",
                         "--", "/usr/bin/test", "-f", visible, NULL};
        execv(probe[0], probe);
        perror("steam tmp exec");
        _exit(127);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(!unlink(file));
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    bind_socket(helper);
    puts("guest private Steam tmp OK");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--socket-client")) {
        socket_client();
        return 0;
    }
    CHECK(getuid() == DESKTOP_UID);
    if (argc == 3 && !strcmp(argv[1], "--steam-tmp")) {
        steam_tmp(argv[2]);
        return 0;
    }
    CHECK(argc == 1);
    CHECK(mount("tmpfs", "/tmp", "tmpfs", RESTRICTED, NULL) == -1 && errno == EPERM);
    int proc = dir("/proc"), pair[2];
    struct stat before;
    CHECK(!stat("/tmp", &before));
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    CHECK(mkdtemp(sample) && mkdtemp(scratch));
    snprintf(state, sizeof state, "%s/data", scratch);
    write_all(state, "before", O_CREAT | O_EXCL);
    char escape[256], alias[256];
    snprintf(alias, sizeof alias, "%s/alias", scratch);
    snprintf(escape, sizeof escape, "%s/escape", scratch);
    char payload[256], linkpath[256], outside[256], moved[256];
    snprintf(payload, sizeof payload, "%s/data", sample);
    snprintf(linkpath, sizeof linkpath, "%s/link", sample);
    snprintf(outside, sizeof outside, "%s/outside", sample);
    snprintf(moved, sizeof moved, "%s-moved", sample);
    write_all(payload, "runtime", O_CREAT | O_EXCL);
    CHECK(!symlink(payload, escape) && !link(payload, alias));
    CHECK(!symlink("data", linkpath));
    CHECK(!symlink("..", outside));
    int base = dir(sample);
    CHECK(!symlinkat("/usr" ELF_FILE, base, "elf"));
    CHECK(!symlinkat("/etc/passwd", base, "hidden"));
    CHECK(openat(base, "elf", O_RDONLY) == -1 && errno == EACCES);
    CHECK(openat(base, "hidden", O_RDONLY) == -1 && errno == EACCES);
    CHECK(!close(base));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(pair[0]);
        private_tree(proc, pair[1]);
        _exit(0);
    }
    close(pair[1]);
    char ch;
    CHECK(read(pair[0], &ch, 1) == 1 && ch == 'r');
    initial_tree(proc, &before);
    CHECK(rename(sample, moved) == -1 && errno == EBUSY);
    char held[256];
    snprintf(held, sizeof held, "%s/held", scratch);
    CHECK(rename(held, moved) == -1 && errno == EBUSY);
    CHECK(rmdir(held) == -1 && errno == EBUSY);
    CHECK(write(pair[0], "x", 1) == 1);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    initial_tree(proc, &before);
    starts_with(payload, "runtime");
    starts_with(state, "after");
    CHECK(!rmdir(held)); /* child exit releases the cwd */
    CHECK(!unlink(alias) && !unlink(escape) && !unlink(state) && !rmdir(scratch));
    base = dir(sample);
    CHECK(!unlinkat(base, "elf", 0) && !unlinkat(base, "hidden", 0) && !close(base));
    CHECK(!unlink(outside) && !unlink(linkpath) && !unlink(payload));
    CHECK(!rename(sample, moved) && !rmdir(moved));
    close(pair[0]);
    close(proc);
    puts("guest mountns OK");
    return 0;
}
