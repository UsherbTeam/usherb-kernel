/* SPDX-License-Identifier: GPL-2.0-only */
/* i386 glibc wrappers and the old and new int $0x80 layouts side by side. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#define _TIME_BITS 64
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

struct old_pair { int32_t sec, sub; };
struct wide_pair { int64_t sec; int32_t nsec; uint32_t pad; };
_Static_assert(sizeof(void *) == 4 && sizeof(time_t) == 8, "i386 time64 libc");
_Static_assert(sizeof(struct old_pair) == 8 && sizeof(struct wide_pair) == 16,
               "i386 kernel time formats");

#define CHECK(expr) do { if (!(expr)) { \
    printf("clock32 failed at line %d errno=%d\n", __LINE__, errno); \
    return 1; \
} } while (0)
#define ERROR(call, code) do { errno = 0; CHECK((call) == -1 && errno == (code)); } while (0)

#define CHECK_DELAY(call, duration_ns) do { \
    struct timespec start, finish; \
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0); \
    CHECK((call) == 0); \
    CHECK(clock_gettime(CLOCK_MONOTONIC, &finish) == 0); \
    CHECK(ns(finish) - ns(start) >= (duration_ns)); \
} while (0)

static int64_t ns(struct timespec t)
{
    return t.tv_sec * INT64_C(1000000000) + t.tv_nsec;
}

int main(void)
{
    const uint32_t guard = 0xa5a55a5a;
    struct { int32_t sec; uint32_t end; } stamp = {0, guard};
    struct { struct old_pair value; uint32_t end[2]; } old = {{0, 0}, {guard, guard}};
    struct { struct wide_pair value; uint32_t end; } wide = {{0, 0, guard}, guard};
    struct timespec begin, resolution;
    struct timeval tv;
    time_t epoch;
    int zone[2] = {1, 1};

    CHECK(clock_gettime(CLOCK_REALTIME, &begin) == 0 && begin.tv_sec > 0);
    long seconds = syscall(SYS_time, &stamp.sec);
    CHECK(seconds == stamp.sec && stamp.end == guard);
    CHECK((uint32_t)syscall(SYS_time, NULL) >= (uint32_t)stamp.sec);
    CHECK(syscall(SYS_gettimeofday, &old.value, zone) == 0);
    CHECK(zone[0] == 0 && zone[1] == 0 && old.value.sub >= 0 && old.value.sub < 1000000);
    CHECK(syscall(SYS_gettimeofday, NULL, NULL) == 0);
    CHECK(gettimeofday(&tv, NULL) == 0 && tv.tv_usec >= 0 && tv.tv_usec < 1000000);
    CHECK(time(&epoch) != (time_t)-1 && epoch >= tv.tv_sec);
    CHECK((uint32_t)stamp.sec >= begin.tv_sec && (uint32_t)stamp.sec <= (uint32_t)old.value.sec);
    CHECK((uint32_t)old.value.sec <= tv.tv_sec && old.end[0] == guard && old.end[1] == guard);

    CHECK(syscall(SYS_clock_getres, CLOCK_MONOTONIC, &old.value) == 0);
    CHECK(syscall(SYS_clock_getres_time64, CLOCK_MONOTONIC, &wide.value) == 0);
    CHECK(clock_getres(CLOCK_MONOTONIC, &resolution) == 0 && ns(resolution) > 0);
    CHECK(resolution.tv_sec == old.value.sec && resolution.tv_nsec == old.value.sub);
    CHECK(wide.value.sec == old.value.sec && wide.value.nsec == old.value.sub);
    CHECK(wide.value.pad == 0 && wide.end == guard);
    CHECK(syscall(SYS_clock_getres, CLOCK_REALTIME, NULL) == 0);
    CHECK(syscall(SYS_clock_getres_time64, CLOCK_MONOTONIC, NULL) == 0);

    CHECK(clock_gettime(CLOCK_MONOTONIC, &begin) == 0);
    CHECK(syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &old.value) == 0);
    CHECK(syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &wide.value) == 0);
    CHECK(old.end[0] == guard && old.end[1] == guard && wide.end == guard);
    CHECK((uint32_t)old.value.sub < 1000000000 && (uint32_t)wide.value.nsec < 1000000000);
    int64_t old_ns = (int64_t)old.value.sec * 1000000000 + old.value.sub;
    CHECK(old_ns >= ns(begin) && old_ns <= wide.value.sec * 1000000000 + wide.value.nsec);

    CHECK(syscall(SYS_clock_gettime, CLOCK_THREAD_CPUTIME_ID, &old.value) == 0);
    CHECK(syscall(SYS_clock_gettime64, CLOCK_PROCESS_CPUTIME_ID, &wide.value) == 0);
    CHECK(old.end[0] == guard && old.end[1] == guard && wide.end == guard && !wide.value.pad);
    CHECK((uint32_t)old.value.sub < 1000000000 && (uint32_t)wide.value.nsec < 1000000000);
    CHECK((int64_t)old.value.sec * 1000000000 + old.value.sub <=
          wide.value.sec * 1000000000 + wide.value.nsec);
    CHECK(clock_getres(CLOCK_PROCESS_CPUTIME_ID, &resolution) == 0 && ns(resolution) > 0);
    CHECK(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &resolution) == 0);
    int64_t cpu_before = ns(resolution);

    /* Exercise nonzero delays on all three entry points and via libc.
       On success Linux leaves the unused remaining-time buffer alone. */
    struct old_pair request = {0, 2000000}, remaining = {17, 19};
    struct wide_pair padded = {0, 2000000, guard};
    struct timespec duration = { .tv_nsec = 2000000 };
    CHECK_DELAY(syscall(SYS_nanosleep, &request, &remaining), 2000000);
    CHECK(remaining.sec == 17 && remaining.sub == 19);
    CHECK_DELAY(syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, &request, NULL), 2000000);
    CHECK_DELAY(syscall(SYS_clock_nanosleep_time64, CLOCK_MONOTONIC, 0, &padded, NULL), 2000000);
    CHECK_DELAY(nanosleep(&duration, NULL), 2000000);
    CHECK_DELAY(sleep(1), 1000000000);
    CHECK(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &resolution) == 0);
    CHECK(ns(resolution) >= cpu_before && ns(resolution) - cpu_before < 900000000);
    CHECK(clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &begin, NULL) == 0);
    CHECK(syscall(SYS_clock_nanosleep_time64, CLOCK_REALTIME, TIMER_ABSTIME, &padded, NULL) == 0);

    void *bad = (void *)(uintptr_t)1;
    ERROR(syscall(SYS_time, bad), EFAULT);
    ERROR(syscall(SYS_gettimeofday, bad, NULL), EFAULT);
    ERROR(syscall(SYS_gettimeofday, NULL, bad), EFAULT);
    ERROR(syscall(SYS_clock_gettime, CLOCK_MONOTONIC, bad), EFAULT);
    ERROR(syscall(SYS_clock_getres_time64, CLOCK_MONOTONIC, bad), EFAULT);
    ERROR(syscall(SYS_clock_getres, 999, NULL), EINVAL);
    ERROR(syscall(SYS_clock_gettime64, 999, &wide.value), EINVAL);
    ERROR(syscall(SYS_nanosleep, bad, NULL), EFAULT);
    ERROR(syscall(SYS_clock_nanosleep_time64, CLOCK_MONOTONIC, 0, bad, NULL), EFAULT);
    request.sec = -1;
    ERROR(syscall(SYS_nanosleep, &request, NULL), EINVAL);
    request = (struct old_pair){0, 1000000000};
    ERROR(syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, &request, NULL), EINVAL);
    padded.nsec = -1;
    ERROR(syscall(SYS_clock_nanosleep_time64, CLOCK_MONOTONIC, 0, &padded, NULL), EINVAL);
    padded = (struct wide_pair){-INT64_C(4294967296), 0, 0};
    ERROR(syscall(SYS_clock_nanosleep_time64, CLOCK_MONOTONIC, 0, &padded, NULL), EINVAL);
    return puts("clock32 OK") < 0;
}
