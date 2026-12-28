/* SPDX-License-Identifier: GPL-2.0-only */
/* PT_INTERP from a private runtime. Use bwrap from the actual distribution. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "interp line %d failed (%s), errno %d\n", __LINE__, #x, errno); \
    exit(1); } } while (0)
#define LINKER "/ld-linux-x86-64.so.2"
static char sample[] = DESKTOP_HOME "/ld-probe-XXXXXX";

static void execute(const char *bind, int ok)
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        execl("/usr/bin/bwrap", "bwrap", "--ro-bind", "/usr", "/usr",
              "--ro-bind", "/lib", "/lib", bind, sample, "/lib64",
              "--bind", "/proc", "/proc", "--", "/usr/bin/true", (char *)NULL);
        _exit(125);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    CHECK(WEXITSTATUS(status) != 125 && (WEXITSTATUS(status) == 0) == ok);
}

int main(void)
{
    CHECK(getuid() == DESKTOP_UID && mkdtemp(sample));
    char copy[sizeof sample + sizeof LINKER];
    snprintf(copy, sizeof copy, "%s" LINKER, sample);
    int src = open("/lib64" LINKER, O_RDONLY | O_CLOEXEC);
    int fd = open(copy, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0700);
    CHECK(src >= 0 && fd >= 0);
    char data[16384];
    ssize_t n;
    while ((n = read(src, data, sizeof data)) > 0) CHECK(write(fd, data, n) == n);
    CHECK(!n && !close(src) && !fchmod(fd, 0700) && !close(fd));
    /* The same digest must not confer direct execution permission. */
    CHECK(access(copy, X_OK) == -1 && errno == EACCES);
    execute("--ro-bind", 1);
    execute("--bind", 0);
    /* Preserve all executable segments while invalidating the digest. */
    fd = open(copy, O_WRONLY | O_APPEND | O_CLOEXEC);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && !close(fd));
    execute("--ro-bind", 0);
    CHECK(!unlink(copy) && !rmdir(sample));
    puts("guest private PT_INTERP OK");
    return 0;
}
