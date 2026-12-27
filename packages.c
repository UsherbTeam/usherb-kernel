/* SPDX-License-Identifier: GPL-2.0-only */
/* Index an uncompressed POSIX ustar module once. The image is kept in
 * supervisor memory. The host writes only regular files, never links. */
#include "arch.h"
#include "packages.h"
#include "fs.h"
#include "string.h"
#include <stdint.h>

enum { SECTOR = 512, MAX_FILES = 192 };
extern uint32_t package_bytes;
static struct entry {
    char path[101];
    const unsigned char *data;
    unsigned long size;
    int executable;
} items[MAX_FILES];
static unsigned count;

static long octal(const unsigned char *p, unsigned n)
{
    long value = 0;
    for (unsigned i = 0; i < n && p[i] && p[i] != ' '; ++i) {
        if (p[i] < '0' || p[i] > '7') return -1;
        value = value * 8 + (p[i] - '0');
    }
    return value;
}

static int safe_name(const unsigned char *p)
{
    unsigned component = 0;
    for (unsigned i = 0; i < 100; ++i) {
        if (!p[i] || p[i] == '/') {
            if (!component || (component == 1 && p[i-1] == '.') ||
                (component == 2 && p[i-1] == '.' && p[i-2] == '.')) return 0;
            if (!p[i]) return 1;
            component = 0;
        } else {
            if (p[i] < 33 || p[i] > 126) return 0;
            ++component;
        }
    }
    return 0;
}

int pkg_init(void)
{
    const unsigned char *p = (const unsigned char *)(104UL << 20);
    unsigned long left = package_bytes;
    unsigned n = 0;
    count = 0;
    if (!left) return 0;
    if (left > (24UL << 20)) return -1;
    while (left >= SECTOR) {
        if (!p[0]) {
            if (left < 2 * SECTOR) return -1;
            for (unsigned i = 0; i < 2 * SECTOR; ++i) if (p[i]) return -1;
            count = n;
            return 0;
        }
        if (n == MAX_FILES || memcmp(p + 257, "ustar", 5) ||
            p[345] || (p[156] != '0' && p[156]) || !safe_name(p)) return -1;
        unsigned checksum = 0;
        for (unsigned i = 0; i < SECTOR; ++i)
            checksum += i >= 148 && i < 156 ? 32 : p[i];
        if (octal(p + 148, 8) != checksum) return -1;
        long len = octal(p + 124, 12), mode = octal(p + 100, 8);
        if (len < 0 || mode < 0 || (unsigned long)len > left - SECTOR) return -1;
        unsigned long step = SECTOR + ((len + 511UL) & ~511UL);
        if (step > left) return -1;
        struct entry *e = &items[n];
        e->path[0] = '/';
        strcpy(e->path + 1, (const char *)p);
        for (unsigned j = 0; j < n; ++j)
            if (!strcmp(e->path, items[j].path)) return -1;
        e->data = p + SECTOR;
        e->size = (unsigned long)len;
        e->executable = (mode & 0111) != 0;
        ++n;
        p += step;
        left -= step;
    }
    return -1;
}

static struct entry *find(const char *path)
{
    for (unsigned i = 0; i < count; ++i)
        if (!strcmp(items[i].path, path)) return &items[i];
    return NULL;
}

const unsigned char *pkg_lookup(const char *path, unsigned long *size)
{
    struct entry *e = find(path);
    if (size) *size = e ? e->size : 0;
    return e ? e->data : NULL;
}

int pkg_exec(const char *path)
{
    struct entry *e = find(path);
    return e && e->executable;
}

static const char *relative(const char *dir, size_t n, const char *p)
{
    if (n == 1 && *dir == '/') return p + 1;
    if (strncmp(dir, p, n) || p[n] != '/') return NULL;
    return p + n + 1;
}

int pkg_is_dir(const char *path)
{
    size_t n = strlen(path);
    for (unsigned i = 0; i < count; ++i)
        if (relative(path, n, items[i].path)) return 1;
    return 0;
}

void pkg_list(const char *dir, void (*emit)(const char *, int))
{
    size_t n = strlen(dir);
    for (unsigned i = 0; i < count; ++i) {
        const char *p = relative(dir, n, items[i].path);
        if (!p) continue;
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        unsigned j;
        for (j = 0; j < i; ++j) {
            const char *q = relative(dir, n, items[j].path);
            if (q && !strncmp(p, q, len) && (q[len] == '/' || !q[len])) break;
        }
        if (j != i) continue;
        char full[101], name[101];
        size_t total = (p - items[i].path) + len;
        memcpy(full, items[i].path, total);
        full[total] = 0;
        if (fs_ino(full) > 0) continue;
        if (slash && (!strcmp(full,"/bin") || !strcmp(full,"/usr") ||
                      !strcmp(full,"/usr/bin") || !strcmp(full,"/dev") ||
                      !strcmp(full,"/proc"))) continue;
        memcpy(name, p, len);
        name[len] = 0;
        emit(name, slash != NULL);
    }
}
