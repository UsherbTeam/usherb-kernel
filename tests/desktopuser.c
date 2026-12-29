/* SPDX-License-Identifier: GPL-2.0-only */
/* Native guest launcher. The kernel grants no choice of identity and the
 * next exec supplies a fresh ELF auxiliary vector for either Linux ABI. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../examples/desktop_account.h"
#include "../online.h"

static int failed(int line)
{
    fprintf(stderr, "desktopuser failed at line %d (errno %d)\n", line, errno);
    return 1;
}
#define CHECK(test) do { if (!(test)) return failed(__LINE__); } while (0)
#define DENIED(call) ((call) == -1 && errno == EPERM)

static int identity(void)
{
    uid_t u, e, s;
    gid_t g, h, t;
    return getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID &&
           getgid() == DESKTOP_UID && getegid() == DESKTOP_UID &&
           !getresuid(&u, &e, &s) && !getresgid(&g, &h, &t) &&
           u == DESKTOP_UID && e == u && s == u && g == u && h == u && t == u &&
           getgroups(0, NULL) == 0;
}

static void *worker(void *value)
{
    return identity() && DENIED(syscall(SYS_setuid, 0)) ? value : NULL;
}

static int credentials(void)
{
    int fd[2], one = 1;
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, fd));
    struct ucred peer;
    socklen_t len = sizeof peer;
    CHECK(!getsockopt(fd[0], SOL_SOCKET, SO_PEERCRED, &peer, &len));
    CHECK(len == sizeof peer && peer.pid == getpid() &&
          peer.uid == DESKTOP_UID && peer.gid == DESKTOP_UID);
    CHECK(!setsockopt(fd[1], SOL_SOCKET, SO_PASSCRED, &one, sizeof one));
    char byte = 'd';
    struct iovec vec = { &byte, 1 };
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof peer)]; } control = {0};
    struct msghdr msg = { .msg_iov = &vec, .msg_iovlen = 1,
                          .msg_control = control.data, .msg_controllen = sizeof control.data };
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_CREDENTIALS;
    c->cmsg_len = CMSG_LEN(sizeof peer);
    struct ucred fake = { .pid = getpid() };
    memcpy(CMSG_DATA(c), &fake, sizeof fake);
    CHECK(DENIED(sendmsg(fd[0], &msg, 0)));
    memcpy(CMSG_DATA(c), &peer, sizeof peer);
    CHECK(sendmsg(fd[0], &msg, 0) == 1);
    memset(&control, 0, sizeof control);
    CHECK(recvmsg(fd[1], &msg, MSG_DONTWAIT) == 1);
    c = CMSG_FIRSTHDR(&msg);
    CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS &&
          c->cmsg_len == CMSG_LEN(sizeof peer) && !memcmp(CMSG_DATA(c), &peer, sizeof peer));
    close(fd[0]);
    close(fd[1]);
    return 0;
}

static int verify(void)
{
    CHECK(identity() && DENIED(syscall(USHERB_ENTER_DESKTOP)));
    CHECK(getauxval(AT_UID) == DESKTOP_UID && getauxval(AT_EUID) == DESKTOP_UID &&
          getauxval(AT_GID) == DESKTOP_UID && getauxval(AT_EGID) == DESKTOP_UID);
    CHECK(fcntl(63, F_GETFD) == -1 && errno == EBADF);
    CHECK(DENIED(syscall(SYS_setresuid, 0, 0, 0)) && DENIED(syscall(SYS_setgid, 0)));
    CHECK(DENIED(syscall(SYS_kill, 1, 0)) && DENIED(syscall(SYS_tgkill, 1, 1, 0)));
    CHECK(DENIED(syscall(SYS_reboot, 0xfee1dead, 672274793, 0, 0)));
    CHECK(DENIED(syscall(SYS_ONLINE, NET_STATUS, 0, 0)));
    CHECK(identity());
    struct stat st;
    CHECK(!stat(".", &st) && st.st_uid == DESKTOP_UID && st.st_gid == DESKTOP_UID);
    CHECK(!stat(DESKTOP_TMP, &st) && st.st_uid == DESKTOP_UID);
    CHECK(stat("/proc/1/status", &st) < 0);
    CHECK(open("/home/desktop", O_RDONLY | O_DIRECTORY) < 0);
    CHECK(open("/dev/tty", O_RDWR) < 0 && errno == EACCES);
    CHECK(open("/etc/passwd", O_WRONLY) < 0);
    CHECK(open("/home/guest/../desktop", O_RDONLY) < 0);
    char path[96], target[96], buf[512];
    snprintf(path, sizeof path, DESKTOP_TMP "/check-%d", (int)getpid());
    snprintf(target, sizeof target, "/tmp/other-%d", (int)getpid());
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "ok", 2) == 2);
    CHECK(!fstat(fd, &st) && st.st_uid == DESKTOP_UID && st.st_gid == DESKTOP_UID);
    CHECK(renameat2(AT_FDCWD, path, AT_FDCWD, target, RENAME_NOREPLACE) < 0 && errno == EACCES);
    CHECK(!close(fd) && !unlink(path));
    fd = open("/proc/self/status", O_RDONLY);
    CHECK(fd >= 0);
    ssize_t n = read(fd, buf, sizeof buf - 1);
    CHECK(n > 0);
    buf[n] = 0;
    CHECK(strstr(buf, "\nUid:\t1000\t1000\t1000\t1000\n"));
    CHECK(strstr(buf, "\nGid:\t1000\t1000\t1000\t1000\n"));
    close(fd);
    CHECK(!credentials());
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(identity() && DENIED(syscall(SYS_setgid, 0)) ? 0 : 1);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    pthread_t thread;
    void *result;
    CHECK(!pthread_create(&thread, NULL, worker, &st));
    CHECK(!pthread_join(thread, &result) && result == &st);
    /* X11 needs writable hard-coded /tmp paths. These must stay inside
       the same private subtree as an explicit TMPDIR. */
    CHECK(!syscall(USHERB_PRIVATE_TMP));
    snprintf(path, sizeof path, DESKTOP_TMP "/other-%d", (int)getpid());
    fd = open(target, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && !close(fd));
    CHECK(!stat(path, &st) && st.st_uid == DESKTOP_UID);
    CHECK(!unlink(path) && stat(target, &st) < 0 && errno == ENOENT);
    CHECK(open("/home/desktop", O_RDONLY | O_DIRECTORY) < 0);
    puts("desktopuser OK");
    return 0;
}

