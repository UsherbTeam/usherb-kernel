/* SPDX-License-Identifier: GPL-2.0-only */
/* Firefox's nsThread::InitCommon and glibc use this on the initial thread. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include <sys/mman.h>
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

/* GLVND checks the page containing Display.resource_alloc with mincore
 * before dereferencing it. Exercise both glibc ABIs and all three states:
 * mapped lazy, resident but inaccessible, and genuinely unmapped. */
static int residency(void)
{
    const size_t page = 4096;
    unsigned char out[4] = {7, 7, 7, 7};
    void *stack = (void *)((uintptr_t)out & ~(uintptr_t)(page - 1));
    if (mincore(stack, page, out) || out[0] != 1 || out[1] != 7) return 20;
    unsigned char *p = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 21;
    if (mincore(p, 0, out) || out[0] != 1) return 22;
    if (mincore(p, 2 * page + 1, out) || out[0] || out[1] || out[2] || out[3] != 7) return 23;
    p[page] = 51;
    if (mprotect(p, 3 * page, PROT_NONE)) return 24;
    if (mincore(p, 3 * page, out) || out[0] || out[1] != 1 || out[2]) return 25;
    if (mincore(p + 1, 1, out) != -1 || errno != EINVAL) return 26;
    if (mincore(p, 1, p) != -1 || errno != EFAULT) return 27;
    if (mincore(p, SIZE_MAX, out) != -1 || errno != ENOMEM) return 28;
    if (munmap(p + page, page)) return 29;
    if (mincore(p, 3 * page, out) != -1 || errno != ENOMEM) return 30;
    if (munmap(p, page) || munmap(p + 2 * page, page)) return 31;
    printf("mincore %zu-bit lazy, protected and unmapped pages OK\n", 8 * sizeof(void *));
    return 0;
}

int main(void)
{
    int error = residency();
    if (error) {
        fprintf(stderr, "mincore check %d errno %d\n", error, errno);
        return error;
    }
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
