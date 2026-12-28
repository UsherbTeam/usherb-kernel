/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise the Linux ABI used by Chromium's namespace sandbox from the
 * actual unprivileged Valve container, before downloading the client.
 * Covers credentials.cc, namespace_sandbox.cc and proc_util.cc. This
 * checks process isolation. It is not a browser or login test. */
#include <sched.h>
#include <dirent.h>
#include <signal.h>
#include <sys/resource.h>
#include <time.h>
#include <poll.h>
#include <linux/capability.h>
#include "browser_ipc.inc"

static void id_line(const char *path, const char *line)
{
    int fd = open(path, O_WRONLY);
    CHECK(fd >= 0);
    CHECK(write(fd, line, strlen(line)) == (long)strlen(line));
    CHECK(!close(fd));
}

static void id_maps(void)
{
    id_line("/proc/self/setgroups", "deny");
    id_line("/proc/self/gid_map", "1000 1000 1\n");
    id_line("/proc/self/uid_map", "1000 1000 1\n");
    CHECK(geteuid() == 1000 && getegid() == 1000);
}

static void caps(unsigned bits)
{
    struct __user_cap_header_struct h = {.version = _LINUX_CAPABILITY_VERSION_3};
    struct __user_cap_data_struct d[2] = {{.permitted = bits, .effective = bits}};
    CHECK(!syscall(SYS_capset, &h, d));
    memset(d, 0xff, sizeof d);
    CHECK(!syscall(SYS_capget, &h, d));
    CHECK(d[0].permitted == bits && d[0].effective == bits && !d[1].effective);
}

static int empty_directory(void *unused)
{
    (void)unused;
    if (syscall(SYS_chroot, "/proc/self/fdinfo/")) return 5;
    return syscall(SYS_chdir, "/") ? 6 : 0;
}

static void sandbox_wait(pid_t p)
{
    int status;
    CHECK(p > 1 && waitpid(p, &status, 0) == p && !status);
}

static int probe_user(void *unused)
{
    (void)unused;
    id_maps();
    caps(0);
    CHECK(!syscall(SYS_unshare, CLONE_NEWUSER));
    return 0;
}

static pid_t received_pid(int fd, const char *expected)
{
    char message[32];
    struct iovec vec = {message, sizeof message};
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(struct ucred))]; } buf;
    struct msghdr m = {.msg_iov = &vec, .msg_iovlen = 1,
                       .msg_control = buf.data, .msg_controllen = sizeof buf.data};
    CHECK(recvmsg(fd, &m, MSG_CMSG_CLOEXEC) == (long)strlen(expected) + 1);
    CHECK(!memcmp(message, expected, strlen(expected) + 1));
    CHECK(!(m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)));
    struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
    CHECK(cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_CREDENTIALS &&
          cm->cmsg_len == CMSG_LEN(sizeof(struct ucred)));
    struct ucred u;
    memcpy(&u, CMSG_DATA(cm), sizeof u);
    CHECK(u.uid == 1000 && u.gid == 1000 && u.pid > 1);
    return u.pid;
}

/* Model the browser's real PID rendezvous. A packet socket created in
   the outer namespace is transferred to the zygote by SCM_RIGHTS. Its
   newly cloned child identifies itself through SCM_CREDENTIALS. No
   process has to trust a PID written by the child in its payload. */
static void report_pid(int socket_fd, int response, int control, int hist, int trials)
{
    CHECK(getpid() == 1 && syscall(SYS_gettid) == 1);
    const int terms[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGABRT, SIGPIPE, SIGUSR1, SIGUSR2};
    for (unsigned i = 0; i < sizeof terms / sizeof *terms; ++i) {
        struct sigaction action;
        CHECK(!sigaction(terms[i], NULL, &action));
    }
    const char ping[] = "CHILD_PING";
    struct iovec vec = {(void *)ping, sizeof ping};
    struct msghdr m = {.msg_iov = &vec, .msg_iovlen = 1};
    CHECK(sendmsg(socket_fd, &m, MSG_NOSIGNAL) == sizeof ping);
    pid_t outer;
    CHECK(read(response, &outer, sizeof outer) == sizeof outer && outer > 1);
    CHECK(!close(response) && !close(socket_fd));
    CHECK(!kill(1, 0) && kill(outer, 0) < 0 && errno == ESRCH);
    region_worker(hist, trials);
    browser_worker(control);
}

