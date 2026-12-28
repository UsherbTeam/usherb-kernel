/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_DISK_CRC_H
#define USHERB_DISK_CRC_H
#include <stdint.h>

/* The Desktop and Home disk formats both use the reflected IEEE CRC-32.
   Slicing-by-eight shortens the serial dependency on the previous byte.
   x86 CRC32 instructions compute a different polynomial (Castagnoli). */
struct disk_crc { uint32_t slice[8][256]; };

static void disk_crc_init(struct disk_crc *t)
{
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (unsigned bit = 0; bit < 8; ++bit)
            c = (c >> 1) ^ ((c & 1) ? 0xedb88320u : 0);
        t->slice[0][i] = c;
    }
    for (unsigned n = 1; n < 8; ++n)
        for (unsigned i = 0; i < 256; ++i) {
            uint32_t c = t->slice[n-1][i];
            t->slice[n][i] = (c >> 8) ^ t->slice[0][c & 255];
        }
}

/* A short Home block may gain initialized sectors by append. Continue
   from the finalized checksum of the verified prefix without rescanning. */
static inline uint32_t disk_crc32_extend(const struct disk_crc *t, uint32_t previous,
                                        const void *data, unsigned length)
{
    const unsigned char *p = data;
    const uint32_t (*s)[256] = t->slice;
    uint32_t c = ~previous;
    while (length >= 8) {
        uint32_t a, b;
        /* Unaligned little-endian reads, with no aliasing assumptions. */
        __builtin_memcpy(&a, p, 4);
        __builtin_memcpy(&b, p + 4, 4);
        a ^= c;
        c = s[7][a & 255] ^ s[6][(a >> 8) & 255] ^
            s[5][(a >> 16) & 255] ^ s[4][a >> 24] ^
            s[3][b & 255] ^ s[2][(b >> 8) & 255] ^
            s[1][(b >> 16) & 255] ^ s[0][b >> 24];
        p += 8;
        length -= 8;
    }
    while (length--) c = s[0][(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}

static uint32_t disk_crc32(const struct disk_crc *t, const void *data, unsigned length)
{
    return disk_crc32_extend(t, 0, data, length);
}
#endif
