/* SPDX-License-Identifier: GPL-2.0-only */
/* Native guest. Run under desktopuser on a disposable M3/M4 Home volume.
   Invoke "stage", reboot with the same Home, then invoke "verify". */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "../desktop.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "guest hardlinks line %d failed (%s), errno %d\n", \
            __LINE__, #expr, errno); \
    exit(1); \
} } while (0)

#define FIXTURE DESKTOP_HOME "/.usherb-m3-hardlinks-071"
#define SCRATCH DESKTOP_TMP "/.usherb-m3-hardlinks-071"
#define SOURCE FIXTURE "/original"
#define FIRST FIXTURE "/nested/first"
#define SECOND FIXTURE "/second"
#define RGB "/etc/X11/rgb.txt"
#define DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
#define NEW_FLAGS (O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC)

/* Stored in the file itself so a reboot cannot silently change its inode. */
struct record {
    char signature[32];
    uint64_t device, inode;
    char state[8];
};

static struct record expected(const struct stat *st)
{
    return (struct record) {
        .signature = "Usherb M3 guest hardlinks 0.7.1",
        .device = st->st_dev, .inode = st->st_ino, .state = "ready"
    };
}

static void missing(const char *path)
{
    struct stat st;
    CHECK(lstat(path, &st) == -1 && errno == ENOENT);
}

static int denied(void)
{
    return errno == EACCES || errno == EPERM || errno == EXDEV;
}

static void check_file(const char *path, const struct record *want, unsigned links)
{
    struct stat st, fdstat;
    CHECK(!lstat(path, &st) && S_ISREG(st.st_mode) && st.st_uid == DESKTOP_UID);
    CHECK(st.st_dev == want->device && st.st_ino == want->inode && st.st_nlink == links);
    CHECK(st.st_size == (off_t)sizeof *want);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    CHECK(fd >= 0 && !fstat(fd, &fdstat));
    CHECK(fdstat.st_dev == st.st_dev && fdstat.st_ino == st.st_ino &&
          fdstat.st_nlink == links && fdstat.st_size == st.st_size);
    struct record got;
    CHECK(read(fd, &got, sizeof got) == (ssize_t)sizeof got);
    CHECK(!memcmp(&got, want, sizeof got));
    CHECK(!close(fd));
}

static void literal(int dir, const char *name, const char *target)
{
    struct stat st;
    CHECK(!fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) && S_ISLNK(st.st_mode));
    char buf[64];
    memset(buf, '?', sizeof buf);
    size_t n = strlen(target);
    CHECK(n < sizeof buf && readlinkat(dir, name, buf, sizeof buf) == (ssize_t)n);
    CHECK(!memcmp(buf, target, n) && buf[n] == '?');
}

static void check_links(int dir, const struct record *want)
{
    struct stat st;
    literal(dir, "relative", "second");
    CHECK(!fstatat(dir, "relative", &st, 0) && S_ISREG(st.st_mode));
    CHECK(st.st_dev == want->device && st.st_ino == want->inode && st.st_nlink == 2);
    literal(dir, "rgb.txt", RGB);
    /* A missing host file alone must not make the confinement check pass. */
    CHECK(openat(dir, "rgb.txt", O_RDONLY | O_CLOEXEC) == -1 && denied());
    CHECK(fstatat(dir, "rgb.txt", &st, 0) == -1 && denied());
}

