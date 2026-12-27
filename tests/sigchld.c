/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise glibc's x86-64 signal restorer and the wait sequence used by
   Qt 5's forkfd fallback. Run inside the native VM, not on the host. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "sigchldtest FAIL line %d: %s (errno %d)\n", \
            __LINE__, #test, errno); \
    return 1; \
} } while (0)

static volatile sig_atomic_t calls, received, exit_code, mask_ok, context_ok;
static volatile sig_atomic_t notification = -1;

static void handler(int sig, siginfo_t *si, void *ptr)
{
    int saved = errno;
    sigset_t mask;
    ucontext_t *uc = ptr;
    mask_ok = sigprocmask(SIG_SETMASK, NULL, &mask) == 0 &&
              sigismember(&mask, SIGCHLD) == 1 && sigismember(&mask, SIGUSR1) == 1;
    context_ok = uc && uc->uc_mcontext.gregs[REG_RIP] && uc->uc_mcontext.gregs[REG_RSP] &&
                 !sigismember(&uc->uc_sigmask, SIGCHLD);
    if (sig == SIGCHLD && si && si->si_signo == SIGCHLD && si->si_code == CLD_EXITED) {
        received = si->si_pid;
        exit_code = si->si_status;
    }
    ++calls;
    if (notification >= 0) {
        siginfo_t ready;
        int status = 0;
        char result = '!';
        if (waitid(P_ALL, 0, &ready, WEXITED | WNOWAIT | WNOHANG) == 0 &&
            ready.si_pid == received && ready.si_pid > 0 &&
            waitpid(ready.si_pid, &status, WNOHANG) == ready.si_pid &&
            WIFEXITED(status) && WEXITSTATUS(status) == 23)
            result = 'k';
        if (write(notification, &result, 1) != 1) _exit(80);
    }
    errno = saved;
}

int main(void)
{
    sigset_t blocked, mask;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGCHLD);
    CHECK(sigprocmask(SIG_SETMASK, &blocked, NULL) == 0);
    struct sigaction action = {0};
    action.sa_sigaction = handler;
    action.sa_flags = SA_SIGINFO | SA_NOCLDSTOP;
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGUSR1);
    CHECK(sigaction(SIGCHLD, &action, NULL) == 0);

    int gate[2];
    CHECK(pipe(gate) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        char c;
        close(gate[1]);
        _exit(read(gate[0], &c, 1) == 1 && c == 'g' ? 42 : 81);
    }
    close(gate[0]);
    siginfo_t info;
    memset(&info, 0xff, sizeof info);
    CHECK(waitid(P_PID, pid, &info, WNOHANG) == -1 && errno == EINVAL);
    CHECK(waitid(P_ALL, 0, &info, WEXITED | WNOHANG) == 0 && !info.si_pid);
    CHECK(kill(pid, SIGSTOP) == 0);
    CHECK(waitid(P_PID, pid, &info, WSTOPPED | WNOWAIT) == 0);
    CHECK(info.si_pid == pid && info.si_code == CLD_STOPPED && info.si_status == SIGSTOP);
    CHECK(waitid(P_PGID, getpgrp(), &info, WSTOPPED) == 0 && info.si_pid == pid);
    CHECK(kill(pid, SIGCONT) == 0);
    CHECK(waitid(P_PID, pid, &info, WCONTINUED) == 0);
    CHECK(info.si_pid == pid && info.si_code == CLD_CONTINUED && info.si_status == SIGCONT);
    CHECK(sigpending(&mask) == 0 && !sigismember(&mask, SIGCHLD));
    CHECK(write(gate[1], "g", 1) == 1);
    close(gate[1]);

    CHECK(waitid(P_PGID, 0, &info, WEXITED | WNOWAIT) == 0);
    CHECK(info.si_pid == pid && info.si_signo == SIGCHLD);
    CHECK(info.si_code == CLD_EXITED && info.si_status == 42);
    CHECK(syscall(SYS_waitid, P_PID, pid, (void *)1, WEXITED, NULL) == -1 && errno == EFAULT);
    CHECK(waitid(P_PID, pid, &info, WEXITED | WNOWAIT | WNOHANG) == 0 && info.si_pid == pid);
    CHECK(calls == 0 && sigpending(&mask) == 0 && sigismember(&mask, SIGCHLD) == 1);
    CHECK(sigprocmask(SIG_UNBLOCK, &blocked, NULL) == 0);
    CHECK(calls == 1 && received == pid && exit_code == 42 && mask_ok && context_ok);
    CHECK(sigprocmask(SIG_SETMASK, NULL, &mask) == 0);
    CHECK(!sigismember(&mask, SIGCHLD) && !sigismember(&mask, SIGUSR1));
    CHECK(waitid(P_PID, pid, &info, WEXITED) == 0 && info.si_pid == pid);
    CHECK(waitid(P_ALL, 0, &info, WEXITED | WNOHANG) == -1 && errno == ECHILD);

    /* A handler must also run when the parent is asleep in poll. The pipe
       stays open in the parent, so EOF cannot make this test pass. */
    int result[2];
    CHECK(pipe(result) == 0);
    notification = result[1];
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        usleep(100000);
        _exit(23);
    }
    struct pollfd fd = { .fd = result[0], .events = POLLIN };
    int rc = poll(&fd, 1, 5000);
    if (rc < 0 && errno == EINTR) rc = poll(&fd, 1, 5000);
    CHECK(rc == 1 && (fd.revents & POLLIN));
    char c = 0;
    CHECK(read(result[0], &c, 1) == 1 && c == 'k');
    CHECK(calls == 2 && received == pid && exit_code == 23 && mask_ok && context_ok);
    CHECK(waitpid(pid, NULL, WNOHANG) == -1 && errno == ECHILD);
    close(result[0]);
    close(result[1]);
    puts("sigchldtest OK");
    return 0;
}
