/* SPDX-License-Identifier: GPL-2.0-only */
/* Compile as an i386 PIE and run as desktopuser --lib32 /usr/bin/valve32. */
#define _GNU_SOURCE
#include <cpuid.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

_Static_assert(sizeof(void *) == 4 && sizeof(struct epoll_event) == 12, "i386 ABI");
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "valve32 line %d: %s (errno %d)\n", __LINE__, #x, errno); \
    exit(1); } } while (0)

#include "sem_wait.inc"

static void reaped(pid_t pid)
{
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void cpuinfo(void)
{
    const char *path = "/proc/cpuinfo";
    CHECK(!access(path, R_OK));
    CHECK(open(path, O_WRONLY) == -1 && (errno == EACCES || errno == EROFS));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat64 st;
    CHECK(fd >= 0 && !fstat64(fd, &st) && S_ISREG(st.st_mode) && !(st.st_mode & 0222));
    char text[1536], prefix[23];
    size_t used = 0;
    for (;;) {
        CHECK(used + 37 < sizeof text);
        ssize_t n = read(fd, text + used, 37);
        CHECK(n >= 0);
        if (!n) break;
        used += n;
    }
    text[used] = 0;
    CHECK(!lseek(fd, 0, SEEK_SET));
    CHECK(read(fd, prefix, sizeof prefix) == (ssize_t)sizeof prefix);
    CHECK(!memcmp(text, prefix, sizeof prefix) && !close(fd));
    unsigned a, b, c, d;
    CHECK(__get_cpuid(0, &a, &b, &c, &d));
    unsigned vendor[] = {b, d, c};
    const char *line = strstr(text, "vendor_id\t: ");
    CHECK(line && !memcmp(line + strlen("vendor_id\t: "), vendor, sizeof vendor));
    CHECK(strstr(text, "processor\t: 0\n") && !strstr(text, "\nprocessor"));
    const char *flags = strstr(text, "\nflags\t\t:");
    CHECK(flags && strstr(flags, " sse2") && strstr(flags, " lm"));
    /* QEMU and VMware provide a nominal rate or a working PIT channel. */
    line = strstr(text, "\ncpu MHz\t\t: ");
    CHECK(line);
    char *end;
    unsigned long mhz = strtoul(line + strlen("\ncpu MHz\t\t: "), &end, 10);
    CHECK(mhz && *end == '.' && strspn(end + 1, "0123456789") == 3 && end[4] == '\n');
    if (a >= 0x16) {
        __cpuid_count(0x16, 0, a, b, c, d);
        if (a & 0xffff) CHECK(mhz == (a & 0xffff));
    }
    printf("guest CPU %lu MHz\n", mhz);
}

/* Bigger than the old 76 MiB arena. Check lazy pages, fork isolation,
   syscall buffers and both edges of the second, private i386 range. */
static void large_private(void)
{
    size_t size = 128u << 20;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    unsigned char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, flags, -1, 0);
    CHECK(p != MAP_FAILED && (uintptr_t)p >= (2048u << 20));
    CHECK((uintptr_t)p <= (3072u << 20) - size);
    for (size_t i = 0; i < size; i += 2u << 20) {
        CHECK(!p[i]);
        p[i] = 42;
    }
    p[size-1] = 73;
    CHECK(!mprotect(p, 4096, PROT_NONE));
    CHECK(!mprotect(p, 4096, PROT_READ | PROT_WRITE));
    CHECK(p[0] == 42);
    int fd = open("/proc/cpuinfo", O_RDONLY);
    CHECK(fd >= 0 && read(fd, p + 4094, 16) == 16 && !close(fd));
    CHECK(!memcmp(p + 4094, "processor", 9));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        if (p[0] != 42 || p[size-1] != 73) _exit(1);
        p[0] = 11;
        p[size-1] = 22;
        _exit(munmap(p, size) != 0);
    }
    reaped(pid);
    CHECK(p[0] == 42 && p[size-1] == 73);
    CHECK(!madvise(p, 4096, MADV_DONTNEED) && p[0] == 0);
    CHECK(!munmap(p, size));
    /* The former VRAM alias is a private amd64-only reservation. Never
       lend its page tables or the fixed memfd overlay to i386 tasks. */
    void *data = (void *)0x7ffe0000u;
    CHECK(mmap((void *)0x7f000000u, 4096, PROT_NONE,
               flags | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED);
    CHECK(mmap(data, 4096, PROT_READ, flags | MAP_FIXED, -1, 0) == MAP_FAILED);
    CHECK(mprotect(data, 4096, PROT_READ) == -1);
    fd = memfd_create("lowvm32", MFD_CLOEXEC);
    CHECK(fd >= 0 && !ftruncate(fd, 4096));
    CHECK(mmap(data, 4096, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED);
    CHECK(!close(fd));
    CHECK(mmap((void *)((2048u << 20) - 4096), 8192, PROT_READ,
               flags | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED);
    CHECK(mmap((void *)((3072u << 20) - 4096), 8192, PROT_READ,
               flags | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED);
    /* A Steam update can reserve several large archives concurrently.
       Only the pages touched by the test should consume physical RAM. */
    size = 768u << 20;
    p = mmap(NULL, size, PROT_READ | PROT_WRITE, flags, -1, 0);
    CHECK(p != MAP_FAILED);
    p[size-1] = 9;
    CHECK(!p[0] && p[size-1] == 9 && !munmap(p, size));
    puts("i386 private 128 MiB mapping and fork, 768 MiB reservation OK");
}

static void segments(void)
{
    int id = syscall(395, IPC_PRIVATE, 4096, 0600);
    CHECK(id >= 0);
    volatile unsigned *data = (void *)syscall(397, id, 0, 0);
    CHECK(data != MAP_FAILED);
    *data = 0x314159;
    const unsigned *other = NULL;
    CHECK(!syscall(117, 21, id, SHM_RDONLY, &other, 0, 0));
    CHECK(other && other != data && *other == *data);
    struct shmid_ds info = {0};
    CHECK(!syscall(396, id, IPC_STAT, &info));
    CHECK(info.shm_segsz == 4096 && info.shm_nattch == 2 && info.shm_cpid == getpid());
    CHECK(info.shm_perm.uid == getuid() && (info.shm_perm.mode & 0777) == 0600);
    CHECK(!syscall(117, 24, id, IPC_RMID, 0, 0, 0));
    CHECK(!syscall(398, data));
    CHECK(!syscall(117, 24, id, IPC_STAT | 0x100, 0, &info, 0));
    CHECK((info.shm_perm.mode & SHM_DEST) && info.shm_nattch == 1 && *other == 0x314159);
    CHECK(!syscall(117, 22, 0, 0, 0, other, 0));
    CHECK(syscall(396, id, IPC_STAT, &info) == -1 && errno == EINVAL);
}

static void semaphores(void)
{
    /* Use both the legacy i386 ipc multiplexer and direct Linux syscalls. */
    int id = syscall(117, 2, IPC_PRIVATE, 2, 0600, 0, 0);
    CHECK(id >= 0);
    unsigned arg = 2;
    CHECK(!syscall(117, 3, id, 0, SETVAL | 0x100, &arg, 0));
    CHECK(syscall(394, id, 0, GETVAL, 0) == 2);
    struct semid_ds state = {0};
    CHECK(!syscall(394, id, 99, IPC_STAT, &state));
    CHECK(state.sem_nsems == 2 && state.sem_perm.uid == getuid() &&
          (state.sem_perm.mode & 0777) == 0600);
    CHECK(syscall(394, id, 0, GETPID, 0) == getpid());
    state.sem_nsems = 0;
    arg = (uintptr_t)&state;
    CHECK(!syscall(117, 3, id, 99, IPC_STAT | 0x100, &arg, 0));
    CHECK(state.sem_nsems == 2);
    struct sembuf ops[] = {{0, -1, 0}, {1, -1, IPC_NOWAIT}};
    CHECK(syscall(117, 1, id, 2, 0, ops, 0) == -1 && errno == EAGAIN);
    CHECK(semctl(id, 0, GETVAL) == 2); /* failed batch rolled back */
    CHECK(!syscall(117, 1, id, 1, 0, ops, 0));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        struct sembuf step = {0, -1, SEM_UNDO};
        _exit(semop(id, &step, 1) || semctl(id, 0, GETVAL) != 0);
    }
    reaped(pid);
    CHECK(semctl(id, 0, GETVAL) == 1);
    CHECK(semctl(id, 0, GETPID) == pid);
    struct sembuf wait = {1, -1, 0};
    int32_t now[2] = {0, 0};
    int64_t delay[2] = {0, 1000000};
    CHECK(syscall(117, 4, id, 1, 0, &wait, now) == -1 && errno == EAGAIN);
    CHECK(syscall(420, id, &wait, 1, delay) == -1 && errno == EAGAIN);
    CHECK(!syscall(394, id, 1, GETNCNT, 0));
    CHECK(!syscall(117, 3, id, 1, GETZCNT | 0x100, &arg, 0));
    CHECK(!semctl(id, 0, IPC_RMID));
    CHECK(semctl(id, 0, GETVAL) == -1 && errno == EINVAL);
    id = syscall(393, IPC_PRIVATE, 2, 0600);
    CHECK(id >= 0);
    unsigned short pair[] = {7, 9}, copy[2] = {0};
    CHECK(!syscall(394, id, 0, SETALL, pair));
    CHECK(!syscall(394, id, 0, GETALL, copy));
    CHECK(copy[0] == 7 && copy[1] == 9);
    CHECK(!syscall(117, 3, id, 0, IPC_RMID, &arg, 0));
}

static void events(void)
{
    int ep = epoll_create(1), fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(ep >= 0 && fd >= 0);
    struct epoll_event watch = { .events = EPOLLIN, .data.u64 = UINT64_C(0x1234567887654321) };
    struct epoll_event out;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &watch));
    CHECK(!epoll_wait(ep, &out, 1, 1));
    eventfd_t n;
    CHECK(!eventfd_write(fd, 7));
    CHECK(epoll_pwait(ep, &out, 1, 2000, NULL) == 1);
    CHECK(out.events == EPOLLIN && out.data.u64 == watch.data.u64);
    CHECK(!eventfd_read(fd, &n) && n == 7);
    CHECK(eventfd_read(fd, &n) == -1 && errno == EAGAIN);
    watch.events = EPOLLOUT;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, fd, &watch));
    CHECK(epoll_wait(ep, &out, 1, 0) == 1 && out.events == EPOLLOUT);
    CHECK(!epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL));
    CHECK(!close(fd) && !close(ep));
}

