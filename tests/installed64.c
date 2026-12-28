/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdio.h>
#include <sys/auxv.h>
#include <unistd.h>
int main(void)
{
    if (getuid() != 1000 || geteuid() != 1000 || getauxval(AT_UID) != 1000 ||
        !getauxval(AT_BASE) || sizeof(void *) != 8) return 1;
    puts("installed amd64 ELF OK");
    return 0;
}