static void boundaries(int dir)
{
    struct stat st;
    CHECK(!stat("/etc/passwd", &st) && S_ISREG(st.st_mode));
    CHECK(link("/etc/passwd", FIXTURE "/etc-link") == -1 && (denied() || errno == EROFS));
    missing(FIXTURE "/etc-link");
    CHECK(linkat(dir, "relative", dir, "symlink-copy", 0) == -1 &&
          (denied() || errno == ELOOP || errno == EOPNOTSUPP));
    missing(FIXTURE "/symlink-copy");
    CHECK(linkat(dir, "nested", dir, "dir-copy", 0) == -1 && (denied() || errno == EISDIR));
    missing(FIXTURE "/dir-copy");

    /* Both trees are writable by this UID. Test the boundary both ways. */
    CHECK(!mkdir(SCRATCH, 0700));
    int fd = open(SCRATCH "/source", NEW_FLAGS, 0600);
    CHECK(fd >= 0 && !close(fd));
    CHECK(link(SECOND, SCRATCH "/from-home") == -1 && denied());
    CHECK(link(SCRATCH "/source", FIXTURE "/from-tmp") == -1 && denied());
    missing(SCRATCH "/from-home");
    missing(FIXTURE "/from-tmp");
    CHECK(!unlink(SCRATCH "/source") && !rmdir(SCRATCH));
}

/* pressure-vessel passes an inherited directory handle for the graphics
   provider's overrides to its multiarch capsule-capture-libs child. */