/* This test uses the same Ubuntu i386 PIE as the normal multilib check.
 * No proprietary client or account is required. */
#define PROBE "/usr/bin/elf32pie"
#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL 8u
#endif
enum { IMAGE_SEALS = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL };

static int probe_image(unsigned extra, int *out)
{
    int src = open(PROBE, O_RDONLY | O_CLOEXEC);
    int fd = memfd_create("probe32", MFD_ALLOW_SEALING | MFD_CLOEXEC | extra);
    CHECK(src >= 0 && fd >= 0);
    char buf[8192];
    ssize_t n;
    while ((n = read(src, buf, sizeof buf)) > 0) CHECK(write(fd, buf, n) == n);
    CHECK(!n && !close(src));
    *out = fd;
    return 0;
}

static long probe_exec(int fd, const char *path, int flags)
{
    char *args[] = {PROBE, NULL};
    char *env[] = {"LD_LIBRARY_PATH=/lib32", "HOME=" DESKTOP_HOME,
                   "TMPDIR=" DESKTOP_TMP, "LANG=C", NULL};
    return syscall(SYS_execveat, fd, path, args, env, flags);
}

static int root_negative(void)
{
    struct utsname name;
    CHECK(!uname(&name) && !strcmp(name.sysname, "Usherb") && getuid() == 0);
    int fd;
    CHECK(!probe_image(0, &fd));
    CHECK(!fcntl(fd, F_ADD_SEALS, IMAGE_SEALS));
    CHECK(DENIED(probe_exec(fd, "", AT_EMPTY_PATH)));
    CHECK(!close(fd));
    return 0;
}