static void fifo(void)
{
    char path[96];
    snprintf(path, sizeof path, "/tmp/guest/valve32-%d", (int)getpid());
    CHECK(!syscall(297, AT_FDCWD, path, S_IFIFO | 0600, 0));
    CHECK(mkfifo(path, 0600) == -1 && errno == EEXIST);
    struct stat64 st;
    CHECK(!stat64(path, &st) && S_ISFIFO(st.st_mode) && st.st_uid == getuid());
    CHECK(open(path, O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    int rd = open(path, O_RDONLY | O_NONBLOCK);
    struct epoll_event ev = { .events = EPOLLIN };
    CHECK(ep >= 0 && rd >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, rd, &ev));
    CHECK(!epoll_wait(ep, &ev, 1, 0));
    int wr = open(path, O_WRONLY | O_NONBLOCK);
    char c;
    CHECK(wr >= 0 && read(rd, &c, 1) == -1 && errno == EAGAIN);
    CHECK(!unlink(path) && !mkfifo(path, 0600));
    CHECK(write(wr, "A", 1) == 1);
    CHECK(epoll_wait(ep, &ev, 1, 500) == 1 && (ev.events & EPOLLIN));
    CHECK(read(rd, &c, 1) == 1 && c == 'A');
    CHECK(!close(wr));
    CHECK(epoll_wait(ep, &ev, 1, 500) == 1 && (ev.events & EPOLLHUP));
    CHECK(!read(rd, &c, 1) && !close(rd) && !close(ep));
    int both = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    CHECK(both >= 0 && write(both, "B", 1) == 1);
    CHECK(read(both, &c, 1) == 1 && c == 'B' && !close(both));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        wr = open(path, O_WRONLY);
        _exit(wr < 0 || write(wr, "C", 1) != 1);
    }
    rd = open(path, O_RDONLY);
    CHECK(rd >= 0 && read(rd, &c, 1) == 1 && c == 'C');
    reaped(pid);
    CHECK(!close(rd) && !unlink(path));
}

