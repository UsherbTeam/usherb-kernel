/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional, single-writer IDE 1:0 filesystem for /home and /tmp.
   Only host/home_disk.py creates volumes. All storage is little-endian. */
#ifdef NATIVE_DESKTOP
#include "home.h"
#include "ide.h"
#include <stdint.h>
#include <string.h>

enum {
    FILE_PAGES = 3072, MAP_PAGES = 512, PAGES = FILE_PAGES + MAP_PAGES,
    FILES = FILE_PAGES * 3, BLOCKS = MAP_PAGES * 126, NONE = 65535,
    V1_BLOCK = 32 << 10, V2_BLOCK = 128 << 10, RESERVED_BLOCKS = 1024,
    REG = 1, DIR = 2, NAME_BUCKETS = 16384, MAP_BUCKETS = 65536
};

/* A selector bit identifies the active copy of each metadata page.
   Only the selector itself must fit into one atomic sector write. */
struct selector {
    char magic[16];
    uint64_t generation;
    uint8_t side[PAGES / 8], reserved[36];
    uint32_t crc;
};
struct inode {
    uint32_t parent, type, size;
    char name[256];
};
struct block { uint16_t owner, logical; uint32_t crc; };
struct page {
    union {
        /* Mode words use padding in existing inode pages. Zero indicates
           a volume created before modes were recorded. */
        struct {
            struct inode files[3];
            uint16_t modes[3];
            /* Only v2 uses these words. Keep the 268-byte inode and all
               existing offsets unchanged on both versions. */
            uint16_t size_high[3];
        };
        struct block blocks[126];
    } u;
    uint32_t index, reserved[2], crc;
};
struct volume {
    struct page page[PAGES];
    struct selector active;
    unsigned dirty_count, available, retired;
    uint8_t dirty[PAGES];
    uint16_t changed[PAGES], free[BLOCKS], pending[BLOCKS];
    uint16_t names[NAME_BUCKETS], sibling[FILES + 1];
    uint16_t maps[MAP_BUCKETS], next[BLOCKS], allocated[FILES + 1];
    uint32_t crc_table[256];
    /* Last verified data block, shared by successive 4 KiB mmap reads. */
    unsigned cached;
    uint8_t buf[V2_BLOCK];
};
_Static_assert(sizeof(struct selector) == 512 && sizeof(struct page) == 1024 &&
               sizeof(struct inode) == 268 && sizeof(struct block) == 8,
               "home disk layout");
/* A uint16_t logical block number covers a file as large as the disk.
   Physical data block ids never reach the sentinel value NONE. */
_Static_assert(BLOCKS < NONE && RESERVED_BLOCKS + BLOCKS == 65536 &&
               65536 * (V1_BLOCK / 512) == HOME_V1_SECTORS &&
               65536 * (V2_BLOCK / 512) == HOME_V2_SECTORS &&
               4 + 4 * PAGES <= RESERVED_BLOCKS * (V1_BLOCK / 512),
               "home disk capacity");
/* [310,315) MiB here; [315,316) MiB belongs to the ext2 cache in fs.c. */
_Static_assert(sizeof(struct volume) <= (5u << 20), "home scratch space");

static struct volume *const vol = (void *)(310UL << 20);
static int mounted;
static unsigned block_bytes;
static unsigned long file_limit;

unsigned home_block_size(void) { return block_bytes; }

unsigned home_sectors(unsigned id)
{
    if (mounted <= 0 || !id || id > FILES) return 0;
    return vol->allocated[id] * (block_bytes / 512);
}

static unsigned data_lba(unsigned b)
{
    return (RESERVED_BLOCKS + b) * (block_bytes / 512);
}

