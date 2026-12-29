/* SPDX-License-Identifier: GPL-2.0-only */
/* Run under desktopuser on the native guest, once per ABI. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <dirent.h>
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
#include <sys/mount.h>
#include <linux/nsfs.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <unistd.h>
#include "../desktop.h"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "userns line %d failed (%s), errno %d\n", __LINE__, #x, errno); \
    _exit(1); } } while (0)
#define ADMIN (1u << CAP_SYS_ADMIN)
#define SELF "/proc/self/"
#define INITIAL_MNT 0xeffffffcU
#define USER_MNT (CLONE_NEWUSER | CLONE_NEWNS)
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
    const char *type = strstr(path, "/ns/mnt") ? "mnt" :
                       strstr(path, "/ns/pid") ? "pid" :
                       strstr(path, "/ns/net") ? "net" : "user";
    int n = snprintf(expected, sizeof expected, "%s:[%llu]", type, (unsigned long long)s.st_ino);
    CHECK(readlink(path, actual, sizeof actual) == n && !memcmp(actual, expected, n));
    return s.st_ino;
}

#ifdef __x86_64__
/* Same kernel contract as the Chromium namespace sandbox. The helper
   must use independent TLS and files, sharing only VM and FS state. */
static int lock_root(void *arg)
{
    unsigned long fs;
    if (syscall(SYS_arch_prctl, 0x1003, &fs) || fs != (unsigned long)arg) return 1;
    if (syscall(SYS_close, 1)) return 2;
    if (syscall(SYS_chroot, SELF "fdinfo/")) return 3;
    if (syscall(SYS_chdir, "/")) return 4;
    syscall(SYS_umask, 0037);
    return 0;
}

