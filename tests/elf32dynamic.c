/* SPDX-License-Identifier: GPL-2.0-only */
/* Built twice (PIE and ET_EXEC) against Ubuntu's i386 glibc. */
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

_Static_assert(sizeof(void *) == 4, "expected i386 pointers");

int main(int argc, char **argv)
{
    if (argc != 1 || !argv[0] || getpid() <= 1) return 2;
    /* Check that the loader set up TLS before returning to main. */
    errno = 0;
    if (close(-1) != -1 || errno != EBADF) return 3;
    return puts("elf32dynamic OK") < 0;
}
