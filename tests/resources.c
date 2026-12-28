/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <pthread.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "resources line %d: %s errno %d\n", __LINE__, #expr, errno); \
    exit(1); } } while (0)

#include "loopback.inc"
#include "sem_wait.inc"

static long clock_ms(clockid_t id)
{
    struct timespec t;
    CHECK(!clock_gettime(id, &t) && t.tv_sec >= 0 && t.tv_nsec >= 0 &&
          t.tv_nsec < 1000000000L);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void *cpu_worker(void *arg)
{
    clockid_t id;
    CHECK(!pthread_getcpuclockid(pthread_self(), &id));
    long begin = clock_ms(id), limit = clock_ms(CLOCK_MONOTONIC) + 5000;
    while (clock_ms(CLOCK_THREAD_CPUTIME_ID) - begin < 18) {
        for (volatile int n = 0; n < 8000; ++n) {}
        CHECK(clock_ms(CLOCK_MONOTONIC) < limit);
    }
    *(long *)arg = clock_ms(id) - begin;
    return NULL;
}

static void cpu_clocks(void)
{
    struct timespec res;
    clockid_t id;
    CHECK(!clock_getres(CLOCK_THREAD_CPUTIME_ID, &res) && !res.tv_sec && res.tv_nsec > 0);
    CHECK(!clock_getcpuclockid(getpid(), &id));
    long start = clock_ms(id);
    long self = clock_ms(CLOCK_THREAD_CPUTIME_ID), work = 0;
    pthread_t tid;
    CHECK(!pthread_create(&tid, NULL, cpu_worker, &work));
    CHECK(!pthread_join(tid, NULL) && work >= 18);
    /* The worker is gone but its CPU time must remain in the process. */
    long parent = clock_ms(CLOCK_THREAD_CPUTIME_ID) - self;
    CHECK(clock_ms(CLOCK_PROCESS_CPUTIME_ID) - start >= parent + work);
    CHECK(clock_gettime(-1, &res) == -1 && errno == EINVAL);
    puts("guest thread and process CPU clocks OK");
}

struct background {
    atomic_int started, count, done;
};

static void *background_worker(void *arg)
{
    struct background *w = arg;
    pid_t tid = syscall(SYS_gettid);
    CHECK(tid != getpid() && !getpriority(PRIO_PROCESS, 0));
    CHECK(!setpriority(PRIO_PROCESS, 0, 40));
    CHECK(getpriority(PRIO_PROCESS, tid) == 19);
    CHECK(syscall(SYS_getpriority, PRIO_PROCESS, 0) == 1);
    CHECK(getpriority(PRIO_PROCESS, getpid()) == 0);
    atomic_store(&w->started, tid);
    while (!atomic_load(&w->done)) {
        atomic_fetch_add(&w->count, 1);
        CHECK(!sched_yield());
    }
    return NULL;
}

static void priorities(void)
{
    struct background w = {0};
    pthread_t thread;
    CHECK(!getpriority(PRIO_PROCESS, 0));
    CHECK(getpriority(99, 0) == -1 && errno == EINVAL);
    CHECK(getpriority(PRIO_PROCESS, 1234567) == -1 && errno == ESRCH);
    CHECK(!pthread_create(&thread, NULL, background_worker, &w));
    while (!atomic_load(&w.started)) CHECK(!sched_yield());
    CHECK(getpriority(PRIO_PROCESS, atomic_load(&w.started)) == 19);
    CHECK(getpriority(PRIO_PGRP, 0) == 0);
    int before = atomic_load(&w.count);
    for (int i = 0; i < 400; ++i) CHECK(!sched_yield());
    int turns = atomic_load(&w.count) - before;
    /* Check actual dispatch preference without depending on host speed. */
    CHECK(turns > 0 && turns < 100);
    atomic_store(&w.done, 1);
    CHECK(!pthread_join(thread, NULL));
    CHECK(getpriority(PRIO_PROCESS, atomic_load(&w.started)) == -1 && errno == ESRCH);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setpriority(PRIO_PROCESS, 0, -40));
        CHECK(getpriority(PRIO_PROCESS, 0) == -20);
        CHECK(syscall(SYS_getpriority, PRIO_PROCESS, 0) == 40);
        CHECK(!setpriority(PRIO_PROCESS, getpid(), 0));
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status);
    puts("guest foreground and background thread priorities OK");
}