static void empty_root_test(void)
{
    CHECK(chroot(SELF "fdinfo") == -1 && errno == EPERM);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!unshare(USER_MNT));
        put(SELF "uid_map", "1000 1000 1\n", 0);
        put(SELF "setgroups", "deny", 0);
        put(SELF "gid_map", "1000 1000 1\n", 0);
        CHECK(chroot("/proc") == -1 && errno == EPERM);
        int proc = file("/proc", O_RDONLY | O_DIRECTORY);
        int home = file(DESKTOP_HOME, O_RDONLY | O_DIRECTORY);
        int info = file(SELF "fdinfo/1", O_RDONLY);
        char text[128] = {0};
        CHECK(read(info, text, sizeof text - 1) > 0 && strstr(text, "pos:\t") &&
              strstr(text, "flags:\t") && !close(info));
        int safe = file("/dev/null", O_RDONLY);
        unsigned long fs, after;
        CHECK(!syscall(SYS_arch_prctl, 0x1003, &fs));
        static unsigned char tls[32768] __attribute__((aligned(16)));
        static unsigned char stack[65536] __attribute__((aligned(16)));
        int flags = CLONE_FS | CLONE_VM | CLONE_VFORK | CLONE_SETTLS | SIGCHLD;
        int helper = clone(lock_root, stack + sizeof stack, flags, tls, NULL, tls, NULL);
        CHECK(helper > 1);
        wait_ok(helper);
        CHECK(!syscall(SYS_arch_prctl, 0x1003, &after) && fs == after);
        CHECK(umask(0077) == 0037 && fcntl(1, F_GETFD) >= 0);
        CHECK(getcwd(text, sizeof text) && !strcmp(text, "/"));
        CHECK(!chdir("/../.") && !access("/", F_OK));
        CHECK(access("/proc", F_OK) == -1 && access("../proc", F_OK) == -1);
        CHECK(open("/etc/passwd", O_RDONLY) == -1 && read(safe, text, 1) == 0);
        CHECK(fchdir(home) == -1 && openat(home, ".", O_DIRECTORY) < 0);
        CHECK(openat(proc, "self/root", O_DIRECTORY) < 0);
        CHECK(openat(proc, "self/fd/../root", O_DIRECTORY) < 0);
        CHECK(chroot("/") == -1 && unshare(CLONE_NEWUSER) == -1);
        DIR *r = opendir("/");
        CHECK(r);
        struct dirent *entry;
        while ((entry = readdir(r))) {
            CHECK(!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."));
        }
        CHECK(!closedir(r));
        struct stat st;
        int audit = openat(proc, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        CHECK(audit >= 0 && audit != proc && fcntl(audit, F_GETFD) == FD_CLOEXEC);
        CHECK(!close(proc));
        proc = audit;
        CHECK(syscall(SYS_getdents64, proc, text, sizeof text) == -1 && errno == EACCES);
        CHECK(fchdir(proc) < 0 && openat(proc, "..", O_RDONLY | O_DIRECTORY) < 0);
        CHECK(openat(proc, "./self/root", O_RDONLY | O_DIRECTORY) < 0);
        CHECK(openat(proc, "self/fd/1", O_RDONLY) < 0);
        CHECK(openat(proc, "1/status", O_RDONLY) < 0 && access("/proc", F_OK) < 0);
        CHECK(!fstatat(proc, "self/task/", &st, 0) && st.st_nlink == 3);
        int list = openat(proc, "self/fd/", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        CHECK(list >= 0);
        snprintf(text, sizeof text, "%d", home);
        CHECK(!fstatat(list, text, &st, 0) && S_ISDIR(st.st_mode));
        CHECK(openat(list, text, O_RDONLY | O_DIRECTORY) == -1);
        CHECK(fstatat(list, "../root", &st, 0) == -1 && fchdir(proc) < 0);
        CHECK(!close(home));
        DIR *d = fdopendir(list);
        CHECK(d);
        unsigned seen = 0;
        while ((entry = readdir(d))) {
            if (entry->d_name[0] == '.') continue;
            CHECK(!fstatat(list, entry->d_name, &st, 0));
            ++seen;
        }
        CHECK(seen >= 3 && !closedir(d));
        pid_t descendant = fork();
        CHECK(descendant >= 0);
        if (!descendant) _exit(access("/proc", F_OK) == -1 ? 0 : 1);
        wait_ok(descendant);
        _exit(0);
    }
    wait_ok(pid);
    CHECK(!access("/proc", F_OK));
    puts("guest empty root, proc audit and shared FS OK");
}
#endif

static int listener_visible(const char *path)
{
    char buf[4096];
    int fd = file(path, O_RDONLY);
    ssize_t n = read(fd, buf, sizeof buf - 1);
    CHECK(n > 0 && !close(fd));
    buf[n] = 0;
    CHECK(strstr(buf, "local_address rem_address") && strstr(buf, "inode\n"));
    return strstr(buf, "0100007F:76DF 00000000:0000 0A") != NULL; /* 127.0.0.1:30431 */
}

static void net_tree(void)
{
    ino_t initial = namespace_id(SELF "ns/net");
    CHECK(unshare(CLONE_NEWNET) == -1 && errno == EPERM);
    struct sockaddr_un u = {.sun_family = AF_UNIX, .sun_path = "\0usherb-net-probe"};
    struct sockaddr_in l = {.sin_family = AF_INET, .sin_port = htons(30431),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in remote = {.sin_family = AF_INET, .sin_port = htons(443),
                                 .sin_addr.s_addr = htonl(0xc0000201)};
    int outer = socket(AF_UNIX, SOCK_STREAM, 0), tcp = socket(AF_INET, SOCK_STREAM, 0);
    int retained = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(outer >= 0 && tcp >= 0 && retained >= 0);
    CHECK(!bind(outer, (struct sockaddr *)&u, sizeof u) && !listen(outer, 1));
    CHECK(!bind(tcp, (struct sockaddr *)&l, sizeof l) && !listen(tcp, 1));
    CHECK(listener_visible("/proc/net/tcp") && listener_visible(SELF "net/tcp"));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(outer);
        char remote_fd[64], link[64];
        snprintf(remote_fd, sizeof remote_fd, "/proc/%d/fd/%d", getppid(), tcp);
        CHECK(readlink(remote_fd, link, sizeof link) > 0);
        CHECK(!unshare(CLONE_NEWUSER | CLONE_NEWNET));
        CHECK(readlink(remote_fd, link, sizeof link) < 0);
        /* The inherited fd remains valid, but the parent's network
           must not appear in the new namespace's /proc/net/tcp. */
        CHECK(!listener_visible("/proc/net/tcp") && !listener_visible(SELF "net/tcp"));
        CHECK(!close(tcp));
        ino_t ns = namespace_id(SELF "ns/net");
        CHECK(ns != initial);
        int nfd = file(SELF "ns/net", O_RDONLY);
        CHECK(ioctl(nfd, NS_GET_NSTYPE, 0) == CLONE_NEWNET && !close(nfd));
        int a = socket(AF_UNIX, SOCK_STREAM, 0), b = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(a >= 0 && b >= 0);
        CHECK(connect(a, (struct sockaddr *)&u, sizeof u) < 0 && errno == ECONNREFUSED);
        CHECK(connect(b, (struct sockaddr *)&l, sizeof l) < 0 && errno == ECONNREFUSED);
        CHECK(connect(b, (struct sockaddr *)&remote, sizeof remote) < 0 && errno == ENETUNREACH);
        CHECK(!bind(a, (struct sockaddr *)&u, sizeof u) && !listen(a, 1));
        CHECK(!bind(b, (struct sockaddr *)&l, sizeof l) && !listen(b, 1));
        CHECK(listener_visible("/proc/net/tcp"));
        int c = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(c >= 0 && !connect(c, (struct sockaddr *)&l, sizeof l));
        int server = accept(b, NULL, NULL);
        CHECK(server >= 0 && send(c, "L", 1, MSG_NOSIGNAL) == 1);
        char ch;
        CHECK(read(server, &ch, 1) == 1 && ch == 'L');
        /* A socket opened earlier keeps the issuing network namespace. */
        CHECK(!connect(retained, (struct sockaddr *)&u, sizeof u));
        CHECK(write(retained, "N", 1) == 1);
        CHECK(!unshare(CLONE_NEWNET) && namespace_id(SELF "ns/net") != ns);
        CHECK(!listener_visible("/proc/net/tcp"));
        _exit(0);
    }
    close(retained);
    wait_ok(pid);
    CHECK(namespace_id(SELF "ns/net") == initial);
    int accepted = accept4(outer, NULL, NULL, SOCK_CLOEXEC);
    char c;
    CHECK(accepted >= 0 && read(accepted, &c, 1) == 1 && c == 'N');
    CHECK(!close(accepted) && !close(tcp) && !close(outer));
    puts("guest network namespaces OK");
}

static void namespace_columns(const char *path, int tgid, int tid, int inner)
{
    char text[1024], match[80];
    int fd = file(path, O_RDONLY);
    unsigned used = 0;
    for (;;) {
        ssize_t got = read(fd, text + used, 13);
        CHECK(got >= 0);
        if (!got) break;
        used += got;
        CHECK(used + 13 < sizeof text);
    }
    text[used] = 0;
    CHECK(!close(fd));
    const char *suffix = inner ? "\t1" : "";
    snprintf(match, sizeof match, "\nNStgid:\t%d%s\n", tgid, suffix);
    CHECK(strstr(text, match));
    snprintf(match, sizeof match, "\nNSpid:\t%d%s\n", tid, suffix);
    CHECK(strstr(text, match));
}

static void *thread_columns(void *unused)
{
    (void)unused;
    int tid = syscall(SYS_gettid);
    CHECK(tid != getpid());
    namespace_columns("/proc/thread-self/status", getpid(), tid, 0);
    return NULL;
}

static void pid_tree(void)
{
    int pair[2], yes = 1;
    pid_t outside = getpid();
    namespace_columns(SELF "status", outside, outside, 0);
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, thread_columns, NULL));
    CHECK(!pthread_join(thread, NULL));
    ino_t initial = namespace_id(SELF "ns/pid");
    CHECK(syscall(SYS_clone, CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0) == -1 && errno == EPERM);
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair));
    CHECK(!setsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &yes, sizeof yes));
    int parent_tid = 0, child_tid = 0;
    ino_t network = namespace_id(SELF "ns/net");
    unsigned flags = CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | SIGCHLD |
                     CLONE_CHILD_SETTID | CLONE_PARENT_SETTID;
