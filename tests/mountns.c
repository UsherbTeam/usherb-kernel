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

static char sample[] = DESKTOP_HOME "/mnt-probe-XXXXXX";

static void private_tree(int proc, int syncfd)
{
    int stale = dir("/etc");
    CHECK(!unshare(CLONE_NEWUSER | CLONE_NEWNS));
    write_all("/proc/self/uid_map", "0 1000 1\n", 0);
    write_all("/proc/self/setgroups", "deny\n", 0);
    write_all("/proc/self/gid_map", "0 1000 1\n", 0);
    CHECK(!getuid() && !getgid());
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
    char source[256];
    snprintf(source, sizeof source, "/oldroot%s", sample);
    CHECK(!mkdir("/newroot/runtime", 0755));
    CHECK(!mount(source, "/newroot/runtime", NULL, BIND_FLAGS, NULL));
    CHECK(!mount("none", "/newroot/runtime", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL));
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
    starts_with("/usr" ELF_FILE, "\177ELF");
    char ch;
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

int main(void)
{
    CHECK(getuid() == DESKTOP_UID);
    CHECK(mount("tmpfs", "/tmp", "tmpfs", RESTRICTED, NULL) == -1 && errno == EPERM);
    int proc = dir("/proc"), pair[2];
    struct stat before;
    CHECK(!stat("/tmp", &before));
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    CHECK(mkdtemp(sample));
    char payload[256], link[256], outside[256], moved[256];
    snprintf(payload, sizeof payload, "%s/data", sample);
    snprintf(link, sizeof link, "%s/link", sample);
    snprintf(outside, sizeof outside, "%s/outside", sample);
    snprintf(moved, sizeof moved, "%s-moved", sample);
    write_all(payload, "runtime", O_CREAT | O_EXCL);
    CHECK(!symlink("data", link));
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
    CHECK(write(pair[0], "x", 1) == 1);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    initial_tree(proc, &before);
    starts_with(payload, "runtime");
    base = dir(sample);
    CHECK(!unlinkat(base, "elf", 0) && !unlinkat(base, "hidden", 0) && !close(base));
    CHECK(!unlink(outside) && !unlink(link) && !unlink(payload));
    CHECK(!rename(sample, moved) && !rmdir(moved));
    close(pair[0]);
    close(proc);
    puts("guest mountns OK");
    return 0;
}