static void provider(int dir)
{
    int target = dup(dir);
    CHECK(target >= 0);
    char path[128], alt[128], handle[64], child[128];
    snprintf(handle, sizeof handle, "/proc/self/fd/%d", target);
    snprintf(path, sizeof path, "%s/lib/x86_64-linux-gnu", handle);
    snprintf(alt, sizeof alt, "/dev/fd/%d/lib/x86_64-linux-gnu", target);
    snprintf(child, sizeof child, "%s/relative", handle);
    CHECK(!mkdirat(dir, "lib", 0700));
    pid_t pid = fork();
    CHECK(pid >= 0);
    struct stat st;
    if (!pid) {
        CHECK(!lstat(handle, &st) && S_ISLNK(st.st_mode));
        CHECK(open(handle, O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP);
        CHECK(!mkdir(path, 0700));
        CHECK(!stat(alt, &st) && S_ISDIR(st.st_mode) && st.st_uid == DESKTOP_UID);
        char numeric[128];
        snprintf(numeric, sizeof numeric, "/proc/%d/fd/%d/lib/x86_64-linux-gnu", getpid(), target);
        CHECK(!stat(numeric, &st) && S_ISDIR(st.st_mode));
        char *resolved = realpath(path, NULL);
        CHECK(resolved && !strcmp(resolved, FIXTURE "/lib/x86_64-linux-gnu"));
        free(resolved);
        snprintf(numeric, sizeof numeric, "/proc/%d/fd/%d", getppid(), target);
        CHECK(lstat(numeric, &st) == -1 && errno == ENOENT);
        /* libcapsule opens its destination with this exact flag set. */
        int overrides = open(path, O_RDWR | O_DIRECTORY | O_CLOEXEC | O_PATH);
        CHECK(overrides >= 0 && !fstat(overrides, &st) && S_ISDIR(st.st_mode));
        char buf[128];
        CHECK(read(overrides, buf, sizeof buf) == -1 && errno == EBADF);
        CHECK(syscall(SYS_getdents64, overrides, buf, sizeof buf) == -1 && errno == EBADF);
        const char *target_so = "/run/host/usr/lib/x86_64-linux-gnu/libGL.so.1";
        CHECK(!symlinkat(target_so, overrides, "libGL.so.1"));
        ssize_t len = readlinkat(overrides, "libGL.so.1", buf, sizeof buf);
        CHECK(len == (ssize_t)strlen(target_so) && !memcmp(buf, target_so, (size_t)len));
        CHECK(openat(overrides, "libGL.so.1", O_RDONLY) == -1 && denied());
        CHECK(!unlinkat(overrides, "libGL.so.1", 0) && !close(overrides));
        CHECK(!lstat(child, &st) && S_ISLNK(st.st_mode));
        CHECK(open(child, O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP);
        int fd = open(child, O_RDONLY);
        CHECK(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode));
        snprintf(child, sizeof child, "/proc/self/fd/%d/sub", fd);
        CHECK(stat(child, &st) == -1 && errno == ENOTDIR);
        CHECK(!close(fd));
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(!fstatat(dir, "lib/x86_64-linux-gnu", &st, 0) && S_ISDIR(st.st_mode));
    CHECK(!rmdir(alt) && !unlinkat(dir, "lib", AT_REMOVEDIR));
    CHECK(!close(target));
    CHECK(stat(path, &st) == -1 && errno == ENOENT);
    puts("guest inherited graphics directory OK");
}

/* Only present on a disposable audit VM. Exercise Valve's actual ELF as
   UID 1000 with a fresh inherited overrides dir, not a pre-made link. */
static void capture(const char *comparison, int expect_link)
{
    char root[] = DESKTOP_HOME "/provider-XXXXXX";
    CHECK(mkdtemp(root));
    int base = open(root, DIR_FLAGS);
    CHECK(base >= 0 && !mkdirat(base, "lib", 0700));
    int target = dup(base);
    CHECK(target >= 0);
    int container = open("/", O_DIRECTORY | O_RDONLY);
    CHECK(container >= 0);
    char path[128], provider[128];
    snprintf(path, sizeof path, "/proc/self/fd/%d/lib/x86_64-linux-gnu", target);
    snprintf(provider, sizeof provider, "/proc/self/fd/%d", container);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!unsetenv("LD_LIBRARY_PATH"));
        execl("/opt/audit/capture-amd64", "x86_64-linux-gnu-capsule-capture-libs",
              "--provider", "/", "--fallback-paths", "/lib/x86_64-linux-gnu:/lib64",
              "--remap-link-prefix", "/lib=/run/host/lib", "--dest", path,
              "--container", provider, comparison, "no-dependencies:soname:libgcc_s.so.1",
              (char *)NULL);
        perror("capsule-capture-libs");
        _exit(125);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    const char *leaf = "lib/x86_64-linux-gnu/libgcc_s.so.1";
    CHECK(!close(container));
    if (expect_link) {
        literal(target, leaf, "/run/host/lib/x86_64-linux-gnu/libgcc_s.so.1");
        CHECK(openat(target, leaf, O_RDONLY) == -1 && errno == EACCES);
        CHECK(!unlinkat(target, leaf, 0));
    } else {
        struct stat st;
        CHECK(fstatat(target, leaf, &st, AT_SYMLINK_NOFOLLOW) == -1 && errno == ENOENT);
    }
    CHECK(!unlinkat(base, "lib/x86_64-linux-gnu", AT_REMOVEDIR));
    CHECK(!unlinkat(base, "lib", AT_REMOVEDIR));
    CHECK(!close(target) && !close(base) && !rmdir(root));
    printf("guest Valve comparison %s OK\n", comparison);
}

/* steam-runtime-tools/resolve-in-sysroot.c inspects one component
   at a time. In the runtime root lib64 is a link to usr/lib64. */
static void sysroot_links(int root)
{
    const int flags = O_CLOEXEC | O_NOFOLLOW | O_PATH;
    CHECK(!mkdirat(root, "usr", 0700));
    CHECK(!mkdirat(root, "usr/lib64", 0700));
    CHECK(!symlinkat("usr/lib64", root, "lib64"));
    int fd = openat(root, "lib64", flags);
    CHECK(fd >= 0);
    struct stat st;
    CHECK(!fstatat(fd, "", &st, AT_EMPTY_PATH) && S_ISLNK(st.st_mode));
    CHECK(!fstat(fd, &st) && S_ISLNK(st.st_mode));
    char buf[64];
    CHECK(readlinkat(fd, "", buf, sizeof buf) == 9 && !memcmp(buf, "usr/lib64", 9));
    CHECK(read(fd, buf, 1) == -1 && errno == EBADF);
    CHECK(lseek(fd, 0, SEEK_CUR) == -1 && errno == EBADF);
    CHECK(readlinkat(fd, "", buf, 3) == 3 && !memcmp(buf, "usr", 3));
    CHECK(openat(root, "lib64", O_NOFOLLOW | O_RDONLY) == -1 && errno == ELOOP);
    CHECK(openat(root, "lib64", flags | O_DIRECTORY) == -1 && errno == ENOTDIR);
    CHECK(!renameat(root, "lib64", root, "alias64"));
    CHECK(readlinkat(fd, "", buf, sizeof buf) == 9 && !memcmp(buf, "usr/lib64", 9));
    CHECK(!close(fd));
    fd = openat(root, "usr", flags);
    CHECK(fd >= 0 && !fstatat(fd, "", &st, AT_EMPTY_PATH) && S_ISDIR(st.st_mode));
    CHECK(readlinkat(fd, "", buf, sizeof buf) == -1 && errno == ENOENT);
    int sub = openat(fd, "lib64", flags);
    CHECK(sub >= 0 && !fstat(sub, &st) && S_ISDIR(st.st_mode));
    CHECK(!close(sub) && !close(fd));
    /* Reading a literal path gives no permission to follow it. */
    fd = openat(root, "rgb.txt", flags);
    CHECK(fd >= 0 && readlinkat(fd, "", buf, sizeof buf) == (ssize_t)strlen(RGB));
    CHECK(!memcmp(buf, RGB, strlen(RGB)) && !close(fd));
    CHECK(openat(root, "rgb.txt", O_RDONLY) == -1 && denied());
    CHECK(!unlinkat(root, "alias64", 0));
    CHECK(!unlinkat(root, "usr/lib64", AT_REMOVEDIR));
    CHECK(!unlinkat(root, "usr", AT_REMOVEDIR));
    puts("guest pressure-vessel sysroot links OK");
}

/* pressure-vessel removes an empty LC_MESSAGES with a live directory
   handle. Reusing the name must never redirect an old descriptor. */
static void remove_open_dir(int parent)
{
    const char *name = "LC_MESSAGES";
    CHECK(!mkdirat(parent, name, 0700));
    int dir = openat(parent, name, DIR_FLAGS);
    int path = openat(parent, name, O_PATH | O_DIRECTORY | O_CLOEXEC);
    int copy = dup(dir);
    struct stat before, after;
    CHECK(dir >= 0 && path >= 0 && copy >= 0 && !fstat(dir, &before));
    CHECK(unlinkat(dir, ".", AT_REMOVEDIR) == -1 && errno == EINVAL);
    CHECK(!mkdirat(dir, "inside", 0700));
    CHECK(unlinkat(parent, name, AT_REMOVEDIR) == -1 && errno == ENOTEMPTY);
    CHECK(!unlinkat(path, "inside", AT_REMOVEDIR));
    CHECK(!unlinkat(parent, name, AT_REMOVEDIR));
    CHECK(fstatat(parent, name, &after, 0) == -1 && errno == ENOENT);
    CHECK(!close(dir));
    CHECK(!fstatat(path, "", &after, AT_EMPTY_PATH) && !after.st_nlink &&
          after.st_ino == before.st_ino && after.st_dev == before.st_dev);
    CHECK(!mkdirat(parent, name, 0700));
    CHECK(!fstatat(parent, name, &after, 0) && after.st_ino != before.st_ino);
    CHECK(!close(path));
    CHECK(!fstat(copy, &after) && !after.st_nlink && after.st_ino == before.st_ino &&
          after.st_uid == before.st_uid && after.st_mode == before.st_mode);
    int replacement = openat(parent, name, DIR_FLAGS);
    CHECK(replacement >= 0 && !mkdirat(replacement, "keep", 0700));
    CHECK(unlinkat(copy, "keep", AT_REMOVEDIR) == -1 && errno == ENOENT);
    CHECK(mkdirat(copy, "intruder", 0700) == -1 && errno == ENOENT);
    CHECK(fchdir(copy) == -1 && errno == ENOENT);
    char alias[96];
    snprintf(alias, sizeof alias, "/proc/self/fd/%d/keep", copy);
    CHECK(open(alias, DIR_FLAGS) == -1 && errno == ENOENT);
    CHECK(!close(copy));
    CHECK(!unlinkat(replacement, "keep", AT_REMOVEDIR));
    CHECK(!close(replacement) && !unlinkat(parent, name, AT_REMOVEDIR));
    puts("guest open rmdir OK");
}

/* pressure-vessel execs bwrap from the leader while helpers are alive.
   Synchronize with a real pthread, without relying on scheduling delays. */
struct helper_pipes { int request[2], reply[2]; };

static void *exec_helper(void *arg)
{
    struct helper_pipes *p = arg;
    char byte;
    if (write(p->reply[1], "R", 1) != 1 ||
        read(p->request[0], &byte, 1) != 1 || byte != 'P' ||
        write(p->reply[1], "A", 1) != 1) _exit(101);

    /* The leader keeps the writer open. Only exec should end this wait. */
    if (read(p->request[0], &byte, 1) < 0) _exit(102);
    _exit(103);
}

static void threaded_exec(void)
{
    int proof[2];
    CHECK(!pipe2(proof, O_CLOEXEC | O_NONBLOCK));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        struct helper_pipes p;
        pthread_t worker;
        char byte;
        if (close(proof[0]) || pipe2(p.request, O_CLOEXEC) || pipe2(p.reply, O_CLOEXEC) ||
            pthread_create(&worker, NULL, exec_helper, &p)) _exit(104);
        if (read(p.reply[0], &byte, 1) != 1 || byte != 'R') _exit(105);

        /* Fail after resolving a real binary. Its argv exceeds 32 pages.
           The same helper must answer a new request after the error. */
        static char too_long[128 * 1024 + 1];
        memset(too_long, 'x', sizeof too_long - 1);
        execl("/usr/bin/false", "false", too_long, (char *)NULL);
        if (errno != E2BIG) _exit(106);
        if (write(p.request[1], "P", 1) != 1 ||
            read(p.reply[0], &byte, 1) != 1 || byte != 'A' ||
            write(proof[1], &byte, 1) != 1) _exit(107);

        execl("/usr/bin/true", "true", (char *)NULL);
        _exit(108);
    }

    CHECK(!close(proof[1]));
    int status = 0;
    pid_t done = 0;
    for (unsigned i = 0; i < 1000 && !done; ++i) {
        done = waitpid(pid, &status, WNOHANG);
        if (done == -1 && errno == EINTR) done = 0;
        if (!done) usleep(10000);
    }
    if (!done) {
        CHECK(!kill(pid, SIGKILL));
        (void)waitpid(pid, NULL, WNOHANG);
    }
    if (done != pid || !WIFEXITED(status) || WEXITSTATUS(status))
        fprintf(stderr, "threaded exec waitpid=%d status=%d\n", done, status);
    CHECK(done == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    char byte;
    CHECK(read(proof[0], &byte, 1) == 1 && byte == 'A');
    CHECK(read(proof[0], &byte, 1) == 0 && !close(proof[0]));
    puts("guest threaded exec OK");
}

static void stage(void)
{
    threaded_exec();
    missing(SCRATCH);
    /* mkdir and O_EXCL refuse a preexisting fixture, even on a repeated run. */
    CHECK(!mkdir(FIXTURE, 0700));
    int dir = open(FIXTURE, DIR_FLAGS);
    CHECK(dir >= 0 && !mkdirat(dir, "nested", 0700));
    remove_open_dir(dir);
    int sub = openat(dir, "nested", DIR_FLAGS);
    CHECK(sub >= 0);
    int fd = openat(dir, "original", NEW_FLAGS, 0600);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st) && st.st_nlink == 1 && st.st_ino);
    struct record want = expected(&st), start = want;
    memcpy(start.state, "pending", sizeof start.state);
    CHECK(write(fd, &start, sizeof start) == (ssize_t)sizeof start && !close(fd));
    CHECK(!linkat(dir, "original", sub, "first", 0));
    check_file(SOURCE, &start, 2);
    check_file(FIRST, &start, 2);
    CHECK(!link(FIRST, SECOND));
    CHECK(linkat(dir, "original", sub, "first", 0) == -1 && errno == EEXIST);
    check_file(SECOND, &start, 3);

    fd = openat(sub, "first", O_RDWR | O_NOFOLLOW);
    CHECK(fd >= 0 && write(fd, &want, sizeof want) == (ssize_t)sizeof want);
    CHECK(write(fd, "tail", 4) == 4 && !close(fd));
    CHECK(!stat(SOURCE, &st) && st.st_size == (off_t)sizeof want + 4);
    fd = openat(dir, "second", O_RDWR | O_NOFOLLOW);
    char tail[4];
    CHECK(fd >= 0 && pread(fd, tail, sizeof tail, sizeof want) == 4 && !memcmp(tail, "tail", 4));
    CHECK(!ftruncate(fd, sizeof want) && !fsync(fd) && !close(fd));
    CHECK(!renameat(dir, "original", sub, "first"));
    check_file(SOURCE, &want, 3);
    check_file(FIRST, &want, 3);
    check_file(SECOND, &want, 3);
    CHECK(!close(sub));
    CHECK(!unlink(SOURCE));
    missing(SOURCE);
    check_file(FIRST, &want, 2);
    check_file(SECOND, &want, 2);
    CHECK(!symlinkat("second", dir, "relative"));
    CHECK(!symlinkat(RGB, dir, "rgb.txt"));
    check_links(dir, &want);
    sysroot_links(dir);
    provider(dir);
    boundaries(dir);
    check_file(FIRST, &want, 2);
    check_file(SECOND, &want, 2);
    CHECK(!close(dir));
}