#ifdef __i386__
    pid_t pid = syscall(SYS_clone, flags, 0, &parent_tid, 0, &child_tid);
#else
    pid_t pid = syscall(SYS_clone, flags, 0, &parent_tid, &child_tid, 0);
#endif
    CHECK(pid >= 0);
    if (!pid) {
        close(pair[0]);
        CHECK(namespace_id(SELF "ns/net") != network);
        CHECK(getpid() == 1 && getppid() == 0 && syscall(SYS_gettid) == 1 && child_tid == 1);
        CHECK(!kill(1, 0) && kill(outside, 0) == -1 && errno == ESRCH);
        CHECK(getpriority(PRIO_PROCESS, 1) == getpriority(PRIO_PROCESS, 0));
        CHECK(setpriority(PRIO_PROCESS, 1, -3) == -1 && errno == EACCES);
        CHECK(setpriority(PRIO_PROCESS, outside, 8) == -1 && errno == ESRCH);
        CHECK(!syscall(SYS_tgkill, 1, 1, 0));
        CHECK(syscall(SYS_tgkill, outside, outside, 0) == -1 && errno == ESRCH);
        char name[64];
        snprintf(name, sizeof name, "/proc/%d/status", outside);
        CHECK(open(name, O_RDONLY) == -1);
        CHECK(!access("/proc/1/status", F_OK));
        CHECK(!access("/proc/self/task/1/status", F_OK));
        namespace_columns("/proc/self/task/1/status", 1, 1, 0);
        ino_t ns = namespace_id(SELF "ns/pid");
        CHECK(ns != initial && ns == namespace_id("/proc/1/ns/pid"));
        int nfd = file(SELF "ns/pid", O_RDONLY);
        CHECK(ioctl(nfd, NS_GET_NSTYPE, 0) == CLONE_NEWPID && !close(nfd));
        put(SELF "setgroups", "deny", 0);
        put(SELF "gid_map", "1000 1000 1\n", 0);
        put(SELF "uid_map", "1000 1000 1\n", 0);
        CHECK(send(pair[1], "B", 1, MSG_NOSIGNAL) == 1);
        char reply;
        CHECK(recv(pair[1], &reply, 1, 0) == 1 && reply == 'Y');
        struct ucred peer;
        socklen_t len = sizeof peer;
        CHECK(!getsockopt(pair[1], SOL_SOCKET, SO_PEERCRED, &peer, &len) && peer.pid == 0);
        pid_t inner = syscall(SYS_clone, CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0);
        CHECK(inner >= 0);
        if (!inner) {
            CHECK(getpid() == 1 && !getppid() && namespace_id(SELF "ns/pid") != ns);
            namespace_columns(SELF "status", 1, 1, 0);
            _exit(0);
        }
        CHECK(inner > 1);
        wait_ok(inner);
        pid_t worker = fork();
        CHECK(worker >= 0);
        if (!worker) {
            CHECK(getppid() == 1 && getpid() > 1 && namespace_id(SELF "ns/pid") == ns);
            pid_t orphan = fork();
            CHECK(orphan >= 0);
            if (!orphan) {
                for (int i = 0; i < 50 && getppid() != 1; ++i) usleep(1000);
                CHECK(getppid() == 1);
                _exit(17);
            }
            _exit(0);
        }
        wait_ok(worker);
        int status;
        CHECK(waitpid(-1, &status, 0) > 1 && WIFEXITED(status) && WEXITSTATUS(status) == 17);
        /* Keep one member asleep. The outer caller must see EOF once
           namespace init dies, with no remaining child to reap. */
        CHECK(send(pair[1], "H", 1, MSG_NOSIGNAL) == 1);
        worker = fork();
        CHECK(worker >= 0);
        if (!worker) {
            char c;
            (void)recv(pair[1], &c, 1, 0);
            _exit(1);
        }
        _exit(0);
    }
    CHECK(pid > 1 && parent_tid == pid && !child_tid);
    close(pair[1]);
    for (int i = 0; i < 2; ++i) {
        char c;
        struct iovec vec = {&c, 1};
        union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(struct ucred))]; } buf;
        struct msghdr m = {.msg_iov = &vec, .msg_iovlen = 1,
                           .msg_control = buf.data, .msg_controllen = sizeof buf.data};
        CHECK(recvmsg(pair[0], &m, 0) == 1 && c == "BH"[i]);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
        CHECK(cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_CREDENTIALS);
        struct ucred u;
        CHECK(cm->cmsg_len == CMSG_LEN(sizeof u));
        memcpy(&u, CMSG_DATA(cm), sizeof u);
        CHECK(u.pid == pid && u.uid == DESKTOP_UID && u.gid == DESKTOP_UID);
        if (!i) {
            char path[80];
            snprintf(path, sizeof path, "/proc/%d/status", pid);
            namespace_columns(path, pid, pid, 1);
            snprintf(path, sizeof path, "/proc/%d/task/%d/status", pid, pid);
            namespace_columns(path, pid, pid, 1);
            CHECK(send(pair[0], "Y", 1, MSG_NOSIGNAL) == 1);
        }
    }
    wait_ok(pid);
    char c;
    CHECK(recv(pair[0], &c, 1, MSG_DONTWAIT) == 0);
    CHECK(!close(pair[0]) && namespace_id(SELF "ns/pid") == initial);
    puts("guest PID namespace and zygote credentials OK");
}

