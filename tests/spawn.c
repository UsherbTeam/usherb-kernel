/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise glibc's real clone3 -> clone fallback inside the native VM.
   Install this executable as /usr/bin/spawntest so it can also exec itself. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "spawntest FAIL line %d: %s (errno %d)\n", \
            __LINE__, #test, errno); \
    _exit(1); \
} } while (0)
#define SELF "/usr/bin/spawntest"
#define FLAGS (CLONE_VM | CLONE_VFORK | SIGCHLD)
static _Thread_local int tag = 7;
static volatile sig_atomic_t caught;
static int ready[2], gate[2];
static atomic_int entered, returned;

static void handler(int sig)
{
    if (sig == SIGCHLD) ++caught;
}

/* This child runs on a separate stack before exec. A thread in its parent
   must see the write, and the calling thread must not return until exit. */
static int held_child(void *arg)
{
    char c;
    (void)arg;
    if (tag != 42 || close(ready[0])) return 81;
    atomic_store(&entered, getpid());
    if (write(ready[1], "r", 1) != 1) return 82;
    if (read(gate[0], &c, 1) != 1 || c != 'g') return 83;
    return 17;
}

static void *spawn_thread(void *arg)
{
    CHECK(tag == 7);
    tag = 42;
    pid_t pid = clone(held_child, arg, FLAGS, NULL);
    atomic_store(&returned, 1);
    CHECK(pid > 0 && pid == atomic_load(&entered) && tag == 42);
    return NULL;
}

static void test_hold(int terminate)
{
    size_t size = 65536;
    void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(stack != MAP_FAILED);
    CHECK(pipe(ready) == 0 && pipe(gate) == 0);
    entered = returned = 0;
    pthread_t caller;
    CHECK(!pthread_create(&caller, NULL, spawn_thread, (char *)stack + size));
    char c;
    CHECK(read(ready[0], &c, 1) == 1 && c == 'r');
    pid_t pid = atomic_load(&entered);
    CHECK(pid > 1 && !atomic_load(&returned) && tag == 7);
    CHECK(fcntl(ready[0], F_GETFD) >= 0);
    if (terminate) CHECK(kill(pid, SIGKILL) == 0);
    else CHECK(write(gate[1], "g", 1) == 1);
    CHECK(!pthread_join(caller, NULL) && atomic_load(&returned));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (terminate) CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    else CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 17);
    CHECK(!munmap(stack, size));
    close(ready[0]); close(ready[1]);
    close(gate[0]); close(gate[1]);
}

static int exec_child(const char *token)
{
    sigset_t set;
    struct sigaction action;
    CHECK(tag == 7);
    CHECK(!sigprocmask(SIG_SETMASK, NULL, &set));
    CHECK(sigismember(&set, SIGUSR2) && !sigismember(&set, SIGCHLD));
    CHECK(!sigaction(SIGUSR1, NULL, &action) && action.sa_handler == SIG_DFL);
    CHECK(write(STDOUT_FILENO, token, 1) == 1);
    return 31;
}

static void *exercise(void *arg)
{
    char *token = arg;
    char *argv[] = { "spawntest", "child", token, NULL };
    int original = tag = *token;
    for (int i = 0; i < 2; ++i) {
        pid_t pid;
        CHECK(posix_spawn(&pid, "/usr/bin/spawn-missing", NULL, NULL,
                          argv, environ) == ENOENT);
        posix_spawn_file_actions_t files;
        CHECK(!posix_spawn_file_actions_init(&files));
        CHECK(!posix_spawn_file_actions_addopen(&files, 0, "/spawn-no-file", O_RDONLY, 0));
        CHECK(posix_spawn(&pid, SELF, &files, NULL, argv, environ) == ENOENT);
        CHECK(!posix_spawn_file_actions_destroy(&files));

        int fds[2];
        CHECK(pipe2(fds, O_CLOEXEC) == 0);
        CHECK(!posix_spawn_file_actions_init(&files));
        CHECK(!posix_spawn_file_actions_addclose(&files, fds[0]));
        CHECK(!posix_spawn_file_actions_adddup2(&files, fds[1], STDOUT_FILENO));
        CHECK(!posix_spawn_file_actions_addclose(&files, fds[1]));
        posix_spawnattr_t attr;
        sigset_t set;
        CHECK(!posix_spawnattr_init(&attr));
        sigemptyset(&set);
        sigaddset(&set, SIGUSR1);
        CHECK(!posix_spawnattr_setsigdefault(&attr, &set));
        sigemptyset(&set);
        sigaddset(&set, SIGUSR2);
        CHECK(!posix_spawnattr_setsigmask(&attr, &set));
        CHECK(!posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK));
        int rc = i ? posix_spawnp(&pid, "spawntest", &files, &attr, argv, environ)
                   : posix_spawn(&pid, SELF, &files, &attr, argv, environ);
        CHECK(!rc && pid > 1);
        CHECK(!posix_spawnattr_destroy(&attr));
        CHECK(!posix_spawn_file_actions_destroy(&files));
        CHECK(fcntl(fds[1], F_GETFD) == FD_CLOEXEC && !close(fds[1]));
        char c;
        CHECK(read(fds[0], &c, 1) == 1 && c == *token);
        CHECK(!close(fds[0]));
        int status;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 31 && tag == original);
        struct sigaction action;
        CHECK(!sigaction(SIGUSR1, NULL, &action) && action.sa_handler == SIG_IGN);
        CHECK(!sigprocmask(SIG_SETMASK, NULL, &set));
        CHECK(sigismember(&set, SIGCHLD) && !sigismember(&set, SIGUSR2));
    }
    return NULL;
}

static int isolated(void *arg)
{
    return *(int *)arg == getpid() ? 37 : 38;
}

static void test_separate_stack(void)
{
    static unsigned char stack[65536] __attribute__((aligned(16)));
    int parent = -1, child = -1, status;
    int flags = SIGCHLD | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID;
    int pid = clone(isolated, stack + sizeof stack, flags, &child, &parent, NULL, &child);
    CHECK(pid > 0 && parent == pid && child == -1);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 37);
    CHECK(syscall(SYS_clone, SIGCHLD, 1UL, 0, 0, 0) == -1 && errno == EFAULT);
    CHECK(syscall(SYS_clone, SIGCHLD | CLONE_PARENT_SETTID, 0, 1UL, 0, 0) == -1 && errno == EFAULT);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "child")) return exec_child(argv[2]);
    CHECK(!setenv("PATH", "/usr/bin:/bin", 1));
    CHECK(signal(SIGUSR1, SIG_IGN) != SIG_ERR);
    CHECK(signal(SIGCHLD, handler) != SIG_ERR);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    CHECK(!sigprocmask(SIG_BLOCK, &mask, NULL));
    CHECK(syscall(SYS_clone, FLAGS, 1UL, 0, 0, 0) == -1 && errno == EFAULT);
    test_separate_stack();
    test_hold(0);
    test_hold(1);
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, exercise, "A"));
    exercise("B");
    CHECK(!pthread_join(thread, NULL));
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    CHECK(!caught && !sigprocmask(SIG_UNBLOCK, &mask, NULL) && caught == 1);
    puts("spawntest OK");
    return 0;
}