/* Keep the pre-chroot descriptor through both forks. Audit the actual
   descriptors with the child libc, including sockets, a pipe, and both
   open descriptions of the now unlinked launch regions. */
static void audit_inherited_proc(int proc)
{
    struct stat s;
    CHECK(access("/proc", F_OK) == -1 && errno == ENOENT);
    int check = openat(proc, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    CHECK(check >= 0);
    CHECK(!syscall(SYS_newfstatat, check, "self/task/", &s, 0) && s.st_nlink == 3);
    CHECK(!close(check));
    int files = openat(proc, "self/fd/", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    CHECK(files >= 0);
    DIR *dir = fdopendir(files);
    CHECK(dir);
    int count = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            CHECK(!errno);
            break;
        }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        int fd = 0;
        CHECK(*name);
        for (const char *q = name; *q; ++q) {
            CHECK(*q >= '0' && *q <= '9' && fd <= 10000);
            fd = fd * 10 + *q - '0';
        }
        if (fd == files || fd == proc) continue;
        CHECK(!syscall(SYS_newfstatat, files, name, &s, 0) && !S_ISDIR(s.st_mode));
        ++count;
    }
    CHECK(count >= 5 && !closedir(dir) && !close(proc));
    static const char ok[] = "SteamRT nested process descriptor audit OK\n";
    CHECK(write(1, ok, sizeof ok - 1) > 0);
}