static void root_view(void)
{
    char path[64], buf[128];
    struct stat root, st;
    CHECK(!stat("/", &root) && S_ISDIR(root.st_mode));
    CHECK(!lstat(SELF "root", &st) && S_ISLNK(st.st_mode));
    CHECK(readlink(SELF "root", buf, sizeof buf) == 1 && buf[0] == '/');
    CHECK(readlink("/proc/thread-self/root", buf, sizeof buf) == 1 && buf[0] == '/');
    CHECK(open(SELF "root", O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP);
    snprintf(path, sizeof path, "/proc/%d/root/", getpid());
    CHECK(!stat(path, &st) && st.st_dev == root.st_dev && st.st_ino == root.st_ino);
    DIR *dir = opendir(SELF "root");
    CHECK(dir && !fstat(dirfd(dir), &st) && S_ISDIR(st.st_mode));
    int seen = 0;
    for (struct dirent *entry; (entry = readdir(dir));)
        if (!strcmp(entry->d_name, "proc")) seen = 1;
    CHECK(seen && !closedir(dir));

    int proc = file("/proc", O_PATH | O_DIRECTORY);
    int fd = openat(proc, "self/root", O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    struct statfs space;
    CHECK(!fstatfs(fd, &space) && space.f_type == 0xef53 &&
          space.f_bsize == 1024 && space.f_blocks == 4096 &&
          space.f_bfree <= space.f_blocks && space.f_files == 256);
    CHECK(!statfs(SELF "root/proc", &space) && space.f_type == 0x9fa0);
    int info = file(SELF "mountinfo", O_RDONLY);
    char records[512] = {0};
    ssize_t used = 0, n;
    while ((n = read(info, records + used, 13)) > 0) {
        used += n;
        CHECK(used + 13 < (ssize_t)sizeof records);
    }
    CHECK(n == 0 && strstr(records, " / / rw - ext2 ") &&
          strstr(records, " - proc proc ") && strstr(records, " /home /home "));
    close(info);
    int list = file("/proc/mounts", O_RDONLY);
    memset(records, 0, sizeof records);
    CHECK(read(list, records, sizeof records - 1) > 0 && strstr(records, " / ext2 "));
    close(list);
    CHECK(!fstat(fd, &st) && st.st_dev == root.st_dev && st.st_ino == root.st_ino);
    CHECK(syscall(SYS_getdents64, fd, buf, sizeof buf) == -1 && errno == EBADF);
    CHECK(!fstatat(fd, "proc/self/root", &st, AT_SYMLINK_NOFOLLOW) && S_ISLNK(st.st_mode));
    int account = openat(fd, "etc/passwd", O_RDONLY | O_CLOEXEC);
    CHECK(account >= 0 && read(account, buf, 5) == 5 && !memcmp(buf, "root:", 5));
    close(account);
    CHECK(!stat(SELF "root/proc/self/root/usr/bin/userns64", &st) && S_ISREG(st.st_mode));
    CHECK(open(SELF "root/etc/shadow", O_RDONLY) == -1);
    CHECK(open(SELF "root/root", O_RDONLY | O_DIRECTORY) == -1);
    CHECK(open(SELF "root/home/desktop", O_RDONLY | O_DIRECTORY) == -1);
    CHECK(openat(fd, "../etc/shadow", O_RDONLY) == -1);
    CHECK(openat(fd, "etc/passwd", O_WRONLY) == -1);
    CHECK(openat(fd, "dev/tty", O_RDWR) == -1);
    CHECK(openat(fd, "home/guest/../desktop", O_RDONLY | O_DIRECTORY) == -1);
    close(fd);
    close(proc);
}

static void *sibling(void *arg)
{
    CHECK(unshare(CLONE_NEWUSER) == -1 && errno == EINVAL);
    CHECK(unshare(USER_MNT) == -1 && errno == EINVAL);
    CHECK(!prctl(PR_SET_DUMPABLE, 0, 0, 0, 0));
    return arg;
}

static void task_links(int count)
{
    int fd = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct stat s;
    CHECK(fd >= 0 && !fstatat(fd, "self/task/", &s, 0) && !close(fd));
    CHECK(S_ISDIR(s.st_mode) && s.st_nlink == (nlink_t)(count + 2));
}

static void *tree_worker(void *arg)
{
    task_links(2);
    CHECK(namespace_id("/proc/thread-self/ns/mnt") == *(ino_t *)arg);
    CHECK(unshare(CLONE_NEWNS) == -1 && errno == EINVAL);
    return NULL;
}

/* Occupy each private tree with a blocked child. A failed fork after
   preparation must have returned its slot. Exhaustion must not partially
   unshare credentials. A normal group exit must return the tree. */
static void mount_slots(void)
{
    CHECK(namespace_id(SELF "ns/mnt") == INITIAL_MNT);
    CHECK(syscall(SYS_clone, USER_MNT | SIGCHLD, 1, 0, 0, 0) == -1 && errno == EFAULT);
    int gate[2];
    CHECK(!pipe2(gate, O_CLOEXEC));
    enum { PRIVATE_TREES = 7 };
    pid_t pid[PRIVATE_TREES];
    ino_t seen[PRIVATE_TREES];
    for (int i = 0; i < PRIVATE_TREES; ++i) {
        pid[i] = syscall(SYS_clone, USER_MNT | SIGCHLD, 0, 0, 0, 0);
        CHECK(pid[i] >= 0);
        if (!pid[i]) {
            close(gate[1]);
            char ch;
            CHECK(read(gate[0], &ch, 1) == 0);
            _exit(0);
        }
        char name[64];
        snprintf(name, sizeof name, "/proc/%d/ns/mnt", pid[i]);
        seen[i] = namespace_id(name);
        CHECK(seen[i] != INITIAL_MNT);
        for (int j = 0; j < i; ++j) CHECK(seen[i] != seen[j]);
    }
    CHECK(unshare(USER_MNT) == -1 && errno == ENOSPC);
    CHECK(namespace_id(SELF "ns/mnt") == INITIAL_MNT);
    identity(DESKTOP_UID, DESKTOP_UID, 0);
    close(gate[0]);
    close(gate[1]);
    for (int i = 0; i < PRIVATE_TREES; ++i) wait_ok(pid[i]);

    pid_t p = syscall(SYS_clone, CLONE_NEWUSER | SIGCHLD, 0, 0, 0, 0);
    CHECK(p >= 0);
    if (!p) {
        CHECK(namespace_id(SELF "ns/mnt") == INITIAL_MNT);
        CHECK(!unshare(CLONE_NEWNS));
        ino_t mnt = namespace_id(SELF "ns/mnt");
        CHECK(mnt != INITIAL_MNT);
        for (int i = 0; i < PRIVATE_TREES; ++i) CHECK(mnt != seen[i]);
        /* More replacements than available slots, with a different
           serial each time. The old view must be dropped on unshare. */
        for (int i = 0; i < PRIVATE_TREES * 2; ++i) {
            ino_t before = mnt;
            CHECK(!unshare(CLONE_NEWNS));
            mnt = namespace_id(SELF "ns/mnt");
            CHECK(mnt != before && mnt != INITIAL_MNT);
        }
        pthread_t worker;
        CHECK(!pthread_create(&worker, NULL, tree_worker, &mnt) && !pthread_join(worker, NULL));
        pid_t member = fork();
        CHECK(member >= 0);
        if (!member) {
            CHECK(namespace_id(SELF "ns/mnt") == mnt);
            _exit(0);
        }
        wait_ok(member);
        CHECK(namespace_id(SELF "ns/mnt") == mnt);
        _exit(0);
    }
    wait_ok(p);
}

/* This is the signal and explicit child stack used by the Chromium
   namespace capability probe from inside a container. */
static int nested_probe(void *arg)
{
    ino_t outer = *(ino_t *)arg;
    CHECK(namespace_id(SELF "ns/user") != outer);
    CHECK(namespace_id(SELF "ns/mnt") != INITIAL_MNT);
    identity(65534, 65534, 1);
    CHECK(unshare(CLONE_NEWUSER) == -1 && errno == EPERM);
    expect(SELF "setgroups", "deny\n");
    put(SELF "setgroups", "allow", EPERM);
    put(SELF "uid_map", "0 1000 1", EPERM);
    put(SELF "gid_map", "0 1000 1", EPERM);
    put(SELF "uid_map", "0 42 1", 0);
    put(SELF "gid_map", "0 43 1", 0);
    expect(SELF "uid_map", "         0         42          1\n");
    expect(SELF "gid_map", "         0         43          1\n");
    identity(0, 0, 1);
    /* Admin capabilities in the new user namespace must not change
       the shared mount tree created by the parent user namespace. */
    CHECK(mount(NULL, "/", NULL, MS_PRIVATE | MS_REC, NULL) == -1 && errno == EPERM);
    task_links(1);
    struct __user_cap_header_struct h = {.version = _LINUX_CAPABILITY_VERSION_3};
    struct __user_cap_data_struct empty[2] = {0};
    CHECK(!syscall(SYS_capset, &h, empty));
    CHECK(!unshare(CLONE_NEWUSER));
    put(SELF "setgroups", "deny", 0);
    put(SELF "gid_map", "0 0 1\n", 0);
    put(SELF "uid_map", "0 0 1\n", EPERM);
    return 0;
}

static void nested_limit(void)
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        for (int level = 2; level <= 32; ++level) {
            ino_t before = namespace_id(SELF "ns/user");
            CHECK(!unshare(CLONE_NEWUSER));
            CHECK(namespace_id(SELF "ns/user") != before);
            put(SELF "uid_map", "0 0 1", 0);
            put(SELF "gid_map", "0 0 1", 0);
        }
        CHECK(unshare(CLONE_NEWUSER) == -1 && errno == ENOSPC);
        identity(0, 0, 1);
        _exit(0);
    }
    wait_ok(pid);
}

