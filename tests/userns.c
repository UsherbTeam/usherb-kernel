/* SPDX-License-Identifier: GPL-2.0-only */
/* Run under desktopuser on the native guest, once per ABI. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <linux/nsfs.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "userns line %d failed (%s), errno %d\n", __LINE__, #x, errno); \
    _exit(1); } } while (0)
#define ADMIN (1u << CAP_SYS_ADMIN)
#define SELF "/proc/self/"
static struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3, 0 };

static void wait_ok(pid_t pid)
{
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

static int file(const char *path, int flags)
{
    int fd = open(path, flags | O_CLOEXEC);
    CHECK(fd >= 0);
    return fd;
}

static void put(const char *path, const char *s, int error)
{
    int fd = file(path, O_WRONLY);
    ssize_t n = write(fd, s, strlen(s));
    if (error) CHECK(n == -1 && errno == error);
    else CHECK(n == (ssize_t)strlen(s));
    close(fd);
}

static void expect(const char *path, const char *s)
{
    int fd = file(path, O_RDONLY);
    char buf[64] = {0};
    CHECK(read(fd, buf, sizeof buf - 1) == (ssize_t)strlen(s));
    CHECK(!strcmp(buf, s));
    close(fd);
}

static void identity(uid_t u, gid_t g, int admin)
{
    uid_t a, b, c;
    gid_t d, e, f;
    CHECK(getuid() == u && geteuid() == u && getgid() == g && getegid() == g);
    CHECK(!getresuid(&a, &b, &c) && a == u && b == u && c == u);
    CHECK(!getresgid(&d, &e, &f) && d == g && e == g && f == g);
    struct __user_cap_data_struct caps[2];
    CHECK(!syscall(SYS_capget, &header, caps));
    CHECK(!!(caps[0].effective & ADMIN) == admin);
    CHECK(!!(caps[0].permitted & ADMIN) == admin);
    struct stat st;
    CHECK(!stat(DESKTOP_HOME, &st) && st.st_uid == u && st.st_gid == g);
    CHECK(open("/dev/tty", O_RDWR) == -1 && open("/dev/fb0", O_RDWR) == -1);
    CHECK(open("/dev/input/event0", O_RDONLY) == -1);
    CHECK(open("/etc/passwd", O_WRONLY) == -1 && open("/etc/shadow", O_RDONLY) == -1);
    CHECK(open("/proc/1/status", O_RDONLY) == -1);
    CHECK(kill(1, 0) == -1 && errno == EPERM);
    CHECK(syscall(USHERB_ENTER_CONSOLE) < 0 && syscall(USHERB_ENTER_DESKTOP) < 0);
}

static ino_t namespace_id(const char *path)
{
    struct stat s;
    CHECK(!lstat(path, &s) && S_ISLNK(s.st_mode));
    CHECK(!stat(path, &s) && S_ISREG(s.st_mode) && s.st_ino);
    char expected[32], actual[32];
    int n = snprintf(expected, sizeof expected, "user:[%llu]", (unsigned long long)s.st_ino);
    CHECK(readlink(path, actual, sizeof actual) == n && !memcmp(actual, expected, n));
    return s.st_ino;
}

static void *sibling(void *arg)
{
    CHECK(unshare(CLONE_NEWUSER) == -1 && errno == EINVAL);
    CHECK(!prctl(PR_SET_DUMPABLE, 0, 0, 0, 0));
    return arg;
}

static void mapped_child(const char *path)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    pid_t pid = syscall(SYS_clone, CLONE_NEWUSER | SIGCHLD, 0, 0, 0, 0);
    CHECK(pid >= 0);
    if (!pid) {
        close(pair[0]);
        identity(65534, 65534, 1);
        CHECK(setuid(65534) == -1 && setuid(0) == -1);
        char ch;
        CHECK(!prctl(PR_SET_DUMPABLE, 0, 0, 0, 0));
        CHECK(namespace_id(SELF "ns/user") != 0xeffffffdU);
        CHECK(write(pair[1], "p", 1) == 1 && read(pair[1], &ch, 1) == 1);
        CHECK(!prctl(PR_SET_DUMPABLE, 1, 0, 0, 0));
        CHECK(write(pair[1], "r", 1) == 1 && read(pair[1], &ch, 1) == 1);
        identity(42, 43, 1);
        struct ucred peer;
        socklen_t len = sizeof peer;
        CHECK(!getsockopt(pair[1], SOL_SOCKET, SO_PEERCRED, &peer, &len));
        CHECK(peer.uid == 42 && peer.gid == 43 && peer.pid == getppid());
        CHECK(setuid(0) == -1);
        execl(path, path, "--nonroot", (char *)NULL);
        CHECK(0);
    }
    close(pair[1]);
    char ch, name[64];
    CHECK(read(pair[0], &ch, 1) == 1 && ch == 'p');
    CHECK(prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == 1);
    snprintf(name, sizeof name, "/proc/%d/uid_map", pid);
    CHECK(open(name, O_WRONLY) == -1);
    snprintf(name, sizeof name, "/proc/%d/exe", pid);
    CHECK(readlink(name, &ch, 1) == -1);
    snprintf(name, sizeof name, "/proc/%d/ns/user", pid);
    CHECK(open(name, O_RDONLY) == -1 && readlink(name, &ch, 1) == -1);
    CHECK(write(pair[0], "x", 1) == 1 && read(pair[0], &ch, 1) == 1 && ch == 'r');
    ino_t ino = namespace_id(name);
    CHECK(ino != namespace_id(SELF "ns/user"));
    int ns = file(name, O_RDONLY);
    CHECK(ioctl(ns, NS_GET_NSTYPE, 0) == CLONE_NEWUSER);
    CHECK(setns(ns, CLONE_NEWUSER) == -1);
    snprintf(name, sizeof name, "/proc/%d/uid_map", pid);
    expect(name, "");
    int stale = file(name, O_RDONLY);
    int fd = file(name, O_WRONLY);
    /* A third process cannot use even a descriptor opened by the creator. */
    pid_t other = fork();
    CHECK(other >= 0);
    if (!other) {
        CHECK(write(fd, "0 1000 1", 8) == -1 && errno == EPERM);
        _exit(0);
    }
    wait_ok(other);
    CHECK(write(fd, "42 1000 1", 9) == 9);
    close(fd);
    snprintf(name, sizeof name, "/proc/%d/setgroups", pid);
    put(name, "deny", 0);
    snprintf(name, sizeof name, "/proc/%d/gid_map", pid);
    put(name, "43 1000 1", 0);
    CHECK(write(pair[0], "g", 1) == 1);
    close(pair[0]);
    wait_ok(pid);
    CHECK(read(stale, &ch, 1) == -1);
    close(stale);
    struct stat s;
    CHECK(!fstat(ns, &s) && s.st_ino == ino);
    close(ns);
}

