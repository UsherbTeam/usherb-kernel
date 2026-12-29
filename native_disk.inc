/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by packages.c for NATIVE_DESKTOP. See host/native_disk.py.
   The index and lazy object cache share a supervisor-only alias.
   Never recycle storage: a loader can hold program and interpreter pointers
   across further lookups, and multiple paths can refer to the same bytes. */
enum { NATIVE_NODES = 200000, NATIVE_INDEX = 32u << 20,
       NATIVE_OBJECT = 800u << 20, NATIVE_BYTES = (NATIVE_DISK_END_MIB - 2048u) << 20 };
#define NATIVE_BASE ((unsigned char *)(NATIVE_DISK_ALIAS_GIB * (1UL << 30)))

struct native_header {
    char magic[16];
    uint32_t nodes, objects, bytes, sectors, index_crc;
    unsigned char reserved[472];
    uint32_t header_crc;
};
struct native_node { uint32_t name, id; };
struct native_object {
    uint32_t sector, size, crc, executable, cached;
};
_Static_assert(sizeof(struct native_header) == SECTOR &&
               sizeof(struct native_node) == 8 && sizeof(struct native_object) == 20,
               "native disk format");

static const struct native_node *const native_nodes = (const void *)NATIVE_BASE;
static struct native_object *native_objects;
static unsigned native_count, native_used, native_sectors;

/* One read-only package view combines the validated IDE index and
   the immutable boot module. Count backing bytes, not cache fills. */
void pkg_native_space(unsigned long *blocks, unsigned long *files)
{
    *blocks = ((unsigned long)native_sectors * SECTOR + package_bytes + 4095) / 4096;
    *files = (unsigned long)native_count + count;
}
#include "disk_crc.h"
static struct disk_crc crc_table;

static uint32_t native_crc(const unsigned char *p, unsigned length)
{
    return disk_crc32(&crc_table, p, length);
}

static const char *native_name(unsigned i)
{
    return (const char *)NATIVE_BASE + native_nodes[i].name;
}

/* Return the first name >= path. At mount time the limit covers only
   already validated strings, so parent checks cannot read outside the index. */
static unsigned native_lower(const char *path, unsigned limit)
{
    unsigned lo = 0;
    while (lo < limit) {
        unsigned mid = lo + (limit - lo) / 2;
        if (strcmp(native_name(mid), path) < 0) lo = mid + 1;
        else limit = mid;
    }
    return lo;
}

static const struct native_node *native_find(const char *path)
{
    if (!native_count) return NULL;
    /* A walk under /usr/share/icons or a plugin directory revisits every
       parent for each stat/access/open. The mounted index never changes. */
    static unsigned hot[256];
    unsigned h = 0;
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p)
        h = h * 33u + *p;
    unsigned *slot = &hot[h & 255];
    if (*slot && !strcmp(path, native_name(*slot - 1))) return &native_nodes[*slot - 1];
    unsigned i = native_lower(path, native_count);
    if (i == native_count || strcmp(path, native_name(i))) return NULL;
    *slot = i + 1;
    return &native_nodes[i];
}

static int native_index_valid(const struct native_header *h, unsigned padded)
{
    unsigned pos = h->nodes * sizeof(*native_nodes);
    struct native_object *objects = (void *)(NATIVE_BASE + pos);
    pos += h->objects * sizeof(*objects);
    if (pos > h->bytes) return 0;
    unsigned next = 1 + padded / SECTOR;
    for (unsigned i = 0; i < h->objects; ++i) {
        const struct native_object *f = &objects[i];
        if (f->sector != next || f->size > NATIVE_OBJECT || f->executable > 1 ||
            f->cached) return 0;
        unsigned sectors = (f->size + SECTOR - 1) / SECTOR;
        if (sectors > h->sectors - next) return 0;
        next += sectors;
    }
    if (((next + 2047u) & ~2047u) != h->sectors) return 0;

    unsigned files = 0, last_parent = UINT32_MAX;
    for (unsigned i = 0; i < h->nodes; ++i) {
        const struct native_node *e = &native_nodes[i];
        if (e->name != pos || pos >= h->bytes || e->id > h->objects) return 0;
        const char *path = native_name(i);
        if (*path != '/') return 0;
        unsigned start = 1, n = 1;
        for (; n < 512 && pos + n < h->bytes; ++n) {
            unsigned char c = path[n];
            if (c == '/' || !c) {
                unsigned len = n - start;
                if (!len || len > 255 || (len == 1 && path[start] == '.') ||
                    (len == 2 && !memcmp(path + start, "..", 2))) return 0;
                if (!c) break;
                start = n + 1;
            } else if (c < 32 || c == 127) return 0;
        }
        if (n == 512 || pos + n >= h->bytes ||
            (i && strcmp(native_name(i - 1), path) >= 0)) return 0;
        if (start > 1) {
            char parent[512];
            memcpy(parent, path, start - 1);
            parent[start - 1] = 0;
            if (last_parent >= i || strcmp(native_name(last_parent), parent)) {
                unsigned j = native_lower(parent, i);
                if (j == i || native_nodes[j].id || strcmp(native_name(j), parent)) return 0;
                last_parent = j;
            }
        }
        /* Never replace the init stages or package database from this disk. */
        if (!strcmp(path, INIT_PATH) || !strcmp(path, MANIFEST) ||
            !strcmp(path, "/etc/runit") || !strncmp(path, "/etc/runit/", 11) ||
            !strncmp(path, "/usr/lib/usherb-repo/", 21)) return 0;
        if (e->id) ++files;
        pos += n + 1;
    }
    if (!files || pos != h->bytes) return 0;
    native_objects = objects;
    native_count = h->nodes;
    native_used = padded;
    native_sectors = h->sectors;
    return files;
}