static void mapped_child(const char *path)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    pid_t pid = syscall(SYS_clone, USER_MNT | SIGCHLD, 0, 0, 0, 0);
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
        static unsigned char stack[65536] __attribute__((aligned(16)));
        ino_t outer = namespace_id(SELF "ns/user");
        int probe = clone(nested_probe, stack + sizeof stack, CLONE_NEWUSER | SIGCHLD, &outer);
        CHECK(probe >= 0);
        wait_ok(probe);
        CHECK(namespace_id(SELF "ns/user") == outer);
        identity(42, 43, 1);
        puts("guest nested user namespace and parent mount isolation OK");
        struct ucred peer;
        socklen_t len = sizeof peer;
        CHECK(!getsockopt(pair[1], SOL_SOCKET, SO_PEERCRED, &peer, &len));
        CHECK(peer.uid == 42 && peer.gid == 43 && peer.pid == getppid());
        CHECK(setuid(0) == -1);
        ino_t mnt = namespace_id(SELF "ns/mnt");
        CHECK(mnt != INITIAL_MNT && mnt != namespace_id(SELF "ns/user"));
        char saved[32];
        snprintf(saved, sizeof saved, "%llu", (unsigned long long)mnt);
        execl(path, path, "--nonroot", saved, (char *)NULL);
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
    snprintf(name, sizeof name, "/proc/%d/ns/mnt", pid);
    CHECK(open(name, O_RDONLY) == -1 && readlink(name, &ch, 1) == -1);
    CHECK(write(pair[0], "x", 1) == 1 && read(pair[0], &ch, 1) == 1 && ch == 'r');
    ino_t tree_ino = namespace_id(name);
    CHECK(tree_ino != namespace_id(SELF "ns/mnt"));
    int tree_fd = file(name, O_RDONLY);
    CHECK(ioctl(tree_fd, NS_GET_NSTYPE, 0) == CLONE_NEWNS);
    CHECK(setns(tree_fd, CLONE_NEWNS) == -1);
    snprintf(name, sizeof name, "/proc/%d/ns/user", pid);
    ino_t ino = namespace_id(name);
    CHECK(ino != namespace_id(SELF "ns/user"));
    int ns = file(name, O_RDONLY);
    snprintf(name, sizeof name, "/proc/%d/root", pid);
    CHECK(open(name, O_RDONLY | O_DIRECTORY) == -1 && readlink(name, &ch, 1) == -1);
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
    CHECK(!fstat(tree_fd, &s) && s.st_ino == tree_ino);
    close(tree_fd);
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
    nested_limit();
    CHECK(!setuid(0) && !setgid(0) && setuid(1000) == -1);
    identity(0, 0, 1);
    root_view();
