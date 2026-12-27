/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdint.h>
#include "string.h"

void *memset(void *dst, int value, size_t count) {
    unsigned char *d = dst;
    if (count >= 32) {
        size_t words = count / 8;
        uint64_t pattern = UINT64_C(0x0101010101010101) * (unsigned char)value;
        __asm__ volatile ("cld; rep stosq" : "+D"(d), "+c"(words)
                          : "a"(pattern) : "memory", "cc");
        count %= 8;
    }
    while (count--) *d++ = (unsigned char)value;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t count) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    if (count >= 32) {
        size_t words = count / 8;
        __asm__ volatile ("cld; rep movsq" : "+D"(d), "+S"(s), "+c"(words)
                          :: "memory", "cc");
        count %= 8;
    }
    while (count--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t count) {
    if (dst == src || !count) return dst;
    if ((uintptr_t)dst < (uintptr_t)src || (uintptr_t)dst - (uintptr_t)src >= count)
        return memcpy(dst, src, count);
    unsigned char *d = dst;
    const unsigned char *s = src;
    while (count) {
        --count;
        d[count] = s[count];
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t count) {
    const unsigned char *x = a, *y = b;
    while (count--) {
        if (*x != *y) return *x - *y;
        ++x;
        ++y;
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}

char *strcpy(char *dst, const char *src) {
    char *d = dst;
    while ((*d++ = *src++)) {}
    return dst;
}

char *strchr(const char *s, int c) {
    do {
        if (*s == (char)c) return (char *)s;
    } while (*s++);
    return NULL;
}

int strncmp(const char *a, const char *b, size_t count) {
    while (count--) {
        int diff = (unsigned char)*a - (unsigned char)*b;
        if (diff || !*a) return diff;
        ++a;
        ++b;
    }
    return 0;
}

int strcmp(const char *a, const char *b) {
    return strncmp(a, b, SIZE_MAX);
}