static void mapped_self(const char *path)
{
    int old = file(SELF "ns/user", O_RDONLY);
    CHECK(!unshare(CLONE_NEWUSER));
    struct stat s;
    CHECK(!fstat(old, &s) && s.st_ino == 0xeffffffdU);
    close(old);
    ino_t ino = namespace_id(SELF "ns/user");
    CHECK(ino != s.st_ino);
    identity(65534, 65534, 1);
    expect(SELF "setgroups", "allow\n");
    put(SELF "gid_map", "0 1000 1\n", EPERM);
    put(SELF "uid_map", "0 0 1\n", EPERM);
    put(SELF "uid_map", "0 1000 2\n", EPERM);
    put(SELF "uid_map", "4294967296 1000 1", EINVAL);
    int fd = file(SELF "uid_map", O_WRONLY);
    struct iovec vec[] = {{"0 1000 1\n", 9}, {"1 1000 1\n", 9}};
    CHECK(writev(fd, vec, 2) == -1 && errno == EINVAL);
    close(fd);
    expect(SELF "uid_map", "");
    put(SELF "uid_map", "0 1000 1", 0);
    put(SELF "uid_map", "1 1000 1", EPERM);
    put(SELF "setgroups", "deny\n", 0);
    put(SELF "setgroups", "allow", EPERM);
    expect(SELF "setgroups", "deny\n");
    put(SELF "gid_map", "0 1000 1\n", 0);
    expect(SELF "gid_map", "         0       1000          1\n");
    CHECK(syscall(SYS_setgroups, 0, NULL) == -1 && errno == EPERM);
    CHECK(unshare(CLONE_NEWUSER) == -1 && errno == ENOSPC);
    CHECK(!setuid(0) && !setgid(0) && setuid(1000) == -1);
    identity(0, 0, 1);

    CHECK(prctl(PR_CAPBSET_READ, CAP_SYS_ADMIN, 0, 0, 0) == 1);
    CHECK(!prctl(PR_CAPBSET_DROP, CAP_SYS_ADMIN, 0, 0, 0));
    struct __user_cap_data_struct caps[2];
    CHECK(!syscall(SYS_capget, &header, caps));
    caps[0].effective &= ~ADMIN;
    caps[0].permitted &= ~ADMIN;
    CHECK(!syscall(SYS_capset, &header, caps));
    caps[0].effective |= ADMIN;
    caps[0].permitted |= ADMIN;
    CHECK(syscall(SYS_capset, &header, caps) == -1 && errno == EPERM);
    CHECK(!prctl(PR_SET_DUMPABLE, 0, 0, 0, 0));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        identity(0, 0, 0);
        CHECK(!prctl(PR_GET_DUMPABLE, 0, 0, 0, 0));
        CHECK(namespace_id(SELF "ns/user") == ino);
        execl(path, path, "--dropped", (char *)NULL);
        CHECK(0);
    }
    wait_ok(pid);
}