#ifdef __x86_64__
    CHECK(!syscall(USHERB_PRIVATE_TMP));
    struct stat tmp;
    CHECK(!stat(DESKTOP_TMP, &tmp) && !stat(SELF "root/tmp", &s));
    CHECK(tmp.st_ino == s.st_ino && tmp.st_dev == s.st_dev);
    CHECK(!stat(DESKTOP_RUN, &s) && S_ISDIR(s.st_mode) && (s.st_mode & 0777) == 0700);
    CHECK(!stat(DESKTOP_RUN_STORE, &tmp) && tmp.st_ino == s.st_ino && tmp.st_dev == s.st_dev);
    CHECK(open("/run/user/0", O_RDONLY | O_DIRECTORY) < 0);
    CHECK(open("/run/other", O_WRONLY | O_CREAT, 0600) < 0);
    CHECK(rmdir(DESKTOP_RUN) == -1);
#endif

    CHECK(prctl(PR_CAPBSET_READ, CAP_SYS_ADMIN, 0, 0, 0) == 1);
    CHECK(!prctl(PR_CAPBSET_DROP, CAP_SYS_ADMIN, 0, 0, 0));
    /* bwrap drops the bounding set before setup. Existing effective
       authority is still local to this user namespace. */
    pid_t isolated = syscall(SYS_clone, CLONE_NEWNS | SIGCHLD, 0, 0, 0, 0);
    CHECK(isolated >= 0);
    if (!isolated) {
        CHECK(namespace_id(SELF "ns/mnt") != INITIAL_MNT);
        CHECK(namespace_id(SELF "ns/user") == ino);
        _exit(0);
    }
    wait_ok(isolated);
    CHECK(namespace_id(SELF "ns/mnt") == INITIAL_MNT);
    struct __user_cap_data_struct caps[2];
    CHECK(!syscall(SYS_capget, &header, caps));
    caps[0].effective &= ~ADMIN;
    CHECK(!syscall(SYS_capset, &header, caps));
    CHECK(unshare(CLONE_NEWNS) == -1 && errno == EPERM);
    CHECK(syscall(SYS_clone, CLONE_NEWNS | SIGCHLD, 0, 0, 0, 0) == -1 && errno == EPERM);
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

