/* SPDX-License-Identifier: GPL-2.0-only */
/* Run an unprivileged application on its own temporary D-Bus session. */
#define _GNU_SOURCE
#include "session_bus.h"

static int run_program(char *address, void *arg)
{
    char **args = arg;
    (void)address; /* session_bus_run exported it for execv. */
    execv(args[0], args);
    perror(args[0]);
    return 126;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--check"))
        return session_bus_run(NULL, NULL);
    if (argc >= 3 && !strcmp(argv[1], "--") && argv[2][0] == '/')
        return session_bus_run(run_program, argv + 2);
    fputs("usage: desktopbus --check | -- /path/to/program [args ...]\n", stderr);
    return 2;
}
