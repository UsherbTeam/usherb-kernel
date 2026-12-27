/* SPDX-License-Identifier: GPL-2.0-only */
/* Firefox's nsThread::InitCommon and glibc use this on the initial thread. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/resource.h>
#include <unistd.h>

static int check_stack(void)
{
    void *start;
    size_t size;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr)) return 1;
    if (pthread_attr_getstack(&attr, &start, &size)) return 2;
    if (pthread_attr_destroy(&attr)) return 3;
    return (uintptr_t)&size - (uintptr_t)start >= size ? 4 : 0;
}

int main(void)
{
    char path[64], line[160];
    struct rlimit limit;
    if (getrlimit(RLIMIT_STACK, &limit) || limit.rlim_cur != (16u << 20)) return 5;
    if (check_stack()) return 6;
    snprintf(path, sizeof path, "/proc/%ld/maps", (long)getpid());
    FILE *f = fopen(path, "r");
    if (!f) return 7;
    unsigned long low, high;
    int match = 0;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "%lx-%lx", &low, &high) == 2 &&
            low <= (uintptr_t)&limit && (uintptr_t)&limit < high) match = 1;
    if (fclose(f) || !match) return 8;
    return puts("stackattrs OK") < 0;
}