static int is_reaper(void)
{
    int flag = -1;
    CHECK(!prctl(PR_GET_CHILD_SUBREAPER, &flag, 0, 0, 0));
    return flag;
}

static void *set_reaper(void *unused)
{
    (void)unused;
    CHECK(!prctl(PR_SET_CHILD_SUBREAPER, 7, 0, 0, 0));
    return NULL;
}

/* A worker starts the process, but its leader remains alive. Do not
   coalesce the two death signals: the leader waits for the child to
   confirm that it consumed the first one before exiting. */
static void *spawn_watcher(void *arg)
{
    int *pipefd = arg;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(pipefd[0]);
        sigset_t mask;
        CHECK(!sigemptyset(&mask) && !sigaddset(&mask, SIGTERM));
        CHECK(!sigprocmask(SIG_BLOCK, &mask, NULL));
        int fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
        CHECK(fd >= 0 && !prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0));
        for (int i = 0; i < 2; ++i) {
            CHECK(write(pipefd[1], "r", 1) == 1);
            struct pollfd event = {fd, POLLIN, 0};
            struct signalfd_siginfo info;
            CHECK(poll(&event, 1, 5000) == 1);
            CHECK(read(fd, &info, sizeof info) == sizeof info && info.ssi_signo == SIGTERM);
        }
        _exit(44);
    }
    char c;
    CHECK(read(pipefd[0], &c, 1) == 1);
    return NULL;
}

/* Model pv-adverb: one supervisor, an intermediate launcher, and its
   worker. Gate each transition with pipes, never a timing assumption. */
