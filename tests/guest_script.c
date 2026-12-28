/* SPDX-License-Identifier: GPL-2.0-only */
/* Check the guest-only script snapshot and argv handling on a fresh VM. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "guest script test line %d failed (%s), errno %d\n", \
            __LINE__, #test, errno); return 1; } } while (0)

static int check_script(const char *suffix)
{
    char path[128], data[512];
    CHECK(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID);
    snprintf(path, sizeof path, DESKTOP_HOME "/test args-%d%s", (int)getpid(), suffix);
    int src = open("/usr/share/usherb/test-script", O_RDONLY | O_CLOEXEC);
    CHECK(src >= 0);
    ssize_t n = read(src, data, sizeof data);
    CHECK(n > 0 && n < (ssize_t)sizeof data && !close(src));
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && write(fd, data, n) == n);
    char *args[] = {"irrelevant", path, "$HOME; $(exit 9)", "", NULL};
    char *env[] = {"PATH=/usr/bin:/bin", "HOME=" DESKTOP_HOME, "LANG=C", NULL};
    CHECK(access(path, X_OK) < 0 && errno == EACCES);
    CHECK(execve(path, args, env) < 0 && (errno == EACCES || errno == ENOENT));
    CHECK(!fchmod(fd, 0700) && !access(path, X_OK));

    /* Original vector fits, but the interpreter's insertion would overflow. */
    char *many[190] = {0};
    for (unsigned i = 0; i < 189; ++i) many[i] = path;
    CHECK(execve(path, many, env) < 0 && errno == E2BIG);
    static char large[128 * 1024 - 64];
    memset(large, 'a', sizeof large - 1);
    char *long_args[] = {path, large, NULL};
    CHECK(execve(path, long_args, NULL) < 0 && errno == E2BIG);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        execve(path, args, env);
        perror("guest script execve");
        _exit(126);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 23);
    /* Even a harmless change to a previously approved path invalidates it. */
    CHECK(write(fd, "#", 1) == 1 && !close(fd));
    CHECK(access(path, X_OK) < 0 && errno == EACCES);
    CHECK(execve(path, args, env) < 0 && errno == EACCES);
    CHECK(!unlink(path));
    return 0;
}

int main(void)
{
    CHECK(!check_script(".sh"));
    CHECK(!check_script(""));
    puts("guest script exec OK");
    return 0;
}