/* Recreate the relative links used by staging directories in an updater.
   Verify the i386 time32 and time64 syscalls against the same inode. */
static void extraction(void)
{
    struct statfs64 info;
    CHECK(!statfs64("/home/guest", &info));
    if (info.f_files != 36864 && info.f_files != 61440) return; /* older Home layout */
    int base = open("/home/guest", O_RDONLY | O_DIRECTORY);
    char stage[64], moved[64];
    snprintf(stage, sizeof stage, "extract-%d", getpid());
    snprintf(moved, sizeof moved, "installed-%d", getpid());
    CHECK(base >= 0 && !mkdirat(base, stage, 0700));
    int dir = openat(base, stage, O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0 && !mkdirat(dir, "lib", 0700));
    int fd = openat(dir, "data", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && write(fd, "ok", 2) == 2);
    CHECK(!syscall(324, fd, 0, 0, 1, 1024, 0)); /* fallocate above 4 GiB */
    struct stat64 large;
    CHECK(!fstat64(fd, &large) && large.st_size == (1LL << 32) + 1024);
    CHECK(!ftruncate(fd, 2));
    struct flock64 high = {.l_type = F_WRLCK, .l_start = 1LL << 32, .l_len = 8};
    CHECK(!syscall(221, fd, 13, &high)); /* F_SETLK64 */
    pid_t parent = getpid(), child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!syscall(221, fd, 12, &high) && high.l_pid == parent);
        CHECK(high.l_type == F_WRLCK && high.l_start == (1LL << 32) && high.l_len == 8);
        struct flock legacy = {.l_type = F_WRLCK};
        CHECK(syscall(55, fd, 5, &legacy) == -1 && errno == EOVERFLOW);
        CHECK(syscall(221, fd, 13, &high) == -1 && errno == EAGAIN);
        _exit(0);
    }
    reaped(child);
    high.l_type = F_UNLCK;
    CHECK(!syscall(221, fd, 13, &high));
    CHECK(!symlinkat("../data", dir, "lib/alias"));
    CHECK(symlinkat("../../../etc", dir, "lib/escape") == -1 && errno == EACCES);
    CHECK(!symlinkat("./lib/alias", dir, "tmp"));
    CHECK(!renameat(dir, "tmp", dir, "latest"));
    CHECK(!renameat(base, stage, base, moved));
    char buf[64];
    CHECK(readlinkat(dir, "lib/alias", buf, sizeof buf) == 7 && !memcmp(buf, "../data", 7));
    int alias = openat(dir, "latest", O_RDONLY);
    CHECK(alias >= 0 && read(alias, buf, 2) == 2 && !memcmp(buf, "ok", 2));
    int32_t t32[4] = {1700000000, 4567, 1700000001, 5678};
    CHECK(!syscall(320, dir, "latest", t32, 0));
    struct stat64 s;
    CHECK(!fstat64(fd, &s) && s.st_mtim.tv_nsec == 5678 && s.st_atim.tv_nsec == 4567);
    int64_t t64[4] = {0, UTIME_OMIT, 4300000000LL, 4321};
    CHECK(!syscall(412, fd, NULL, t64, 0));
    struct statx sx;
    CHECK(!syscall(383, dir, "latest", 0, STATX_BASIC_STATS, &sx));
    CHECK(sx.stx_mtime.tv_sec == t64[2] && sx.stx_mtime.tv_nsec == 4321);
    CHECK(sx.stx_atime.tv_nsec == 4567 && sx.stx_ino == s.st_ino);
    CHECK(!close(fd) && !close(alias));
    /* Moving a link up to the session root cannot grant access beyond it. */
    CHECK(!renameat(dir, "lib/alias", base, stage));
    CHECK(openat(base, stage, O_RDONLY) == -1 && errno == EACCES);
    CHECK(!unlinkat(base, stage, 0));
    CHECK(!unlinkat(dir, "latest", 0) && !unlinkat(dir, "data", 0));
    CHECK(!unlinkat(dir, "lib", AT_REMOVEDIR));
    CHECK(!close(dir) && !unlinkat(base, moved, AT_REMOVEDIR) && !close(base));
}