static int probe_zygote(void *arg)
{
    int channel = *(int *)arg;
    CHECK(getpid() == 1 && getppid() == 0);
    id_maps();
    struct pollfd listening = {.fd = channel, .events = POLLIN};
    unsigned long mask = 0;
    struct timespec zero = {0, 0};
    CHECK(!syscall(SYS_ppoll, &listening, 1, &zero, &mask, sizeof mask));
    CHECK(send(channel, "ZYGOTE_BOOT", 12, MSG_NOSIGNAL) == 12);
    int proc = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct stat s;
    CHECK(proc >= 0 && !syscall(SYS_newfstatat, proc, "self/task/", &s, 0));
    CHECK(s.st_nlink == 3 && !syscall(SYS_unshare, CLONE_NEWUSER));
    id_maps();
    static unsigned char tls[32768] __attribute__((aligned(16)));
    static unsigned char stack[65536] __attribute__((aligned(16)));
    int flags = CLONE_FS | CLONE_VM | CLONE_VFORK | CLONE_SETTLS | SIGCHLD;
    sandbox_wait(clone(empty_directory, stack + sizeof stack, flags, NULL, NULL, tls, NULL));
    CHECK(access("/proc", F_OK) < 0 && access("/run/host", F_OK) < 0);
    int audit = openat(proc, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(audit >= 0 && !close(proc) && fchdir(audit) < 0);
    proc = audit;
    CHECK(openat(proc, "self/root", O_RDONLY | O_DIRECTORY) < 0);
    int files = openat(proc, "self/fd/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(files >= 0 && !syscall(SYS_newfstatat, files, "1", &s, 0));
    CHECK(!S_ISDIR(s.st_mode) && !close(files));
    CHECK(!syscall(SYS_newfstatat, proc, "self/task/", &s, 0) && s.st_nlink == 3);
    caps(1u << CAP_SYS_ADMIN);
    pid_t worker = fork();
    CHECK(worker >= 0);
    if (!worker) {
        CHECK(getppid() == 1 && getpid() > 1 && access("/proc", F_OK) < 0);
        CHECK(send(channel, "ZYGOTE_OK", 10, MSG_NOSIGNAL) == 10);
        int oracle = receive_right(channel), pipefd[2];
        int hist = receive_right(channel);
        int trials = receive_right(channel);
        CHECK(!pipe2(pipefd, O_CLOEXEC));
        pid_t nested = syscall(SYS_clone, CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0);
        CHECK(nested >= 0);
        if (!nested) {
            caps(0);
            CHECK(getpid() == 1 && !getppid() && access("/usr", F_OK) < 0);
            struct timespec cpu;
            CHECK(!syscall(SYS_clock_gettime, CLOCK_THREAD_CPUTIME_ID, &cpu));
            CHECK(!syscall(SYS_clock_gettime, CLOCK_PROCESS_CPUTIME_ID, &cpu));
            CHECK(!syscall(SYS_clock_gettime, -10, &cpu)); /* PID 1, per-thread */
            CHECK(!close(pipefd[1]));
            audit_inherited_proc(proc);
            struct rlimit data = {8UL << 30, 8UL << 30}, actual;
            CHECK(!syscall(SYS_prlimit64, 0, RLIMIT_DATA, &data, NULL));
            CHECK(!syscall(SYS_prlimit64, 0, RLIMIT_DATA, NULL, &actual));
            CHECK(actual.rlim_cur == data.rlim_cur && actual.rlim_max == data.rlim_max);
            report_pid(oracle, pipefd[0], channel, hist, trials);
            _exit(0);
        }
        CHECK(!close(proc) && !close(pipefd[0]) && !close(oracle) && !close(hist) && !close(trials));
        pid_t outer;
        CHECK(recv(channel, &outer, sizeof outer, 0) == sizeof outer && outer > 1);
        CHECK(write(pipefd[1], &outer, sizeof outer) == sizeof outer);
        CHECK(!close(pipefd[1]));
        caps(0);
        sandbox_wait(nested);
        _exit(0);
    }
    CHECK(!close(proc));
    sandbox_wait(worker);
    return 0;
}

static void probe_browser_sandbox(void)
{
    static unsigned char stack[65536] __attribute__((aligned(16)));
    sandbox_wait(clone(probe_user, stack + sizeof stack, CLONE_NEWUSER | SIGCHLD, NULL));
    int pair[2], yes = 1;
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair));
    CHECK(!setsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &yes, sizeof yes));
    int flags = CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | SIGCHLD;
    pid_t p = clone(probe_zygote, stack + sizeof stack, flags, &pair[1]);
    CHECK(p > 1 && !close(pair[1]));
    CHECK(received_pid(pair[0], "ZYGOTE_BOOT") == p);
    pid_t worker = received_pid(pair[0], "ZYGOTE_OK");
    CHECK(worker != p);
    int oracle[2];
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, oracle));
    CHECK(!setsockopt(oracle[0], SOL_SOCKET, SO_PASSCRED, &yes, sizeof yes));
    send_right(pair[0], oracle[1]);
    volatile unsigned char *hist = create_region(pair[0], HISTOGRAM);
    volatile unsigned char *trials = create_region(pair[0], FIELD_TRIAL);
    pid_t nested = received_pid(oracle[0], "CHILD_PING");
    CHECK(nested != worker && nested != p && !kill(nested, 0));
    CHECK(!close(oracle[0]));
    CHECK(send(pair[0], &nested, sizeof nested, MSG_NOSIGNAL) == sizeof nested);
    browser_ipc(pair[0]);
    sandbox_wait(p);
    CHECK(hist[0] == 42 && trials[FIELD_TRIAL-1] == 8 && !trials[0]);
    CHECK(!munmap((void *)hist, HISTOGRAM) && !munmap((void *)trials, FIELD_TRIAL));
    static const char regions[] = "SteamRT histogram and read-only field trial across fork OK\n";
    CHECK(write(1, regions, sizeof regions - 1) > 0);
    CHECK(!close(pair[0]) && !access("/proc", F_OK));
    CHECK(kill(nested, 0) < 0 && errno == ESRCH);
    static const char ping[] = "SteamRT nested PID rendezvous and child IPC OK\n";
    CHECK(write(1, ping, sizeof ping - 1) > 0);
    static const char ok[] = "SteamRT user, PID, network, filesystem and credentials OK\n";
    CHECK(write(1, ok, sizeof ok - 1) > 0);
}