static int exec_child(int signal_fd)
{
    CHECK(identity());
    CHECK(probe_exec(-1, "", AT_EMPTY_PATH) == -1 && errno == EBADF);
    int fd = memfd_create("normal-limit", MFD_CLOEXEC);
    /* The shared IPC ceiling is independent of the approved executable
     * snapshot sizes and SHA-256 checks below. */
    CHECK(fd >= 0 && !ftruncate(fd, 128 << 20));
    CHECK(ftruncate(fd, (128 << 20) + 1) == -1 && errno == EFBIG);
    CHECK(!close(fd));
    fd = open(PROBE, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0 && probe_exec(fd, "", AT_EMPTY_PATH) == -1 && errno == EACCES);
    CHECK(!close(fd));
    fd = memfd_create("truncated", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    CHECK(fd >= 0 && write(fd, "\177ELF\001", 5) == 5);
    CHECK(!fcntl(fd, F_ADD_SEALS, IMAGE_SEALS));
    CHECK(probe_exec(fd, "", AT_EMPTY_PATH) == -1 && errno == ENOEXEC);
    CHECK(fcntl(fd, F_GET_SEALS) == IMAGE_SEALS && !close(fd));
    CHECK(!probe_image(MFD_NOEXEC_SEAL, &fd));
    CHECK(!fcntl(fd, F_ADD_SEALS, IMAGE_SEALS));
    CHECK(probe_exec(fd, "", AT_EMPTY_PATH) == -1 && errno == EACCES);
    CHECK(!close(fd));
    CHECK(!probe_image(0, &fd));
    CHECK(probe_exec(fd, "", AT_EMPTY_PATH) == -1 && errno == EACCES);
    CHECK(!fcntl(fd, F_ADD_SEALS, IMAGE_SEALS & ~F_SEAL_SEAL));
    CHECK(probe_exec(fd, "", AT_EMPTY_PATH) == -1 && errno == EACCES);
    CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL));
    CHECK(probe_exec(fd, PROBE, AT_EMPTY_PATH) == -1 && errno == EINVAL);
    CHECK(probe_exec(fd, "", 0) == -1 && errno == EINVAL);
    CHECK(!fcntl(fd, F_SETFD, 0));
    CHECK(probe_exec(fd, "", AT_EMPTY_PATH) == -1 && errno == EACCES);
    CHECK(!fcntl(fd, F_SETFD, FD_CLOEXEC));
    CHECK(write(signal_fd, "Y", 1) == 1);
    /* Only the child holds this fd, and the close-on-exec sweep drops it. */
    probe_exec(fd, "", AT_EMPTY_PATH);
    return failed(__LINE__);
}

static int installed_test(const char *source, int amd64, off_t padded)
{
    char path[128], data[8192];
    snprintf(path, sizeof path, DESKTOP_HOME "/test-elf-%d", getpid());
    int src = open(source, O_RDONLY | O_CLOEXEC);
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0700);
    CHECK(src >= 0 && fd >= 0);
    ssize_t n;
    while ((n = read(src, data, sizeof data)) > 0) CHECK(write(fd, data, n) == n);
    CHECK(!n && !close(src));
    /* Extend the small verified ELF with a sparse zero tail. The builder
     * pins its exact padded digest without shipping a large fixture. */
    if (padded) CHECK(!ftruncate(fd, padded));
    CHECK(!access(path, X_OK));
    pid_t pid = fork();
    CHECK(pid >= 0);
    char *args[] = {path, NULL};
    char *env[] = {amd64 ? "LD_LIBRARY_PATH=/lib/x86_64-linux-gnu" : "LD_LIBRARY_PATH=/lib32",
                   "HOME=" DESKTOP_HOME, "LANG=C", NULL};
    if (!pid) {
        execve(path, args, env);
        perror("installed ELF");
        _exit(126);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (padded) {
        CHECK(!ftruncate(fd, padded + 1));
        CHECK(execve(path, args, env) < 0 && errno == ENOEXEC);
        CHECK(!ftruncate(fd, padded));
    }
    CHECK(write(fd, "!", 1) == 1 && !close(fd));
    CHECK(access(path, X_OK) < 0 && errno == EACCES);
    CHECK(execve(path, args, env) < 0 && errno == EACCES);
    CHECK(!unlink(path));
    puts("installed ELF integrity OK");
    return 0;
}