static uint32_t checksum(const void *data, unsigned n)
{
    const uint8_t *p = data;
    uint32_t c = ~0u;
    while (n--) c = vol->crc_table[(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}

static struct inode *node(unsigned id)
{
    return &vol->page[(id - 1) / 3].u.files[(id - 1) % 3];
}

static struct block *block(unsigned b)
{
    return &vol->page[FILE_PAGES + b / 126].u.blocks[b % 126];
}

static void mark(unsigned page)
{
    if (!vol->dirty[page]) {
        vol->dirty[page] = 1;
        vol->changed[vol->dirty_count++] = page;
    }
}

static void touch(unsigned id) { mark((id - 1) / 3); }
static void touch_block(unsigned b) { mark(FILE_PAGES + b / 126); }

static uint16_t *size_high(unsigned id)
{
    return &vol->page[(id - 1) / 3].u.size_high[(id - 1) % 3];
}

static unsigned long file_size(unsigned id)
{
    unsigned long hi = block_bytes == V2_BLOCK ? *size_high(id) : 0;
    return (hi << 32) | node(id)->size;
}

static void set_size(unsigned id, unsigned long bytes)
{
    node(id)->size = (uint32_t)bytes;
    if (block_bytes == V2_BLOCK) *size_high(id) = bytes >> 32;
    touch(id);
}

static int failed(void)
{
    /* Do not fall through to the underlying ext2 paths after an I/O error. */
    mounted = -1;
    return -5;
}

static unsigned bank(unsigned i)
{
    return (vol->active.side[i / 8] >> (i % 8)) & 1;
}

static unsigned page_lba(unsigned i)
{
    return 4 + 2 * (i + bank(i) * PAGES);
}

static int commit(void)
{
    struct selector *s = &vol->active;
    if (!vol->dirty_count) return 0;
    if (!++s->generation) return failed();
    for (unsigned j = 0; j < vol->dirty_count; ++j) {
        unsigned i = vol->changed[j];
        struct page *p = &vol->page[i];
        p->crc = checksum(p, sizeof(*p) - 4);
        s->side[i / 8] ^= 1u << (i % 8);
        if (ide_home_transfer(page_lba(i), 2, p, 1)) return failed();
        vol->dirty[i] = 0;
    }
    s->crc = checksum(s, sizeof(*s) - 4);
    if (ide_home_flush() || ide_home_transfer(1 + (s->generation & 1), 1, s, 1) ||
        ide_home_flush()) return failed();

    /* Old data blocks are reusable only once the new selector is durable. */
    while (vol->retired) vol->free[vol->available++] = vol->pending[--vol->retired];
    vol->dirty_count = 0;
    return 0;
}

static int valid_name(const char *s)
{
    return *s && !strchr(s, '/') && strcmp(s, ".") && strcmp(s, "..");
}

static uint16_t *find_child(unsigned parent, const char *name)
{
    unsigned h = parent;
    for (const uint8_t *s = (const uint8_t *)name; *s; ++s) h = h * 33u + *s;
    uint16_t *entry = &vol->names[h % NAME_BUCKETS];
    while (*entry) {
        struct inode *n = node(*entry);
        if (n->parent == parent && !strcmp(n->name, name)) break;
        entry = &vol->sibling[*entry];
    }
    return entry;
}

static uint16_t *find_block(unsigned id, unsigned logical)
{
    uint16_t *entry = &vol->maps[(id * 49157u + logical) % MAP_BUCKETS];
    while (*entry != NONE) {
        struct block *b = block(*entry);
        if (b->owner == id && b->logical == logical) break;
        entry = &vol->next[*entry];
    }
    return entry;
}

/* Return the length of the path below ancestor, including each slash.
   All names and parent indices have been checked before this traversal.
   With ancestor 0 this also detects cycles and unrepresentable paths. */
static int suffix(unsigned id, unsigned ancestor)
{
    unsigned len = 0;
    while (id && id != ancestor) {
        struct inode *n = node(id);
        len += 1 + strlen(n->name);
        if (len >= 512) return -36;
        id = n->parent;
    }
    return id == ancestor ? (int)len : -2;
}

static int build_indexes(void)
{
    for (unsigned id = 1; id <= FILES; ++id) {
        struct inode *n = node(id);
        if (!n->type) {
            if (id <= 2) return -1;
            continue;
        }
        unsigned long bytes = file_size(id);
        if (n->name[255] || !valid_name(n->name) ||
            (n->type != REG && n->type != DIR) || bytes > file_limit ||
            (n->type == DIR && bytes)) return -1;
        if (id <= 2) {
            if (n->parent || n->type != DIR ||
                strcmp(n->name, id == 1 ? "home" : "tmp")) return -1;
        } else if (!n->parent || n->parent > FILES || node(n->parent)->type != DIR)
            return -1;
        uint16_t *entry = find_child(n->parent, n->name);
        if (*entry) return -1;
        *entry = id;
    }
    for (unsigned id = 1; id <= FILES; ++id)
        if (node(id)->type && suffix(id, 0) < 0) return -1;

    memset(vol->maps, 0xff, sizeof vol->maps);
    for (unsigned b = BLOCKS; b--;) {
        const struct block *m = block(b);
        if (!m->owner) {
            vol->free[vol->available++] = b;
            continue;
        }
        if (m->owner > FILES || node(m->owner)->type != REG ||
            (unsigned long)m->logical * block_bytes >= file_size(m->owner)) return -1;
        uint16_t *entry = find_block(m->owner, m->logical);
        if (*entry != NONE) return -1;
        *entry = b;
        vol->next[b] = NONE;
        ++vol->allocated[m->owner];
    }
    return vol->available ? 0 : -1;
}

int home_mount(void)
{
    static const char tag_v1[16] = "USHERB-HOME-MAP", tag_v2[16] = "USHERB-HOME-M2";
    mounted = 0;
    int sectors = ide_home_probe();
    if (sectors <= 0) return sectors;
    if (sectors != HOME_V1_SECTORS && sectors != HOME_V2_SECTORS) return -1;
    block_bytes = sectors == HOME_V2_SECTORS ? V2_BLOCK : V1_BLOCK;
    file_limit = (unsigned long)sectors * 512;
    const char *tag = sectors == HOME_V2_SECTORS ? tag_v2 : tag_v1;
    memset(vol, 0, sizeof *vol);
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t x = i;
        for (int j = 0; j < 8; ++j) x = (x >> 1) ^ ((x & 1) ? 0xedb88320u : 0);
        vol->crc_table[i] = x;
    }

    int found = 0;
    for (unsigned j = 0; j < 2; ++j) {
        struct selector s;
        if (ide_home_transfer(1 + j, 1, &s, 0)) return -1;
        if (memcmp(s.magic, tag, sizeof s.magic) || (s.generation & 1) != j ||
            s.crc != checksum(&s, sizeof s - 4)) continue;
        if (!found || vol->active.generation < s.generation) vol->active = s;
        found = 1;
    }
    if (!found) return -1;
    for (unsigned i = 0; i < PAGES;) {
        unsigned end = i + 1;
        while (end < PAGES && bank(end) == bank(i)) ++end;
        if (ide_home_transfer(page_lba(i), 2 * (end - i), &vol->page[i], 0)) return -1;
        for (; i < end; ++i) {
            struct page *p = &vol->page[i];
            if (p->index != i || p->crc != checksum(p, sizeof(*p) - 4)) return -1;
        }
    }
    if (build_indexes()) return -1;
    mounted = 1;
    return 1;
}

unsigned long home_free(void)
{
    /* A replacement block must be available even when otherwise full. */
    return mounted > 0 && vol->available ? (vol->available - 1UL) * block_bytes : 0;
}

int home_path(const char *p)
{
    return mounted && ((!strncmp(p, "/home", 5) && (!p[5] || p[5] == '/')) ||
                       (!strncmp(p, "/tmp", 4) && (!p[4] || p[4] == '/')));
}

/* Resolve an existing inode, or provide the parent ID and basename of
   a final missing component for create/rename. */
static int resolve(const char *p, unsigned *parent, const char **name)
{
    if (!home_path(p)) return -18;
    if (mounted < 0) return -5;
    if (strlen(p) >= 512) return -36;
    unsigned dir = 0;
    const char *s = p + 1;
    for (;;) {
        const char *slash = strchr(s, '/');
        unsigned len = slash ? (unsigned)(slash - s) : strlen(s);
        if (len >= 256) return -36;
        char component[256];
        memcpy(component, s, len);
        component[len] = 0;
        if (!valid_name(component)) return -22;
        unsigned id = *find_child(dir, component);
        if (!slash) {
            if (parent) *parent = dir;
            if (name) *name = s;
            return id ? (int)id : -2;
        }
        if (!id) return -2;
        if (node(id)->type != DIR) return -20;
        dir = id;
        s = slash + 1;
    }
}

int home_ino(const char *p) { return resolve(p, 0, 0); }

int home_stat(const char *p, unsigned long *size)
{
    int id = home_ino(p);
    if (id < 0) return id;
    if (size) *size = file_size(id);
    return node(id)->type == DIR;
}

int home_list(const char *p, void (*emit)(const char *, int))
{
    int dir = home_ino(p);
    if (dir < 0) return dir;
    if (node(dir)->type != DIR) return -20;
    for (unsigned i = 3; i <= FILES; ++i) {
        struct inode *n = node(i);
        if (n->type && n->parent == (unsigned)dir) emit(n->name, n->type == DIR);
    }
    return 0;
}

static void link_name(unsigned id, unsigned parent, const char *name)
{
    struct inode *n = node(id);
    n->parent = parent;
    memset(n->name, 0, sizeof n->name);
    strcpy(n->name, name);
    *find_child(parent, name) = id;
    vol->sibling[id] = 0;
    touch(id);
}

static void unlink_name(unsigned id)
{
    struct inode *n = node(id);
    *find_child(n->parent, n->name) = vol->sibling[id];
    touch(id);
}

static uint16_t *mode_word(unsigned id)
{
    return &vol->page[(id-1)/3].u.modes[(id-1)%3];
}

unsigned home_mode(unsigned id)
{
    if (!id || id > FILES) return 0;
    unsigned bits = *mode_word(id);
    if (bits & 0x8000) return bits & 07777;
    if (id == 2) return 01777;
    return node(id)->type == DIR ? 0755 : 0644;
}

/* Internal session-directory marker in a previously unused bit. Neither
   the inode layout nor the nine permissions and special mode bits change.
   User-supplied modes cannot claim an existing or newly created path. */
enum { SESSION_DIR = 0x4000 };

int home_chmod(const char *p, unsigned mode)
{
    int id = home_ino(p);
    if (id < 0) return id;
    if (!id) return -2;
    uint16_t value = 0x8000 | (*mode_word(id) & SESSION_DIR) | (mode & 07777);
    if (*mode_word(id) == value) return 0;
    *mode_word(id) = value;
    touch(id);
    return commit();
}

static int create_node(const char *p, int directory, unsigned mode, unsigned marker)
{
    unsigned parent = 0;
    const char *name = 0;
    int r = resolve(p, &parent, &name);
    if (r > 0) return -17;
    if (r != -2 || !parent) return r;
    for (unsigned id = 3; id <= FILES; ++id) {
        struct inode *n = node(id);
        if (n->type) continue;
        n->type = directory ? DIR : REG;
        *mode_word(id) = 0x8000 | marker | (mode & 07777);
        set_size(id, 0);
        link_name(id, parent, name);
        return commit();
    }
    return -28;
}

int home_create(const char *p, int directory, unsigned mode)
{
    return create_node(p, directory, mode, 0);
}

int home_session_dir(const char *p, int create)
{
    int id = home_ino(p);
    if (id == -2 && create) return create_node(p, 1, 0700, SESSION_DIR);
    if (id < 0) return id;
    return id && node(id)->type == DIR && (*mode_word(id) & 0xc000) == 0xc000 ? 0 : -17;
}

static void retire(unsigned b)
{
    struct block *m = block(b);
    *find_block(m->owner, m->logical) = vol->next[b];
    --vol->allocated[m->owner];
    memset(m, 0, sizeof *m);
    touch_block(b);
    vol->pending[vol->retired++] = b;
    if (vol->cached == b + 1) vol->cached = 0;
}

static void discard(unsigned id, unsigned first)
{
    for (unsigned b = 0; b < BLOCKS; ++b) {
        struct block *m = block(b);
        if (m->owner == id && m->logical >= first) retire(b);
    }
}

static int remove_node(unsigned id, int directory)
{
    if (id <= 2 || (*mode_word(id) & SESSION_DIR)) return -16;
    struct inode *n = node(id);
    if (n->type == DIR) {
        if (!directory) return -21;
        for (unsigned i = 3; i <= FILES; ++i)
            if (node(i)->type && node(i)->parent == id) return -39;
    } else {
        if (directory) return -20;
        discard(id, 0);
    }
    unlink_name(id);
    *mode_word(id) = 0;
    set_size(id, 0);
    memset(n, 0, sizeof *n);
    return 0;
}

int home_unlink(const char *p, int directory)
{
    int id = home_ino(p);
    if (id < 0) return id;
    int r = remove_node(id, directory);
    return r ? r : commit();
}

int home_rename(const char *old, const char *to)
{
    int id = home_ino(old);
    if (id < 0) return id;
    if (id <= 2 || (*mode_word(id) & SESSION_DIR)) return -16;
    unsigned parent = 0;
    const char *name = 0;
    int dst = resolve(to, &parent, &name);
    if (dst == id) return 0;
    if (dst < 0 && (dst != -2 || !parent)) return dst;
    if (!parent) return -16;
    int directory = node(id)->type == DIR;
    if (directory) {
        if (suffix(parent, id) >= 0) return -22;
        unsigned len = strlen(to);
        for (unsigned i = 3; i <= FILES; ++i) {
            if (!node(i)->type) continue;
            int extra = suffix(i, id);
            if (extra >= 0 && len + (unsigned)extra >= 512) return -36;
        }
    }
    if (dst > 0) {
        int r = remove_node(dst, directory);
        if (r) return r;
    }
    unlink_name(id);
    link_name(id, parent, name);
    return commit();
}

static int read_block(unsigned b)
{
    if (vol->cached == b + 1) return 0;
    vol->cached = 0;
    if (b == NONE) {
        memset(vol->buf, 0, block_bytes);
        return 0;
    }
    if (ide_home_transfer(data_lba(b), block_bytes / 512, vol->buf, 0) ||
        checksum(vol->buf, block_bytes) != block(b)->crc) return failed();
    vol->cached = b + 1;
    return 0;
}

/* Data is never overwritten in place. The caller retains one spare free
   block and flushes pending replacements before consuming that spare. */
static int write_block(unsigned id, unsigned logical, unsigned old)
{
    if (!vol->available || (old == NONE && vol->available == 1)) return -28;
    unsigned b = vol->free[--vol->available];
    if (ide_home_transfer(data_lba(b), block_bytes / 512, vol->buf, 1))
        return failed();
    if (old != NONE) retire(old);
    struct block *m = block(b);
    ++vol->allocated[id];
    m->owner = id;
    m->logical = logical;
    m->crc = checksum(vol->buf, block_bytes);
    *find_block(id, logical) = b;
    vol->next[b] = NONE;
    touch_block(b);
    vol->cached = b + 1;
    return 0;
}

int home_truncate(const char *p, unsigned long size)
{
    int id = home_ino(p);
    if (id < 0) return id;
    struct inode *n = node(id);
    if (n->type != REG) return -21;
    if (size > file_limit) return -27;
    unsigned long previous = file_size(id);
    if (size == previous) return 0;
    if (size < previous) {
        if (size % block_bytes) {
            unsigned logical = size / block_bytes;
            unsigned old = *find_block(id, logical);
            if (old != NONE) {
                if (read_block(old)) return -5;
                vol->cached = 0;
                memset(vol->buf + size % block_bytes, 0, block_bytes - size % block_bytes);
                int r = write_block(id, logical, old);
                if (r) return r;
            }
        }
        discard(id, (size + block_bytes - 1) / block_bytes);
    }
    set_size(id, size);
    return commit();
}

long home_read(const char *p, unsigned long offset, void *data, unsigned long bytes)
{
    int id = home_ino(p);
    if (id < 0) return id;
    struct inode *n = node(id);
    if (n->type != REG) return -21;
    unsigned long size = file_size(id);
    if (offset >= size) return 0;
    if (bytes > size - offset) bytes = size - offset;
    unsigned long done = 0;
    while (done < bytes) {
        unsigned pos = offset % block_bytes, len = block_bytes - pos;
        if (len > bytes - done) len = bytes - done;
        unsigned b = *find_block(id, offset / block_bytes);
        if (b == NONE) memset((uint8_t *)data + done, 0, len);
        else {
            if (read_block(b)) return done ? (long)done : -5;
            memcpy((uint8_t *)data + done, vol->buf + pos, len);
        }
        offset += len;
        done += len;
    }
    return done;
}

long home_write(const char *p, unsigned long offset, const void *data, unsigned long bytes)
{
    int id = home_ino(p);
    if (id < 0) return id;
    struct inode *n = node(id);
    if (n->type != REG) return -21;
    if (!bytes) return 0;
    if (offset >= file_limit || bytes > file_limit - offset) return -27;
    unsigned long done = 0, durable = 0;
    while (done < bytes) {
        unsigned logical = offset / block_bytes, pos = offset % block_bytes, len = block_bytes - pos;
        if (len > bytes - done) len = bytes - done;
        unsigned old = *find_block(id, logical);
        if (vol->available <= 1 && vol->retired) {
            if (commit()) return durable ? (long)durable : -5;
            durable = done;
        }
        if (old == NONE && vol->available <= 1) break;
        if (len != block_bytes && read_block(old)) return durable ? (long)durable : -5;
        vol->cached = 0;
        memcpy(vol->buf + pos, (const uint8_t *)data + done, len);
        int r = write_block(id, logical, old);
        if (r) return durable ? (long)durable : r;
        done += len;
        offset += len;
        if (offset > file_size(id)) set_size(id, offset);
    }
    if (commit()) return durable ? (long)durable : -5;
    return done ? (long)done : -28;
}
#endif
