/* SPDX-License-Identifier: GPL-2.0-only */
/* This program stays in x86-64 userspace throughout. Check exact execve
   errors without triggering Bash's script fallback on ENOEXEC. */
#define _GNU_SOURCE
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "elf32check FAIL line %d: %s (errno %d)\n", \
            __LINE__, #test, errno); \
    return 1; \
} } while (0)

int main(void)
{
    char *bad[] = {
        "/usr/bin/elf32bad", "/usr/bin/elf32short",
        "/usr/bin/elf32bounds", "/usr/bin/elf32interp", NULL
    };
    pid_t pid;
    char *env[] = {"T=1", NULL};
    for (unsigned i = 0; bad[i]; ++i) {
        char *args[] = {bad[i], NULL};
        CHECK(posix_spawn(&pid, bad[i], NULL, NULL, args, env) == ENOEXEC);
        CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    }

    /* The 32-bit child consumes a byte sent by its 64-bit parent after
       exec. A blocking read must retain the i386 registers on retry. */
    char *args[] = {"/usr/bin/elf32test", "x", NULL};
    posix_spawn_file_actions_t actions;
    int pipefd[2];
    CHECK(!pipe(pipefd));
    CHECK(!posix_spawn_file_actions_init(&actions));
    CHECK(!posix_spawn_file_actions_adddup2(&actions, pipefd[0], STDIN_FILENO));
    CHECK(!posix_spawn_file_actions_addclose(&actions, pipefd[0]));
    CHECK(!posix_spawn_file_actions_addclose(&actions, pipefd[1]));
    CHECK(!posix_spawn(&pid, args[0], &actions, NULL, args, env));
    CHECK(!posix_spawn_file_actions_destroy(&actions));
    usleep(100000);
    CHECK(write(pipefd[1], "q", 1) == 1);
    close(pipefd[0]);
    close(pipefd[1]);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 42);
    puts("elf32check OK");
    return 0;
}