static void shared(void)
{
    int key = 142357;
    int id = shmget(key, 1024, IPC_CREAT | IPC_EXCL | 0600);
    CHECK(id >= 0);
    CHECK(shmget(key, 0, 0) == id);
    int sem = semget(key, 1, IPC_CREAT | IPC_EXCL | 0600);
    struct { struct semid_ds info; unsigned long check; } metadata = {.check = 42};
    CHECK(sem >= 0 && semctl(sem, 0, GETPID) == 0);
    CHECK(semget(key, 1, IPC_CREAT | IPC_EXCL | 0600) == -1 && errno == EEXIST);
    CHECK(semget(key, 0, 0) == sem);
    CHECK(semctl(sem, 99, IPC_STAT, &metadata.info) == 0 && metadata.check == 42);
    CHECK(metadata.info.sem_perm.__key == key && metadata.info.sem_nsems == 1 &&
          !metadata.info.sem_otime && metadata.info.sem_perm.uid == getuid() &&
          (metadata.info.sem_perm.mode & 0777) == 0600);
    CHECK(semctl(sem, 0, IPC_STAT, (void *)1) == -1 && errno == EFAULT);
    CHECK(semctl(sem, 0, SETVAL, 1) == 0 && semctl(sem, 0, GETPID) == getpid());
    struct timespec zero = {0};
    struct sembuf blocked = {0, -2, 0};
    CHECK(semtimedop(sem, &blocked, 1, &zero) == -1 && errno == EAGAIN);
    CHECK(!semctl(sem, 0, GETNCNT) && !semctl(sem, 0, GETZCNT));
    CHECK(!semctl(sem, 0, IPC_STAT, &metadata.info) && !metadata.info.sem_otime);
    int *p = shmat(id, NULL, 0);
    CHECK(p != (void *)-1 && *p == 0);
    *p = 13;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        struct sembuf lock = {0, -1, SEM_UNDO};
        CHECK(semop(sem, &lock, 1) == 0);
        int *q = shmat(id, NULL, 0);
        CHECK(q != (void *)-1 && *q == 13);
        *q = 42;
        CHECK(shmdt(q) == 0);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(*p == 42 && semctl(sem, 0, GETVAL) == 1);
    struct shmid_ds st;
    CHECK(shmctl(id, IPC_STAT, &st) == 0 && st.shm_segsz == 1024 && st.shm_nattch == 1);
    CHECK(shmctl(id, IPC_RMID, NULL) == 0 && *p == 42);
    CHECK(semctl(sem, 0, GETPID) == pid);
    CHECK(!semctl(sem, 0, IPC_STAT, &metadata.info) && metadata.info.sem_otime && metadata.check == 42);
    CHECK(shmget(key, 0, 0) == -1 && errno == ENOENT);
    int replacement = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
    CHECK(replacement >= 0 && replacement != id);
    CHECK(!shmctl(id, IPC_STAT, &st) && (st.shm_perm.mode & SHM_DEST) &&
          st.shm_perm.__key == IPC_PRIVATE && st.shm_nattch == 1);
    const int *late = shmat(id, NULL, SHM_RDONLY);
    CHECK(late != (void *)-1 && *late == 42);
    CHECK(!shmctl(id, IPC_STAT, &st) && st.shm_nattch == 2);
    CHECK(!shmdt(p) && *late == 42 && !shmdt(late));
    CHECK(!shmctl(replacement, IPC_RMID, NULL));
    int mem = memfd_create("independent-ipc", MFD_CLOEXEC);
    CHECK(mem >= 0 && !ftruncate(mem, 4096));
    void *view = mmap(NULL, 4096, PROT_READ, MAP_SHARED, mem, 0);
    CHECK(view != MAP_FAILED && shmdt(view) == -1 && errno == EINVAL);
    CHECK(shmctl(id, IPC_STAT, &st) == -1 && errno == EINVAL);
    CHECK(!munmap(view, 4096) && !close(mem));
    CHECK(semctl(sem, 0, IPC_RMID) == 0);
    puts("SysV segment, semaphore and exit undo passed.");
}

static _Thread_local int marker;
static int control[2];

static void fork_bash(int tag)
{
    marker = tag;
    pid_t parent = getpid();
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        if (marker != tag || getppid() != parent) _exit(33);
        marker = 0;
        execl("/bin/bash", "bash", "-c", "exit 42", (char *)NULL);
        _exit(127);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 42 && marker == tag);
}

static void *worker(void *unused)
{
    (void)unused;
    struct sched_param p = {0};
    CHECK(sched_getscheduler(0) == SCHED_OTHER && sched_setparam(0, &p) == 0);
    p.sched_priority = 1;
    CHECK(sched_setscheduler(0, SCHED_OTHER, &p) == -1 && errno == EINVAL);
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    CPU_SET(0, &cpus);
    CHECK(sched_setaffinity(0, sizeof cpus, &cpus) == 0);
    CPU_CLR(0, &cpus);
    CHECK(sched_setaffinity(0, sizeof cpus, &cpus) == -1 && errno == EINVAL);
    char c;
    CHECK(read(control[0], &c, 1) == 1 && c == '!');
    fork_bash(75);
    return NULL;
}

static void fork_threads(void)
{
    pthread_t thread;
    CHECK(pipe(control) == 0);
    pthread_attr_t attr;
    CHECK(pthread_attr_init(&attr) == 0);
    CHECK(pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) == 0);
    CHECK(pthread_attr_setschedpolicy(&attr, SCHED_OTHER) == 0);
    CHECK(pthread_create(&thread, &attr, worker, NULL) == 0);
    CHECK(pthread_attr_destroy(&attr) == 0);
    fork_bash(54);
    CHECK(write(control[1], "!", 1) == 1);
    CHECK(pthread_join(thread, NULL) == 0);
    close(control[0]);
    close(control[1]);
    puts("Bash exec from group leader and worker passed.");
}