static void reaper_test(const char *self)
{
    CHECK(is_reaper() == 0);
    CHECK(prctl(PR_GET_CHILD_SUBREAPER, NULL, 0, 0, 0) < 0 && errno == EFAULT);
    pthread_t helper;
    CHECK(!pthread_create(&helper, NULL, set_reaper, NULL));
    CHECK(!pthread_join(helper, NULL) && is_reaper() == 1);
    pid_t supervisor = getpid(), probe = fork();
    CHECK(probe >= 0);
    if (!probe) {
        CHECK(!is_reaper());
        CHECK(!prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0));
        execl(self, self, "--reaper-exec", (char *)NULL);
        _exit(127);
    }
    wait_ok(probe);
    int status, gate[2], ready[2];
    CHECK(!pipe2(gate, O_CLOEXEC) && !pipe2(ready, O_CLOEXEC));
    pid_t launcher = fork(), worker;
    CHECK(launcher >= 0);
    char c;
    if (!launcher) {
        CHECK(!is_reaper());
        worker = fork();
        CHECK(worker >= 0);
        if (!worker) {
            /* The supervisor releases the worker only after adoption. */
            close(gate[1]);
            close(ready[0]);
            close(ready[1]);
            CHECK(read(gate[0], &c, 1) == 1);
            CHECK(getppid() == supervisor);
            _exit(42);
        }
        CHECK(write(ready[1], &worker, sizeof worker) == sizeof worker);
        _exit(0);
    }
    close(gate[0]);
    close(ready[1]);
    CHECK(read(ready[0], &worker, sizeof worker) == sizeof worker);
    wait_ok(launcher);
    CHECK(waitpid(worker, &status, WNOHANG) == 0);
    CHECK(write(gate[1], "x", 1) == 1);
    CHECK(waitpid(-1, &status, 0) == worker && WIFEXITED(status) && WEXITSTATUS(status) == 42);
    CHECK(waitpid(worker, &status, WNOHANG) == -1 && errno == ECHILD);
    close(gate[1]);
    close(ready[0]);
#ifdef __x86_64__
    /* Transfer an already-exited grandchild, including its wait status. */
    launcher = fork();
    CHECK(launcher >= 0);
    if (!launcher) {
        worker = fork();
        CHECK(worker >= 0);
        if (!worker) _exit(43);
        siginfo_t info;
        CHECK(!waitid(P_PID, worker, &info, WEXITED | WNOWAIT) && info.si_pid == worker);
        _exit(0);
    }
    wait_ok(launcher);
    CHECK(waitpid(-1, &status, WNOHANG) > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 43);
    CHECK(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
#endif
    launcher = fork();
    CHECK(launcher >= 0);
    if (!launcher) {
        int fds[2];
        CHECK(!pipe(fds) && !pthread_create(&helper, NULL, spawn_watcher, fds));
        CHECK(!pthread_join(helper, NULL));
        close(fds[1]);
        CHECK(read(fds[0], &c, 1) == 1);
        _exit(0);
    }
    wait_ok(launcher);
    CHECK(waitpid(-1, &status, 0) > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 44);
    CHECK(!prctl(PR_SET_CHILD_SUBREAPER, 0, 0, 0, 0) && !is_reaper());
    printf("guest subreaper %zu OK\n", 8 * sizeof(void *));
}

int main(int argc, char **argv)
{
    CHECK(prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == 1);
    if (argc == 2 && !strcmp(argv[1], "--reaper-exec")) {
        CHECK(is_reaper() == 1);
        return 0;
    }
    if (argc == 2 || argc == 3) {
        int nonroot = !strcmp(argv[1], "--nonroot");
        CHECK(argc == (nonroot ? 3 : 2));
        if (nonroot) CHECK(namespace_id(SELF "ns/mnt") == strtoull(argv[2], NULL, 10));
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
    task_links(1);
    reaper_test(argv[0]);
    pid_tree();
    net_tree();
#ifdef __x86_64__
    empty_root_test();
#endif
    identity(DESKTOP_UID, DESKTOP_UID, 0);
    root_view();
    CHECK(unshare(CLONE_NEWNS) == -1 && errno == EPERM);
    CHECK(syscall(SYS_clone, CLONE_NEWNS | SIGCHLD, 0, 0, 0, 0) == -1 && errno == EPERM);
    CHECK(syscall(SYS_clone, USER_MNT | CLONE_FS | SIGCHLD, 0, 0, 0, 0) == -1 && errno == EINVAL);
    int mixed = USER_MNT | CLONE_NEWUTS;
    CHECK(unshare(mixed) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_clone, mixed | SIGCHLD, 0, 0, 0, 0) == -1 && errno == EINVAL);
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, sibling, NULL) && !pthread_join(t, NULL));
    CHECK(!prctl(PR_GET_DUMPABLE, 0, 0, 0, 0));
    CHECK(prctl(PR_SET_DUMPABLE, 2, 0, 0, 0) == -1 && errno == EINVAL);
    CHECK(!prctl(PR_SET_DUMPABLE, 1, 0, 0, 0));
    mapped_child(argv[0]);
    mount_slots();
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