int main(int argc, char **argv)
{
    CHECK(prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == 1);
    if (argc == 2) {
        int nonroot = !strcmp(argv[1], "--nonroot");
        int mapped = !strcmp(argv[1], "--mapped");
        CHECK(nonroot || mapped || !strcmp(argv[1], "--dropped"));
        uid_t u = nonroot ? 42 : 0;
        gid_t g = nonroot ? 43 : 0;
        identity(u, g, mapped);
        CHECK(getauxval(AT_UID) == u && getauxval(AT_EUID) == u);
        CHECK(getauxval(AT_GID) == g && getauxval(AT_EGID) == g);
        if (mapped) puts("guest userns mapped OK");
        return 0;
    }
    CHECK(argc == 1);
    identity(DESKTOP_UID, DESKTOP_UID, 0);
    int mixed = CLONE_NEWUSER | CLONE_NEWNS;
    CHECK(unshare(mixed) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_clone, mixed | SIGCHLD, 0, 0, 0, 0) == -1 && errno == EINVAL);
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, sibling, NULL) && !pthread_join(t, NULL));
    CHECK(!prctl(PR_GET_DUMPABLE, 0, 0, 0, 0));
    CHECK(prctl(PR_SET_DUMPABLE, 2, 0, 0, 0) == -1 && errno == EINVAL);
    CHECK(!prctl(PR_SET_DUMPABLE, 1, 0, 0, 0));
    mapped_child(argv[0]);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        mapped_self(argv[0]);
        _exit(0);
    }
    wait_ok(pid);
#ifdef __i386__
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!unshare(CLONE_NEWUSER));
        put(SELF "uid_map", "65536 1000 1", 0);
        put(SELF "setgroups", "deny", 0);
        put(SELF "gid_map", "65537 1000 1", 0);
        identity(65536, 65537, 1);
        /* i386 syscall 106, 16-bit ownership fields at byte offset 12. */
        unsigned short legacy[32];
        CHECK(!syscall(SYS_stat, DESKTOP_HOME, legacy));
        CHECK(legacy[6] == 65534 && legacy[7] == 65534);
        _exit(0);
    }
    wait_ok(pid);
#endif
    identity(DESKTOP_UID, DESKTOP_UID, 0);
    printf("guest userns %zu OK\n", 8 * sizeof(void *));
    return 0;
}