int pkg_native_mount(void)
{
    static const char magic[16] = "USHERB-NATIVE-1";
    struct native_header h;
    if (native_count) return -1; /* Existing object pointers remain valid. */
    unsigned sectors = ide_native_sectors();
    if (!sectors) return 0;
    if (ide_native_read(0, 1, &h) || memcmp(h.magic, magic, sizeof magic)) return -1;
    disk_crc_init(&crc_table);
    if (h.header_crc != native_crc((const unsigned char *)&h, SECTOR - 4) ||
        h.sectors != sectors || !h.nodes || h.nodes > NATIVE_NODES ||
        !h.objects || h.objects > h.nodes || !h.bytes || h.bytes > NATIVE_INDEX)
        return -1;
    unsigned blocks = (h.bytes + SECTOR - 1) / SECTOR;
    if (blocks >= sectors || ide_native_read(1, blocks, NATIVE_BASE) ||
        native_crc(NATIVE_BASE, blocks * SECTOR) != h.index_crc) return -1;
    int files = native_index_valid(&h, blocks * SECTOR);
    return files ? files : -1;
}

static const unsigned char *native_load(const struct native_node *e, unsigned long *size)
{
    if (size) *size = 0;
    if (!e->id) return NULL;
    struct native_object *f = &native_objects[e->id - 1];
    if (!f->cached) {
        unsigned blocks = (f->size + SECTOR - 1) / SECTOR;
        if (blocks > (NATIVE_BYTES - native_used) / SECTOR) return NULL;
        unsigned char *dest = NATIVE_BASE + native_used;
        if ((blocks && ide_native_read(f->sector, blocks, dest)) ||
            native_crc(dest, f->size) != f->crc) {
            f->cached = UINT32_MAX;
            return NULL;
        }
        f->cached = native_used;
        native_used += blocks * SECTOR;
    }
    if (f->cached == UINT32_MAX) return NULL;
    if (size) *size = f->size;
    return f->size ? NATIVE_BASE + f->cached : (const unsigned char *)"";
}

/* Every pathname in the read-only Desktop index has one stable slot.
   32-bit glibc's readdir and stat reject inode numbers over UINT32_MAX.
   Do not truncate a path hash or use the deduplicated content ID: different
   names with identical bytes are not hard links, and directories have ID 0. */
enum { NATIVE_INO_BASE = 0x40000000 };
_Static_assert(NATIVE_NODES < 0x40000000, "desktop inode window");

unsigned pkg_native_ino(const char *path)
{
    const struct native_node *node = native_find(path);
    return node ? NATIVE_INO_BASE + (unsigned)(node - native_nodes) : 0;
}

/* As in home_listing_id(), the directory callback is synchronous. */
static unsigned native_dirent;
unsigned pkg_native_listing_ino(void) { return native_dirent; }

static void native_list(const char *dir, void (*emit)(const char *, int))
{
    if (!native_count) return;
    char prefix[512];
    size_t n = strlen(dir);
    if (!n || n >= sizeof prefix - 1) return;
    memcpy(prefix, dir, n);
    if (n > 1) prefix[n++] = '/';
    prefix[n] = 0;
    unsigned i = native_lower(prefix, native_count);
    if (i == native_count || strncmp(native_name(i), prefix, n)) return;
    int on_disk = fs_is_dir(dir) == 0;
    for (; i < native_count; ++i) {
        const char *path = native_name(i);
        if (strncmp(path, prefix, n)) break;
        const char *slash = strchr(path + n, '/');
        if (slash) {
            /* Only direct children are visible. All descendants beginning
               with "name/" precede "name0". Skip the entire sorted range
               without losing sibling names like "name.png" or "name0". */
            char after[512];
            size_t len = slash - path;
            memcpy(after, path, len);
            after[len] = '/' + 1;
            after[len + 1] = 0;
            i = native_lower(after, native_count) - 1;
            continue;
        }
        if (!strcmp(path, "/bin") || !strcmp(path, "/usr") ||
            !strcmp(path, "/usr/bin") || !strcmp(path, "/dev") ||
            !strcmp(path, "/proc") || (on_disk && fs_ino(path) > 0)) continue;
        native_dirent = NATIVE_INO_BASE + i;
        emit(path + n, !native_nodes[i].id);
        native_dirent = 0;
    }
}
