/* SPDX-License-Identifier: GPL-2.0-only */
/* Linux userspace exerciser. Run as an ordinary desktop process. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "signalfd failed line %d: %s errno=%d\n", __LINE__, #test, errno); \
    return 1; } } while (0)
_Static_assert(sizeof(struct signalfd_siginfo) == 128, "Linux wire size");

#ifdef __x86_64__
static volatile sig_atomic_t caught;
static void handle(int sig) { caught = sig; }

/* Linux ppoll/pselect and the Chromium zygote's blocked SIGCHLD. */
static int masked_waits(void)
{
    sigset_t saved, block, pass, actual;
    struct sigaction action = {.sa_handler = handle, .sa_flags = SA_RESTART}, old;
    CHECK(!sigemptyset(&action.sa_mask));
    CHECK(!sigaction(SIGCHLD, &action, &old));
    CHECK(!sigemptyset(&block) && !sigaddset(&block, SIGCHLD));
    CHECK(!sigprocmask(SIG_BLOCK, &block, &saved));
    CHECK(!sigprocmask(SIG_SETMASK, NULL, &pass) && !sigdelset(&pass, SIGCHLD));
    int pair[2], status;
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair));
    struct pollfd p = {.fd = pair[0], .events = POLLIN};
    struct timespec zero = {0}, limit = {2,0};
    CHECK(syscall(SYS_ppoll, &p, 1, &zero, &pass, 4) < 0 && errno == EINVAL);
    CHECK(syscall(SYS_ppoll, &p, 1, &zero, (void *)1, 8) < 0 && errno == EFAULT);
    CHECK(!ppoll(&p, 1, &zero, &pass));
    CHECK(!sigprocmask(SIG_SETMASK, NULL, &actual) && sigismember(&actual, SIGCHLD));
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev = {.events = EPOLLIN};
    CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, pair[0], &ev));
    for (int i = 0; i < 4; ++i) {
        caught = 0;
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            usleep(30000);
            _exit(42);
        }
        int rc;
        if (!i) rc = ppoll(&p, 1, &limit, &pass);
        else if (i == 1) rc = pselect(0, NULL, NULL, NULL, &limit, &pass);
        else if (i == 2) rc = epoll_pwait(ep, &ev, 1, 2000, &pass);
        else rc = sigsuspend(&pass);
        CHECK(rc == -1 && errno == EINTR && caught == SIGCHLD);
        CHECK(!sigprocmask(SIG_SETMASK, NULL, &actual) && sigismember(&actual, SIGCHLD));
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 42);
    }
    CHECK(write(pair[1], "B", 1) == 1);
    CHECK(ppoll(&p, 1, NULL, &pass) == 1 && (p.revents & POLLIN));
    CHECK(!sigprocmask(SIG_SETMASK, NULL, &actual) && sigismember(&actual, SIGCHLD));
    CHECK(!close(ep) && !close(pair[0]) && !close(pair[1]));
    CHECK(!sigaction(SIGCHLD, &old, NULL) && !sigprocmask(SIG_SETMASK, &saved, NULL));
    caught = 0;
    puts("guest masked ppoll, pselect, epoll_pwait and sigsuspend OK");
    return 0;
}
#endif

