/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <sys/select.h>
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

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "resources line %d: %s errno %d\n", __LINE__, #expr, errno); \
    exit(1); } } while (0)

static void shared(void)
{
    int key = 142357;
    int id = shmget(key, 1024, IPC_CREAT | IPC_EXCL | 0600);
    CHECK(id >= 0);
    CHECK(shmget(key, 0, 0) == id);
    int sem = semget(key, 1, IPC_CREAT | IPC_EXCL | 0600);
    CHECK(sem >= 0 && semctl(sem, 0, SETVAL, 1) == 0);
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
    CHECK(shmdt(p) == 0 && semctl(sem, 0, IPC_RMID) == 0);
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
    char c;
    CHECK(read(control[0], &c, 1) == 1 && c == '!');
    fork_bash(75);
    return NULL;
}

static void fork_threads(void)
{
    pthread_t thread;
    CHECK(pipe(control) == 0);
    CHECK(pthread_create(&thread, NULL, worker, NULL) == 0);
    fork_bash(54);
    CHECK(write(control[1], "!", 1) == 1);
    CHECK(pthread_join(thread, NULL) == 0);
    close(control[0]);
    close(control[1]);
    puts("Bash exec from group leader and worker passed.");
}

int main(void)
{
    shared();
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
    CHECK(total >= (3UL << 30));
    /* Populate more than the low-memory-only pool. Verify data after
       crossing into high physical memory, plus a sparse high virtual page. */
    size_t range = 6UL << 30, populated = 1600UL << 20;
    volatile uint32_t *p = mmap(NULL, range, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    p[range / 4 - 1] = 100;
    for (size_t i = 0; i < populated / 4; i += 1024) p[i] = i / 1024 + 1;
    for (size_t i = 0; i < populated / 4; i += 1024) CHECK(p[i] == i / 1024 + 1);
    CHECK(p[range / 4 - 1] == 100);
    CHECK(!munmap((void *)p, range));
    puts("High RAM readback and sparse 6 GiB mapping passed.");
    return 0;
}