static int exec_test(void)
{
    /* A negative case accidentally reaching main would itself exit zero.
       Require a marker from beyond all rejections as well as a clean exit. */
    int p[2];
    CHECK(!pipe2(p, O_CLOEXEC));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(p[0]);
        _exit(exec_child(p[1]));
    }
    close(p[1]);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    char mark;
    CHECK(read(p[0], &mark, 1) == 1 && mark == 'Y');
    close(p[0]);
    CHECK(!installed_test(PROBE, 0, 0));
    CHECK(!installed_test("/usr/bin/installed64", 1, 0));
    CHECK(!installed_test("/usr/bin/installed64", 1, 24 << 20));
    puts("24 MiB amd64 snapshot integrity OK");
    puts("desktopuser exec OK");
    return 0;
}

#include "profile.inc"
#include "play_grant.inc"

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--play-test")) return play_test();
    if (argc == 2 && !strcmp(argv[1], "--profile-test")) return profile_test();
    if (argc == 2 && !strcmp(argv[1], "--verify")) return verify();
    int test = argc == 2 && !strcmp(argv[1], "--test");
    int exec = argc == 2 && !strcmp(argv[1], "--exec-test");
    int lib32 = argc > 1 && !strcmp(argv[1], "--lib32");
    int steam = argc > 1 && !strcmp(argv[1], "--steam");
    int first = 1 + lib32 + steam;
    if (!test && !exec && (argc <= first || argv[first][0] != '/')) {
        fputs("usage: desktopuser --test | --exec-test | --profile-test | --play-test | [--lib32 | --steam] /path/to/program [args ...]\n", stderr);
        return 2;
    }
    if (exec) CHECK(!root_negative());
    if (test) CHECK(dup2(2, 63) == 63);
    if (syscall(steam ? USHERB_ENTER_STEAM : USHERB_ENTER_DESKTOP) != 0) {
        if (errno == EEXIST)
            fputs("desktopuser: existing unowned profile directory, refusing to adopt it\n",
                  stderr);
        else perror("desktopuser: cannot enter desktop session");
        return 1;
    }
    CHECK(identity() && syscall(USHERB_IS_STEAM) == steam);
    if (exec) return exec_test();
    /* Never forward root's environment, Wayland descriptors or X11 settings. */
    struct desktop_account account;
    CHECK(!desktop_account_read(&account));
    char *env[] = { steam ? "HOME=" STEAM_HOME : "HOME=" DESKTOP_HOME, account.user, account.logname,
                    steam ? "TMPDIR=" STEAM_TMP : "TMPDIR=" DESKTOP_TMP,
                    steam ? "XDG_RUNTIME_DIR=" STEAM_TMP : "XDG_RUNTIME_DIR=" DESKTOP_TMP,
                    "PATH=/usr/bin:/bin", "SHELL=/bin/bash", "LANG=C",
                    lib32 ? "LD_LIBRARY_PATH=/lib32" : NULL, NULL };
    char *self[] = {"/usr/bin/desktopuser", "--verify", NULL};
    char **args = test ? self : argv + first;
    execve(args[0], args, env);
    perror("desktopuser: execve");
    return 126;
}
