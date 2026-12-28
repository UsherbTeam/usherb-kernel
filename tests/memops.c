/* SPDX-License-Identifier: GPL-2.0-only */
/* Compile the same string.c used by the kernel without replacing libc. */
#define memcpy guest_copy
#define memset guest_fill
#define memmove guest_move
#define memcmp guest_compare
#define strlen guest_length
#define strcpy guest_string
#define strchr guest_find
#define strcmp guest_strcmp
#define strncmp guest_prefix
#include "../string.c"
#undef memcpy
#undef memset
#undef memmove
#undef memcmp
#undef strlen
#undef strcpy
#undef strchr
#undef strcmp
#undef strncmp
#include "../disk_crc.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { printf("memory check failed at %d\n", __LINE__); return 1; } } while (0)
enum { BYTES = 4096, ROUNDS = 8192 };
static unsigned char src[BYTES + 64], a[BYTES + 64], b[BYTES + 64];

static void reference(unsigned char *dst, const unsigned char *from, size_t n)
{
    while (n--) *dst++ = *from++;
}

static void reference_fill(unsigned char *dst, int value, size_t n)
{
    while (n--) *dst++ = (unsigned char)value;
}

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static struct disk_crc table;

static uint32_t byte_crc(const unsigned char *p, unsigned n)
{
    uint32_t c = ~0u;
    while (n--) c = table.slice[0][(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}

int main(void)
{
    for (unsigned i = 0; i < sizeof src; ++i) src[i] = (unsigned char)(13*i + 31);
    disk_crc_init(&table);
    CHECK(disk_crc32(&table, "123456789", 9) == 0xcbf43926u);
    for (unsigned i = 0; i <= 144; ++i) {
        unsigned n = i < 128 ? i : BYTES - (144 - i);
        for (unsigned j = 0; j < 8; ++j) {
            unsigned k = (3*j + i) % 8;
            CHECK(disk_crc32(&table, src+k, n) == byte_crc(src+k, n));
            memset(a, 0xa5, sizeof a);
            memset(b, 0xa5, sizeof b);
            CHECK(guest_copy(a+j, src+k, n) == a+j);
            memcpy(b+j, src+k, n);
            CHECK(!memcmp(a, b, sizeof a));
            CHECK(guest_fill(a+k, i-73, n) == a+k);
            memset(b+k, i-73, n);
            CHECK(!memcmp(a, b, sizeof a));
            CHECK(guest_move(a+k, a+j, n) == a+k);
            memmove(b+k, b+j, n);
            CHECK(!memcmp(a, b, sizeof a));
        }
    }
    /* Inline barriers keep every pass observable even under optimization. */
    for (int pass = 0; pass < 2; ++pass) {
        long start = now_ms();
        for (unsigned i = 0; i < ROUNDS; ++i) {
            if (pass) guest_copy(a, src, BYTES);
            else reference(a, src, BYTES);
            __asm__ volatile ("" ::: "memory");
        }
        long middle = now_ms();
        CHECK(!memcmp(a, src, BYTES));
        for (unsigned i = 0; i < ROUNDS; ++i) {
            if (pass) guest_fill(a, i, BYTES);
            else reference_fill(a, i, BYTES);
            __asm__ volatile ("" ::: "memory");
        }
        long end = now_ms();
        printf("32 MiB in 4 KiB blocks, %s: copy %ld ms, fill %ld ms\n",
               pass ? "kernel" : "byte loop", middle-start, end-middle);
        for (unsigned i = 0; i < BYTES; ++i) CHECK(a[i] == (unsigned char)(ROUNDS-1));
    }
    uint32_t sums[2] = {0};
    for (int pass = 0; pass < 2; ++pass) {
        long start = now_ms();
        for (unsigned i = 0; i < ROUNDS; ++i) {
            __asm__ volatile ("" ::: "memory");
            sums[pass] += pass ? disk_crc32(&table, src + (i & 7), BYTES)
                               : byte_crc(src + (i & 7), BYTES);
        }
        printf("Guest CRC-32, 32 MiB, %s: %ld ms\n", pass ? "eight bytes" : "one byte",
               now_ms() - start);
    }
    CHECK(sums[0] == sums[1]);
    puts("memopstest OK");
    return 0;
}
