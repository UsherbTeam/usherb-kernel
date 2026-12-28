/* SPDX-License-Identifier: GPL-2.0-only */
/* Native guest only. A desktop process must never acquire privileges.
 * Exercise the kernel interface through unmodified Linux UAPI headers. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/capability.h>
#include <signal.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "capability test line %d, errno %d\n", __LINE__, errno); \
    return 1; } } while (0)

int main(void)
{
    struct __user_cap_header_struct h = {0};
    struct __user_cap_data_struct d[2];
    CHECK(getuid() == 1000 && geteuid() == 1000);
    CHECK(syscall(SYS_capget, &h, NULL) == 0 && h.version == _LINUX_CAPABILITY_VERSION_3);
    h.version = 0;
    CHECK(syscall(SYS_capget, &h, d) == -1 && errno == EINVAL &&
          h.version == _LINUX_CAPABILITY_VERSION_3);
    CHECK(syscall(SYS_capget, NULL, NULL) == -1 && errno == EFAULT);
    const unsigned versions[] = { _LINUX_CAPABILITY_VERSION_1, _LINUX_CAPABILITY_VERSION_2,
                                  _LINUX_CAPABILITY_VERSION_3 };
    for (unsigned i = 0; i < 3; ++i) {
        memset(d, 0xff, sizeof d);
        h.version = versions[i];
        h.pid = getpid();
        CHECK(!syscall(SYS_capget, &h, d));
        CHECK(!d[0].permitted && !d[0].effective && !d[0].inheritable);
        if (!i) CHECK(d[1].effective == ~0u);
        else CHECK(!d[1].effective && !d[1].permitted && !d[1].inheritable);
        CHECK(!syscall(SYS_capset, &h, d));
        d[0].permitted = 1u << CAP_SYS_ADMIN;
        CHECK(syscall(SYS_capset, &h, d) == -1 && errno == EPERM);
    }
    h.pid = -1;
    CHECK(syscall(SYS_capget, &h, d) == -1 && errno == EINVAL);
    h.pid = 1;
    CHECK(syscall(SYS_capset, &h, d) == -1 && errno == EPERM);
    h.pid = 0;
    CHECK(!syscall(SYS_capget, &h, d) && !d[0].permitted);
    CHECK(prctl(PR_CAPBSET_READ, CAP_SYS_ADMIN, 0, 0, 0) == 0);
    CHECK(prctl(PR_CAPBSET_DROP, CAP_SYS_ADMIN, 0, 0, 0) == -1 && errno == EPERM);
    CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
    CHECK(prctl(PR_SET_NO_NEW_PRIVS, 0, 0, 0, 0) == -1 && errno == EINVAL);
    CHECK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
    CHECK(!prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0));
    int sig = -1;
    CHECK(!prctl(PR_GET_PDEATHSIG, &sig, 0, 0, 0) && sig == SIGTERM);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!prctl(PR_GET_PDEATHSIG, &sig, 0, 0, 0) && !sig);
        CHECK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!prctl(PR_SET_PDEATHSIG, 0, 0, 0, 0));
    /* The observer holds the read end. The inner process holds the only
       writer once the creating parent exits. Its death must close the
       descriptor well before the safety timer could expire. */
    int result[2], ready[2];
    CHECK(!pipe(result) && !pipe(ready));
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(result[0]);
        pid_t grandchild = fork();
        CHECK(grandchild >= 0);
        if (!grandchild) {
            close(ready[0]);
            CHECK(!prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0));
            CHECK(write(ready[1], "x", 1) == 1);
            close(ready[1]);
            poll(NULL, 0, 15000);
            CHECK(write(result[1], "!", 1) == 1);
            _exit(1);
        }
        close(result[1]);
        close(ready[1]);
        char ch;
        CHECK(read(ready[0], &ch, 1) == 1 && ch == 'x');
        _exit(0);
    }
    close(ready[0]);
    close(ready[1]);
    close(result[1]);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    struct pollfd watcher = {result[0], POLLIN, 0};
    CHECK(poll(&watcher, 1, 5000) == 1 && (watcher.revents & POLLHUP));
    char value;
    CHECK(read(result[0], &value, 1) == 0);
    close(result[0]);
    printf("guest capabilities %zu OK\n", 8 * sizeof(void *));
    return 0;
}