int main(void)
{
    sigset_t watch, old, all, pending, one;
    struct signalfd_siginfo rec[2];
    struct sigaction action = { .sa_handler = SIG_DFL };
    CHECK(!sigemptyset(&action.sa_mask));
    const int signals[] = {SIGHUP, SIGINT, SIGTERM, SIGUSR1, SIGUSR2, SIGCHLD, SIGRTMIN};
    CHECK(!sigemptyset(&watch) && !sigemptyset(&all));
    for (unsigned i = 0; i < sizeof signals / sizeof signals[0]; ++i) {
        CHECK(!sigaction(signals[i], &action, NULL));
        if (i < 3) CHECK(!sigaddset(&watch, signals[i]));
        CHECK(!sigaddset(&all, signals[i]));
    }

    /* Steam's launcher service creates the fd before blocking its set. */
    int fd = signalfd(-1, &watch, SFD_NONBLOCK | SFD_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(!sigprocmask(SIG_BLOCK, &all, &old));
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC && (fcntl(fd, F_GETFL) & O_NONBLOCK));
    CHECK(syscall(SYS_signalfd4, -1, &watch, 4, 0) < 0 && errno == EINVAL);
    CHECK(syscall(SYS_signalfd4, -1, &watch, 8, 1) < 0 && errno == EINVAL);
    CHECK(syscall(SYS_signalfd4, -2, &watch, 8, 0) < 0 && errno == EBADF);
    CHECK(syscall(SYS_signalfd4, fd, (void *)1, 8, 0) < 0 && errno == EFAULT);
    CHECK(read(fd, rec, sizeof *rec - 1) < 0 && errno == EINVAL);
    CHECK(read(fd, rec, sizeof rec) < 0 && errno == EAGAIN);
    CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE);
    int alias = dup(fd), ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(alias >= 0 && ep >= 0);
    CHECK(signalfd(ep, &watch, 0) == -1 && errno == EINVAL);
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.u64 = 123};
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event));
    struct pollfd pollfd = {fd, POLLIN | POLLOUT, 0};
    CHECK(!poll(&pollfd, 1, 0) && !epoll_wait(ep, &event, 1, 0));

    pid_t pid = getpid();
    CHECK(!kill(pid, SIGHUP) && !kill(pid, SIGHUP));
    CHECK(!sigpending(&pending) && sigismember(&pending, SIGHUP) == 1);
    CHECK(poll(&pollfd, 1, 0) == 1 && pollfd.revents == POLLIN);
    CHECK(epoll_wait(ep, &event, 1, 0) == 1 && event.events == EPOLLIN && event.data.u64 == 123);
    CHECK(!epoll_wait(ep, &event, 1, 0));
    CHECK(syscall(SYS_read, fd, (void *)1, sizeof *rec) < 0 && errno == EFAULT);
    struct iovec vec[] = {{rec, 17}, {(char *)rec + 17, sizeof *rec - 17}};
    CHECK(readv(alias, vec, 2) == sizeof *rec);
    CHECK(rec[0].ssi_signo == SIGHUP && rec[0].ssi_pid == (unsigned)pid &&
          rec[0].ssi_uid == getuid() && rec[0].ssi_code == SI_USER);
    CHECK(read(fd, rec, sizeof rec) < 0 && errno == EAGAIN);
    CHECK(!sigpending(&pending) && sigismember(&pending, SIGHUP) == 0);
    CHECK(!kill(pid, SIGTERM) && !kill(pid, SIGINT));
    CHECK(epoll_wait(ep, &event, 1, 0) == 1);
    CHECK(read(fd, rec, sizeof rec) == sizeof rec);
    CHECK(rec[0].ssi_signo == SIGINT && rec[1].ssi_signo == SIGTERM);

    /* A mask update is shared by dup and never alters creation flags. */
    CHECK(!syscall(SYS_tgkill, pid, syscall(SYS_gettid), SIGUSR1));
    CHECK(!poll(&pollfd, 1, 0));
    CHECK(syscall(SYS_signalfd, alias, &all, 8) == alias);
    CHECK((fcntl(fd, F_GETFL) & O_NONBLOCK) && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(epoll_wait(ep, &event, 1, 0) == 1 && read(fd, rec, sizeof rec) == sizeof *rec);
    CHECK(rec[0].ssi_signo == SIGUSR1 && rec[0].ssi_code == SI_TKILL &&
          rec[0].ssi_pid == (unsigned)pid);
    CHECK(!kill(pid, SIGRTMIN) && !kill(pid, SIGRTMIN));
    CHECK(read(alias, rec, sizeof rec) == sizeof rec);
    CHECK(rec[0].ssi_signo == (unsigned)SIGRTMIN && rec[1].ssi_signo == (unsigned)SIGRTMIN);

    /* A change to SIG_IGN discards earlier pending instances. */
    CHECK(!kill(pid, SIGUSR1));
    action.sa_handler = SIG_IGN;
    CHECK(!sigaction(SIGUSR1, &action, NULL));
    CHECK(!poll(&pollfd, 1, 0) && !sigpending(&pending) &&
          sigismember(&pending, SIGUSR1) == 0);
    action.sa_handler = SIG_DFL;
    CHECK(!sigaction(SIGUSR1, &action, NULL));

    /* Fork inherits the descriptor, never the parent's pending signals.
     * Reading a child report must not reap the child or change wait status. */
    CHECK(!kill(pid, SIGUSR2));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) _exit(read(fd, rec, sizeof rec) == -1 && errno == EAGAIN ? 37 : 1);
    CHECK(read(fd, rec, sizeof *rec) == sizeof *rec && rec[0].ssi_signo == SIGUSR2);
    CHECK(poll(&pollfd, 1, 5000) == 1);
    CHECK(read(fd, rec, sizeof rec) == sizeof *rec);
    CHECK(rec[0].ssi_signo == SIGCHLD && rec[0].ssi_code == CLD_EXITED &&
          rec[0].ssi_pid == (unsigned)child && rec[0].ssi_status == 37);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 37);
    CHECK(!close(fd) && !close(alias) && !close(ep));
    CHECK(!sigemptyset(&one) && !sigaddset(&one, SIGTERM));
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (kill(getpid(), SIGTERM)) _exit(2);
        sigprocmask(SIG_UNBLOCK, &one, NULL);
        _exit(3);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);

#ifdef __x86_64__
    CHECK(!masked_waits());
    /* Closing a descriptor must not swallow a blocked signal. */
    action.sa_handler = handle;
    CHECK(!sigaction(SIGUSR1, &action, NULL));
    CHECK(!sigemptyset(&one) && !sigaddset(&one, SIGUSR1));
    fd = signalfd(-1, &one, SFD_NONBLOCK);
    CHECK(fd >= 0 && !kill(pid, SIGUSR1) && !close(fd) && !caught);
    CHECK(!sigprocmask(SIG_UNBLOCK, &one, NULL) && caught == SIGUSR1);
    /* Unlike the blocked descriptor route, a handled SIGTERM must
       interrupt a live child and run in its own address space. */
    int ready[2];
    CHECK(!pipe(ready));
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(ready[0]);
        caught = 0;
        if (sigaction(SIGTERM, &action, NULL) || sigemptyset(&one) ||
            sigaddset(&one, SIGTERM) || sigprocmask(SIG_UNBLOCK, &one, NULL) ||
            write(ready[1], "r", 1) != 1) _exit(4);
        for (int i = 0; i < 80 && !caught; ++i) usleep(25000);
        _exit(caught == SIGTERM ? 42 : 5);
    }
    char ready_byte;
    CHECK(!close(ready[1]) && read(ready[0], &ready_byte, 1) == 1 && !close(ready[0]));
    CHECK(!kill(child, SIGTERM));
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 42);
    puts("guest directed termination handler OK");
#endif
    CHECK(!sigprocmask(SIG_SETMASK, &old, NULL));
    puts("signalfd OK");
    return 0;
}