static void verify(void)
{
    /* Validate names, owner, original device/inode and the fixture signature
       before removing anything. No recursive deletion and no open targets. */
    struct stat st;
    CHECK(!lstat(FIXTURE, &st) && S_ISDIR(st.st_mode) && st.st_uid == DESKTOP_UID);
    int dir = open(FIXTURE, DIR_FLAGS);
    CHECK(dir >= 0);
    CHECK(!fstatat(dir, "nested", &st, AT_SYMLINK_NOFOLLOW) &&
          S_ISDIR(st.st_mode) && st.st_uid == DESKTOP_UID);
    missing(SOURCE);
    CHECK(!lstat(FIRST, &st) && S_ISREG(st.st_mode));
    struct record want = expected(&st);
    check_file(FIRST, &want, 2);
    check_file(SECOND, &want, 2);
    check_links(dir, &want);
    CHECK(!unlinkat(dir, "relative", 0) && !unlinkat(dir, "rgb.txt", 0));
    CHECK(!unlink(FIRST));
    missing(FIRST);
    check_file(SECOND, &want, 1);
    CHECK(!unlink(SECOND));
    CHECK(!unlinkat(dir, "nested", AT_REMOVEDIR));
    CHECK(!close(dir) && !rmdir(FIXTURE));
    missing(FIXTURE);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "capture")) {
        CHECK(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID);
        /* Equal providers. First prove that the container was found,
           then exercise the other tie-break on a fresh destination. */
        capture("--compare-by=name,container", 0);
        capture("--compare-by=name,provider", 1);
        puts("guest Valve capture provider OK");
        return 0;
    }
    if (argc != 2 || (strcmp(argv[1], "stage") && strcmp(argv[1], "verify"))) {
        fputs("Usage: guest_hardlinks stage|verify|capture\n", stderr);
        return 2;
    }
    CHECK(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID);
    if (!strcmp(argv[1], "stage")) stage();
    else verify();
    printf("guest hardlinks %s OK\n", argv[1]);
    return 0;
}