static void desktop_channels(void)
{
    /* Multiple Qt helpers plus their startup and exit notification pipes. */
    int pipes[48][2], sockets[24][2], polls[16];
    for (int i = 0; i < 16; ++i) CHECK((polls[i] = epoll_create1(EPOLL_CLOEXEC)) >= 0);
    for (int i = 0; i < 48; ++i) CHECK(pipe(pipes[i]) == 0);
    for (int i = 0; i < 24; ++i) CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets[i]) == 0);
    for (int i = 0; i < 72; ++i) {
        struct epoll_event ev = { .events = EPOLLIN, .data.u64 = i };
        CHECK(epoll_ctl(polls[15], EPOLL_CTL_ADD, i < 48 ? pipes[i][0] : sockets[i-48][0], &ev) == 0);
    }
    CHECK(write(sockets[23][1], "x", 1) == 1);
    struct epoll_event ev;
    CHECK(epoll_wait(polls[15], &ev, 1, 200) == 1 && ev.data.u64 == 71);
    for (int i = 0; i < 48; ++i) { close(pipes[i][0]); close(pipes[i][1]); }
    for (int i = 0; i < 24; ++i) { close(sockets[i][0]); close(sockets[i][1]); }
    CHECK(epoll_wait(polls[15], &ev, 1, 0) == 0);
    for (int i = 0; i < 16; ++i) close(polls[i]);
    puts("Desktop pipe, socket and epoll capacity passed.");
}

static size_t meminfo_total(void)
{
    int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    char text[512];
    size_t used = 0;
    for (;;) {
        CHECK(used + 19 < sizeof text);
        ssize_t n = read(fd, text + used, 19);
        CHECK(n >= 0);
        if (!n) break;
        used += n;
    }
    text[used] = 0;
    CHECK(!close(fd));
    CHECK(!strncmp(text, "MemTotal:", 9) && strstr(text, "\nMemFree:") &&
          strstr(text, "\nMemAvailable:") && strstr(text, "\nShmem:"));
    return strtoul(text + 9, NULL, 10) << 10;
}

#include "file_advice.inc"
#include "packet_pipe.inc"
#include "large_shared.inc"

int main(int argc, char **argv)
{
    packet_pipe();
    large_shared();
    file_advice();
    cpu_clocks();
    priorities();
    desktop_channels();
    shared();
    sem_waiters();
    local_udp();
    local_tcp();
    fork_threads();
    int pfd[2];
    CHECK(pipe(pfd) == 0 && dup2(pfd[0], 511) == 511);
    CHECK(write(pfd[1], "!", 1) == 1);
    struct pollfd watch[512];
    for (int i = 0; i < 512; ++i) watch[i] = (struct pollfd){-1, 0, 0};
    watch[511] = (struct pollfd){511, POLLIN, 0};
    CHECK(poll(watch, 512, 0) == 1 && (watch[511].revents & POLLIN));
    fd_set readers;
    FD_ZERO(&readers);
    FD_SET(511, &readers);
    struct timeval zero = {0};
    CHECK(select(512, &readers, NULL, NULL, &zero) == 1 && FD_ISSET(511, &readers));
    close(511);
    close(pfd[0]);
    close(pfd[1]);
    struct sysinfo info;
    CHECK(sysinfo(&info) == 0);
    size_t total = info.totalram * info.mem_unit;
    printf("Usable application pool: %zu MiB\n", total >> 20);
    size_t configured = argc == 2 ? strtoul(argv[1], NULL, 10) : 6144;
    CHECK(configured >= 3072 && configured <= 16384);
    CHECK(total == meminfo_total());
    if (argc == 2) CHECK(total <= (configured << 20));
    /* On the default 8 GiB machine this requires at least 5 GiB of actual
       usable frames. A truncated 32-bit physical count cannot pass. */
    CHECK(total >= ((configured - 3072) << 20));
    CHECK(info.mem_unit == 1 && info.freeram <= total && info.procs > 0);
    size_t before = info.freeram;
    /* Populate more than the low-memory-only pool. Verify data after
       crossing into high physical memory, plus a sparse high virtual page. */
    size_t range = 6UL << 30, populated = (configured < 6144 ? 512UL : 1600UL) << 20;
    volatile uint32_t *p = mmap(NULL, range, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    p[range / 4 - 1] = 100;
    for (size_t i = 0; i < populated / 4; i += 1024) p[i] = i / 1024 + 1;
    for (size_t i = 0; i < populated / 4; i += 1024) CHECK(p[i] == i / 1024 + 1);
    CHECK(p[range / 4 - 1] == 100);
    CHECK(!sysinfo(&info) && info.totalram == total && info.freeram + populated <= before + (16UL << 20));
    size_t committed = info.freeram;
    CHECK(!munmap((void *)p, range));
    CHECK(!sysinfo(&info) && info.freeram + (16UL << 20) >= committed + populated);
    puts("High RAM readback and sparse 6 GiB mapping passed.");
    return 0;
}