static void links(void)
{
    char dir[96], alias[96], root[96], data[112], text[128];
    int pid = getpid();
    snprintf(dir, sizeof dir, "/tmp/guest/data-%d", pid);
    snprintf(alias, sizeof alias, "/home/guest/link-%d", pid);
    snprintf(root, sizeof root, "/home/guest/root-%d", pid);
    snprintf(data, sizeof data, "%s/file", alias);
    int home = open("/home/guest", O_RDONLY | O_DIRECTORY);
    CHECK(home >= 0);
    const char *leaf = strrchr(root, '/') + 1;
    CHECK(!mkdir(dir, 0700));
    CHECK(!syscall(83, dir, alias)); /* symlink */
    CHECK(!symlinkat(alias, home, leaf));
    CHECK(symlink(dir, root) == -1 && errno == EEXIST);
    CHECK(readlinkat(home, leaf, text, sizeof text) == (ssize_t)strlen(alias));
    CHECK(!memcmp(text, alias, strlen(alias)));
    CHECK(readlink(alias, text, 4) == 4 && !memcmp(text, "/tmp", 4));
    struct stat64 st;
    CHECK(!lstat64(root, &st) && S_ISLNK(st.st_mode) && st.st_uid == getuid());
    CHECK(st.st_size == (off64_t)strlen(alias));
    CHECK(!stat64(root, &st) && S_ISDIR(st.st_mode));
    uint32_t old[16]; /* Linux i386 stat/lstat */
    CHECK(!syscall(107, root, old) && S_ISLNK(old[2]));
    CHECK(!syscall(106, root, old) && S_ISDIR(old[2]));
    CHECK(open(root, O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP);
    CHECK(open(root, O_CREAT | O_EXCL | O_RDWR, 0600) == -1 && errno == EEXIST);
    CHECK(!chdir(root) && getcwd(text, sizeof text) && !strcmp(text, dir));
    int fd = open(data, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "ok", 2) == 2);
    int other = open("file", O_RDONLY);
    CHECK(other >= 0 && read(other, text, 2) == 2 && !memcmp(text, "ok", 2));
    CHECK(!flock(fd, LOCK_EX | LOCK_NB));
    CHECK(flock(other, LOCK_EX | LOCK_NB) == -1 && errno == EAGAIN);
    CHECK(!close(fd) && !flock(other, LOCK_EX | LOCK_NB) && !close(other));
    CHECK(!unlink("file"));
    snprintf(text, sizeof text, "%s/pipe", root);
    CHECK(!syscall(297, AT_FDCWD, text, S_IFIFO | 0600, 0));
    CHECK(!stat64("pipe", &st) && S_ISFIFO(st.st_mode) && !unlink("pipe"));
    CHECK(!chdir("/home/guest"));
    snprintf(text, sizeof text, "%s/../../etc", root);
    CHECK(chdir(text) == -1 && errno == EACCES);
    CHECK(!unlink(alias) && !stat64(dir, &st) && S_ISDIR(st.st_mode));
    CHECK(stat64(root, &st) == -1 && errno == ENOENT); /* now dangling */
    CHECK(symlink("/etc", alias) == -1 && errno == EACCES);
    CHECK(symlink("/tmp/guest/../other", alias) == -1 && errno == EACCES);
    CHECK(symlink(dir, "/tmp/valve32-link") == -1 && errno == EACCES);
    CHECK(!symlink(root, alias));
    CHECK(stat64(root, &st) == -1 && errno == ELOOP);
    CHECK(!unlinkat(home, leaf, 0) && !unlink(alias));
    CHECK(!close(home) && !rmdir(dir));
}

#include "file_advice.inc"
#include "packet_pipe.inc"
#include "large_shared.inc"

int main(void)
{
    packet_pipe();
    large_shared();
    file_advice();
    CHECK(getuid() == 1000);
    CHECK(!getpriority(PRIO_PROCESS, 0));
    CHECK(setpriority(PRIO_PROCESS, 1, 10) == -1 && errno == EPERM);
    CHECK(!setpriority(PRIO_PROCESS, 0, 1));
    CHECK(getpriority(PRIO_PROCESS, getpid()) == 1);
    CHECK(setpriority(PRIO_PROCESS, 0, 0) == -1 && errno == EACCES);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(getpriority(PRIO_PROCESS, 0) == 1);
        CHECK(!setpriority(PRIO_PROCESS, 0, 19));
        CHECK(getpriority(PRIO_PROCESS, getpid()) == 19);
        _exit(0);
    }
    reaped(child);
    CHECK(getpriority(PRIO_PROCESS, 0) == 1);
    cpuinfo();
    large_private();
    segments();
    semaphores();
    sem_waiters();
    events();
    fifo();
    links();
    extraction();
    puts("valve32 OK");
    return 0;
}
