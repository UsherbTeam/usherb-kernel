/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional, single-writer IDE 1:0 filesystem for /home and /tmp.
   Only host/home_disk.py creates volumes. All storage is little-endian. */
#ifdef NATIVE_DESKTOP
#include "home.h"
#include "disk_crc.h"
#include "ide.h"
#include "vfs.h"
#include "runtime.h"
#include <stdint.h>
#include <string.h>

enum {
    FILE_PAGES = 3072, MAP_PAGES = 512, PAGES = FILE_PAGES + MAP_PAGES,
    EXTRA = 9 * 1024, M3_PAGES = PAGES + EXTRA,
    TAIL = 8 * 1024, TOTAL = M3_PAGES + TAIL, FILES = (TOTAL - MAP_PAGES) * 3,
    /* Keep all original M1..M3 sector offsets. M4 appends two banks
       after the pair of three-sector M3 bitmaps. */
    EXTRA_MAP_LBA = 4 + 4 * M3_PAGES, TAIL_LBA = EXTRA_MAP_LBA + 6,
    TAIL_MAP_LBA = TAIL_LBA + 4 * TAIL,
    BLOCKS = MAP_PAGES * 126, NONE = 65535,
    V1_BLOCK = 32 << 10, V2_BLOCK = 128 << 10, RESERVED_BLOCKS = 1024,
    REG = 1, DIR = 2, LINK = 3, HARD = 4, NAME_BUCKETS = 65536, MAP_BUCKETS = 65536
};

/* A selector bit identifies the active copy of each metadata page.
   Only the selector itself must fit into one atomic sector write. */
struct selector {
    char magic[16];
    uint64_t generation;
    uint8_t side[PAGES / 8];
    /* M3 and later. Select each bitmap independently, so a change to
       old names does not incur any extra bitmap writes after M3. */
    uint32_t extra_crc;
    uint8_t extra_bank, reserved[3];
    /* M4 only, in former padding, at byte offsets 480 and 484. */
    uint32_t tail_crc;
    uint8_t tail_bank, reserved_tail[23];
    uint32_t crc;
};
struct extra_selector { uint8_t side[3 * 512]; };
struct tail_selector { uint8_t side[2 * 512]; };
struct prefix {
    /* At most one short physical block per inode. 0 means no short block. */
    uint16_t logical, sectors;
};
struct inode {
    /* Since M3, HARD is an additional name. Its size holds the REG inode ID,
       never a path or a chain. All other per-file fields are zero and
       only the REG inode owns data. Older readers reject unknown types. */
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
            /* Since M2. Preserve the original 268-byte inode and offsets. */
            uint16_t size_high[3];
            /* M3 metadata in formerly unused padding. */
            struct prefix short_block[3];
            uint32_t pad;
            unsigned long times[3][6];
        };
        struct block blocks[126];
    } u;
    uint32_t index, reserved[2], crc;
};
struct volume {
    struct page page[PAGES];
    struct selector active;
    unsigned dirty_count, available, retired;
    struct extra_selector extra;
    struct tail_selector tail;
    unsigned unused, first_free, links, last_used;
    uint8_t dirty[TOTAL];
    uint16_t changed[TOTAL], free[BLOCKS], pending[BLOCKS];
    uint16_t maps[MAP_BUCKETS], next[BLOCKS];
    struct disk_crc crc_table;
    /* Tags are physical block IDs plus one. Only the initialized prefix
       of a short block is valid. Keep archive input and link resolution
       independent from the output buffer, even for alternating 4 KiB I/O. */
    unsigned cached, input[2], victim;
    uint8_t buf[V2_BLOCK], read_buf[2][V2_BLOCK];
};
/* Reconstructed from validated metadata. Use a larger name hash table
   to keep the load factor below 1 even on a full M4 volume. */
struct path_entry {
    uint64_t epoch;
    uint16_t length, basename, inode;
    char path[512];
};

struct home_indexes {
    /* Positive exact paths only. Cache the directory entry, never
       permissions, the hard-link owner, file sizes or mount lookups. */
    uint64_t name_epoch;
    struct path_entry recent[64];
    uint16_t child[FILES + 1], peer[FILES + 1], allocated[FILES + 1];
    uint16_t names[NAME_BUCKETS], sibling[FILES + 1];
    /* Additional names form a doubly linked list headed by their REG. */
    uint16_t next_name[FILES + 1], prev_name[FILES + 1], alias_count[FILES + 1];
};
_Static_assert(sizeof(struct selector) == 512 && sizeof(struct page) == 1024 &&
               __builtin_offsetof(struct selector, extra_crc) == 472 &&
               __builtin_offsetof(struct selector, tail_crc) == 480 &&
               sizeof(struct inode) == 268 && sizeof(struct block) == 8,
               "home disk layout");
/* A uint16_t logical block number covers a file as large as the disk.
   Physical data block ids never reach the sentinel value NONE. */
_Static_assert(BLOCKS < NONE && RESERVED_BLOCKS + BLOCKS == 65536 &&
               65536 * (V1_BLOCK / 512) == HOME_V1_SECTORS &&
               65536 * (V2_BLOCK / 512) == HOME_V2_SECTORS &&
               4 + 4 * PAGES <= RESERVED_BLOCKS * (V1_BLOCK / 512) &&
               TAIL_MAP_LBA + 4 <= RESERVED_BLOCKS * (V2_BLOCK / 512) &&
               EXTRA <= 8 * sizeof(struct extra_selector) &&
               TAIL == 8 * sizeof(struct tail_selector) && FILES < NONE && TOTAL < NONE,
               "home disk capacity");
/* [310,315) MiB here; [315,316) MiB belongs to the ext2 cache in fs.c. */
_Static_assert(sizeof(struct volume) <= (5u << 20), "home scratch space");

static struct volume *const vol = (void *)(310UL << 20);
/* No pointers to either supervisor-only region are lent to a caller. */
#define INDEX_BASE (VFS_HOME_START + (EXTRA + TAIL) * sizeof(struct page))
_Static_assert(INDEX_BASE + sizeof(struct home_indexes) <= VFS_IPC_END,
               "extra Home pages and indexes overlap shared memory");
static struct page *const extended = (void *)VFS_HOME_START;
static struct home_indexes *const indices = (void *)INDEX_BASE;
static int mounted;
static unsigned format;
static unsigned limit, listing_id;
unsigned home_capacity(void) { return limit; }
unsigned home_free_inodes(void) { return vol->unused; }
unsigned home_listing_id(void) { return listing_id; }
int home_extended(void) { return format >= 3; }
static unsigned block_bytes;
static unsigned long file_limit;

unsigned home_block_size(void) { return block_bytes; }

unsigned home_sectors(unsigned id)
{
    if (mounted <= 0 || !id || id > limit) return 0;
    return indices->allocated[id] * (block_bytes / 512);
}

static unsigned data_lba(unsigned b)
{
    return (RESERVED_BLOCKS + b) * (block_bytes / 512);
}

static uint32_t checksum(const void *data, unsigned n)
{
    return disk_crc32(&vol->crc_table, data, n);
}

static unsigned inode_page(unsigned id)
{
    unsigned i = (id - 1) / 3;
    return i < FILE_PAGES ? i : i + MAP_PAGES;
}

static struct page *metadata(unsigned i)
{
    return i < PAGES ? &vol->page[i] : &extended[i - PAGES];
}

static struct inode *node(unsigned id)
{
    return &metadata(inode_page(id))->u.files[(id - 1) % 3];
}

int home_is_link(unsigned id)
{
    return id && id <= limit && node(id)->type == LINK;
}

static struct prefix *short_block(unsigned id)
{
    return &metadata(inode_page(id))->u.short_block[(id - 1) % 3];
}

static unsigned long *timestamps(unsigned id)
{
    return metadata(inode_page(id))->u.times[(id - 1) % 3];
}

void home_times(unsigned id, unsigned long times[6])
{
    if (format >= 3 && id && id <= limit) memcpy(times, timestamps(id), 6 * sizeof(long));
}

static void stamp(unsigned id, unsigned mask)
{
    if (format < 3) return;
    unsigned long now = runtime_realtime_ms();
    if (!now) return;
    unsigned long *t = timestamps(id);
    for (unsigned i = 0; i < 3; ++i)
        if (mask & (1u << i)) {
            t[i * 2] = now / 1000;
            t[i * 2 + 1] = now % 1000 * 1000000;
        }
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

/* A short list of identities for files currently being mapped. An
   eviction, metadata change or remount can only cause a cache miss.
   Never reuse a key, even if an inode number is recycled or the current
   disk did not advance its selector after an I/O failure. */
struct image_epoch { unsigned inode; unsigned long key; };
static struct image_epoch epochs[512];
static unsigned long image_serial;

unsigned long home_image_key(unsigned id)
{
    if (mounted != 1 || format < 3 || !id || id > limit || node(id)->type != REG)
        return 0;
    struct image_epoch *slot = &epochs[id % 512];
    if (slot->inode != id) {
        if (image_serial == ~0UL) return 0;
        *slot = (struct image_epoch){id, ++image_serial};
    }
    return slot->key;
}

static void touch(unsigned id)
{
    struct image_epoch *slot = &epochs[id % 512];
    if (slot->inode == id) slot->inode = 0;
    mark(inode_page(id));
}
static void touch_block(unsigned b) { mark(FILE_PAGES + b / 126); }

static uint16_t *size_high(unsigned id)
{
    return &metadata(inode_page(id))->u.size_high[(id - 1) % 3];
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

static uint8_t *side_byte(unsigned i)
{
    if (i < PAGES) return &vol->active.side[i / 8];
    if (i < M3_PAGES) return &vol->extra.side[(i - PAGES) / 8];
    return &vol->tail.side[(i - M3_PAGES) / 8];
}

static unsigned bank(unsigned i) { return (*side_byte(i) >> (i % 8)) & 1; }

static unsigned extra_lba(const struct selector *s)
{
    return EXTRA_MAP_LBA + 3 * s->extra_bank;
}

static unsigned tail_lba(const struct selector *s)
{
    return TAIL_MAP_LBA + 2 * s->tail_bank;
}

static unsigned page_lba(unsigned i)
{
    if (i < PAGES) return 4 + 2 * (i + bank(i) * PAGES);
    if (i < M3_PAGES) return 4 + 4 * PAGES + 2 * (i - PAGES + bank(i) * EXTRA);
    return TAIL_LBA + 2 * (i - M3_PAGES + bank(i) * TAIL);
}

static int commit(void)
{
    struct selector *s = &vol->active;
    if (!vol->dirty_count) return 0;
    if (!++s->generation) return failed();
    int extra_dirty = 0, tail_dirty = 0;
    for (unsigned j = 0; j < vol->dirty_count; ++j) {
        unsigned i = vol->changed[j];
        struct page *p = metadata(i);
        p->crc = checksum(p, sizeof(*p) - 4);
        *side_byte(i) ^= 1u << (i % 8);
        if (i >= M3_PAGES) tail_dirty = 1;
        else if (i >= PAGES) extra_dirty = 1;
        if (ide_home_transfer(page_lba(i), 2, p, 1)) return failed();
        vol->dirty[i] = 0;
    }
    if (extra_dirty) {
        s->extra_bank ^= 1;
        s->extra_crc = checksum(&vol->extra, sizeof vol->extra);
        if (ide_home_transfer(extra_lba(s), 3, &vol->extra, 1)) return failed();
    }
    if (tail_dirty) {
        s->tail_bank ^= 1;
        s->tail_crc = checksum(&vol->tail, sizeof vol->tail);
        if (ide_home_transfer(tail_lba(s), 2, &vol->tail, 1)) return failed();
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
    uint16_t *entry = &indices->names[h % NAME_BUCKETS];
    while (*entry) {
        struct inode *n = node(*entry);
        if (n->parent == parent && !strcmp(n->name, name)) break;
        entry = &indices->sibling[*entry];
    }
    return entry;
}

/* M3 reserves physical space without exposing the previous owner's bytes.
   NONE cannot be an inode number. In an unwritten mapping it replaces the
   owner, and the unused data CRC field carries the inode until first write.
   The complete metadata page, including these fields, still has a CRC. */
static unsigned block_owner(const struct block *m)
{
    return m->owner == NONE ? m->crc : m->owner;
}

static int hole(unsigned b) { return b == NONE || block(b)->owner == NONE; }

static uint16_t *find_block(unsigned id, unsigned logical)
{
    uint16_t *entry = &vol->maps[(id * 49157u + logical) % MAP_BUCKETS];
    while (*entry != NONE) {
        struct block *b = block(*entry);
        if (block_owner(b) == id && b->logical == logical) break;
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

static uint16_t *mode_word(unsigned id)
{
    return &metadata(inode_page(id))->u.modes[(id-1)%3];
}

/* Internal session-directory marker in a previously unused bit. Neither
   the inode layout nor the nine permissions and special mode bits change.
   User-supplied modes cannot claim an existing or newly created path. */
enum { SESSION_DIR = 0x4000 };

/* Never join /home to /tmp or a private session to a different tree.
   Called only after parent chains have been validated by suffix(). */
static unsigned link_domain(unsigned dir)
{
    while (dir > 2 && (*mode_word(dir) & 0xc000) != (0x8000 | SESSION_DIR))
        dir = node(dir)->parent;
    return dir;
}

static unsigned canonical(unsigned id)
{
    return node(id)->type == HARD ? node(id)->size : id;
}

unsigned home_nlink(unsigned id)
{
    if (mounted <= 0 || !id || id > limit || !node(id)->type) return 0;
    return 1u + indices->alias_count[canonical(id)];
}

static void add_alias(unsigned id)
{
    unsigned owner = node(id)->size, next = indices->next_name[owner];
    indices->prev_name[id] = owner;
    indices->next_name[id] = next;
    if (next) indices->prev_name[next] = id;
    indices->next_name[owner] = id;
    ++indices->alias_count[owner];
}

static void drop_alias(unsigned id)
{
    unsigned owner = node(id)->size;
    unsigned prev = indices->prev_name[id], next = indices->next_name[id];
    indices->next_name[prev] = next;
    if (next) indices->prev_name[next] = prev;
    indices->prev_name[id] = indices->next_name[id] = 0;
    --indices->alias_count[owner];
    stamp(owner, 4);
    touch(owner);
}

static int build_indexes(void)
{
    for (unsigned id = limit; id; --id) {
        struct inode *n = node(id);
        if (!n->type) {
            if (id <= 2) return -1;
            indices->sibling[id] = vol->first_free;
            vol->first_free = id;
            ++vol->unused;
            continue;
        }
        if (!vol->last_used) vol->last_used = id; /* descending scan */
        unsigned long bytes = file_size(id);
        if (n->name[255] || !valid_name(n->name) ||
            (n->type != REG && n->type != DIR && !(format >= 3 && (n->type == LINK || n->type == HARD))) ||
            bytes > file_limit || (n->type == DIR && bytes)) return -1;
        if (n->type == LINK) {
            if (!bytes || bytes >= 512) return -1;
            ++vol->links;
        }
        if (format >= 3) {
            struct prefix *p = short_block(id);
            if (p->sectors >= block_bytes / 512) return -1;
            for (unsigned k = 1; k < 6; k += 2)
                if (timestamps(id)[k] >= 1000000000) return -1;
        }
        if (id <= 2) {
            if (n->parent || n->type != DIR ||
                strcmp(n->name, id == 1 ? "home" : "tmp")) return -1;
        } else if (!n->parent || n->parent > limit || node(n->parent)->type != DIR)
            return -1;
        uint16_t *entry = find_child(n->parent, n->name);
        if (*entry) return -1;
        *entry = id;
        indices->peer[id] = indices->child[n->parent];
        indices->child[n->parent] = id;
    }
    for (unsigned id = 1; id <= limit; ++id)
        if (node(id)->type && suffix(id, 0) < 0) return -1;

    /* Check every name before dereferencing any parent chain or trusting
       a link count. The block scan below also rejects HARD block owners. */
    for (unsigned id = 3; format >= 3 && id <= limit; ++id) {
        struct inode *n = node(id);
        if (n->type != HARD) continue;
        unsigned owner = n->size;
        if (owner < 3 || owner > limit || node(owner)->type != REG ||
            (*mode_word(owner) & SESSION_DIR) || *mode_word(id) || *size_high(id) ||
            short_block(id)->logical || short_block(id)->sectors ||
            link_domain(n->parent) != link_domain(node(owner)->parent)) return -1;
        for (unsigned k = 0; k < 6; ++k)
            if (timestamps(id)[k]) return -1;
        add_alias(id);
    }

    memset(vol->maps, 0xff, sizeof vol->maps);
    for (unsigned b = BLOCKS; b--;) {
        const struct block *m = block(b);
        if (!m->owner) {
            vol->free[vol->available++] = b;
            continue;
        }
        unsigned id = block_owner(m);
        if (!id || id > limit || (node(id)->type != REG && node(id)->type != LINK) ||
            (m->owner == NONE && (format < 3 || node(id)->type != REG)) ||
            (unsigned long)m->logical * block_bytes >= file_size(id)) return -1;
        uint16_t *entry = find_block(id, m->logical);
        if (*entry != NONE) return -1;
        *entry = b;
        vol->next[b] = NONE;
        ++indices->allocated[id];
    }
    if (format >= 3) {
        for (unsigned id = 1; id <= limit; ++id) {
            if (!node(id)->type) continue;
            const struct prefix *p = short_block(id);
            if (p->sectors && hole(*find_block(id, p->logical))) return -1;
            if (home_is_link(id) && indices->allocated[id] != 1) return -1;
        }
    }
    return vol->available ? 0 : -1;
}

int home_mount(void)
{
    memset(epochs, 0, sizeof epochs);
    static const char tags[][16] = {
        "USHERB-HOME-MAP", "USHERB-HOME-M2", "USHERB-HOME-M3", "USHERB-HOME-M4"
    };
    mounted = 0;
    limit = format = 0;
    int sectors = ide_home_probe();
    if (sectors <= 0) return sectors;
    if (sectors != HOME_V1_SECTORS && sectors != HOME_V2_SECTORS) return -1;
    block_bytes = sectors == HOME_V2_SECTORS ? V2_BLOCK : V1_BLOCK;
    file_limit = (unsigned long)sectors * 512;
    memset(vol, 0, sizeof *vol);
    memset(indices, 0, sizeof *indices);
    disk_crc_init(&vol->crc_table);

    for (unsigned j = 0; j < 2; ++j) {
        struct selector s;
        if (ide_home_transfer(1 + j, 1, &s, 0)) return -1;
        if (s.crc != checksum(&s, sizeof s - 4)) continue;
        /* A torn selector can be ignored. CRC-valid selectors must agree
           about geometry. Never infer an upgrade from the disk capacity. */
        unsigned version = 0;
        for (unsigned k = 0; k < sizeof tags / sizeof tags[0]; ++k)
            if (!memcmp(s.magic, tags[k], sizeof s.magic)) version = k + 1;
        if (!version || (version == 1) != (sectors == HOME_V1_SECTORS) ||
            (format && version != format) || (s.generation & 1) != j) return -1;
        if (!format || vol->active.generation < s.generation) vol->active = s;
        format = version;
    }
    if (!format) return -1;
    unsigned pages = format == 4 ? TOTAL : format == 3 ? M3_PAGES : PAGES;
    limit = (pages - MAP_PAGES) * 3;
    if (format >= 3 && (vol->active.extra_bank > 1 ||
        ide_home_transfer(extra_lba(&vol->active), 3, &vol->extra, 0) ||
        vol->active.extra_crc != checksum(&vol->extra, sizeof vol->extra))) return -1;
    if (format == 4 && (vol->active.tail_bank > 1 ||
        ide_home_transfer(tail_lba(&vol->active), 2, &vol->tail, 0) ||
        vol->active.tail_crc != checksum(&vol->tail, sizeof vol->tail))) return -1;
    for (unsigned i = 0; i < pages;) {
        /* Adjacent groups are discontiguous on disk even for equal banks. */
        unsigned end = i + 1, stop = i < PAGES ? PAGES : i < M3_PAGES ? M3_PAGES : TOTAL;
        while (end < stop && bank(end) == bank(i)) ++end;
        if (ide_home_transfer(page_lba(i), 2 * (end - i), metadata(i), 0)) return -1;
        for (; i < end; ++i) {
            struct page *p = metadata(i);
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
static int resolve_stored(const char *p, unsigned *parent, const char **name)
{
    if (!home_path(p)) return -18;
    if (mounted < 0) return -5;
    size_t bytes = strlen(p);
    if (bytes >= 512) return -36;
    /* home_path guarantees at least "/tmp". A length and tail hash
       selects a candidate only. Always validate every byte. */
    unsigned key = bytes * 33u + (uint8_t)p[bytes-1] + (uint8_t)p[bytes-2] * 7u;
    struct path_entry *hint = &indices->recent[key % 64];
    if (hint->inode && hint->epoch == indices->name_epoch &&
        hint->length == bytes && !memcmp(hint->path, p, bytes)) {
        if (parent) *parent = node(hint->inode)->parent;
        if (name) *name = p + hint->basename;
        return hint->inode;
    }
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
            if (!id) return -2;
            hint->epoch = indices->name_epoch;
            hint->length = bytes;
            hint->basename = s - p;
            hint->inode = id;
            memcpy(hint->path, p, bytes + 1);
            return (int)id;
        }
        if (!id) return -2;
        if (node(id)->type != DIR) return -20;
        dir = id;
        s = slash + 1;
    }
}

/* Distinct on-disk roots with an unchanged guest view. Do the translation
   before the name cache so a hit never belongs to another AppID. The lookup
   returns a basename in the original caller-owned string, never on our stack. */
enum { GAME_TAG = 9 }; /* '-' and the eight hex digits of a 32-bit AppID */
static unsigned game_prefix(const char *p)
{
    if (!strncmp(p, GAME_HOME, sizeof GAME_HOME - 1) &&
        (!p[sizeof GAME_HOME - 1] || p[sizeof GAME_HOME - 1] == '/')) return sizeof GAME_HOME - 1;
    if (!strncmp(p, GAME_TMP, sizeof GAME_TMP - 1) &&
        (!p[sizeof GAME_TMP - 1] || p[sizeof GAME_TMP - 1] == '/')) return sizeof GAME_TMP - 1;
    return 0;
}

int home_game_path(char *dest, unsigned cap, const char *path, unsigned app)
{
    unsigned n = game_prefix(path);
    if (!n || !app) return -22;
    size_t len = strlen(path);
    if (len + GAME_TAG >= cap) return -36;
    memcpy(dest, path, n);
    dest[n++] = '-';
    for (unsigned i = 0; i < 8; ++i)
        dest[n++] = "0123456789abcdef"[(app >> (28 - i * 4)) & 15];
    memcpy(dest + n, path + n - GAME_TAG, len + GAME_TAG - n + 1);
    return 0;
}

static __attribute__((noinline)) int resolve_game(const char *p, unsigned *parent,
                                                 const char **name, unsigned app)
{
    char stored[512];
    int rc = home_game_path(stored, sizeof stored, p, app);
    if (rc < 0) return rc;
    const char *leaf = NULL;
    rc = resolve_stored(stored, parent, name ? &leaf : NULL);
    if (name && leaf) {
        /* The marked view root cannot be replaced or created from inside.
           For children the last component is identical in both views. */
        if (leaf - stored < (int)game_prefix(p) + GAME_TAG) {
            if (parent) *parent = 0;
            *name = NULL;
        } else *name = p + (leaf - stored - GAME_TAG);
    }
    return rc;
}

static int resolve(const char *p, unsigned *parent, const char **name)
{
    unsigned app = process_game_app();
    return app && game_prefix(p) ? resolve_game(p, parent, name, app) :
                                   resolve_stored(p, parent, name);
}

int home_ino(const char *p)
{
    int id = resolve(p, 0, 0);
    return id > 0 ? (int)canonical(id) : id;
}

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
    for (unsigned i = indices->child[dir]; i; i = indices->peer[i]) {
        struct inode *n = node(i);
        listing_id = canonical(i);
        emit(n->name, n->type == DIR);
    }
    listing_id = 0;
    return 0;
}

static void link_name(unsigned id, unsigned parent, const char *name)
{
    struct inode *n = node(id);
    n->parent = parent;
    if (id > vol->last_used) vol->last_used = id;
    memset(n->name, 0, sizeof n->name);
    strcpy(n->name, name);
    *find_child(parent, name) = id;
    indices->sibling[id] = 0;
    indices->peer[id] = indices->child[parent];
    indices->child[parent] = id;
    touch(id);
}

static void unlink_name(unsigned id)
{
    /* Covers renames (including every descendant of a moved directory),
       replacement, hard-link promotion and deletion before inode reuse.
       Creation cannot invalidate a positive path. Mount clears the index. */
    if (!++indices->name_epoch) memset(indices->recent, 0, sizeof indices->recent);
    struct inode *n = node(id);
    *find_child(n->parent, n->name) = indices->sibling[id];
    uint16_t *entry = &indices->child[n->parent];
    while (*entry != id) entry = &indices->peer[*entry];
    *entry = indices->peer[id];
    touch(id);
}

unsigned home_mode(unsigned id)
{
    if (!id || id > limit) return 0;
    unsigned bits = *mode_word(id);
    if (bits & 0x8000) return bits & 07777;
    if (id == 2) return 01777;
    return node(id)->type == DIR ? 0755 : 0644;
}

int home_chmod(const char *p, unsigned mode)
{
    int id = home_ino(p);
    if (id < 0) return id;
    if (!id) return -2;
    uint16_t value = 0x8000 | (*mode_word(id) & SESSION_DIR) | (mode & 07777);
    if (*mode_word(id) == value) return 0;
    *mode_word(id) = value;
    stamp(id, 4);
    touch(id);
    return commit();
}

/* A symlink and its text must become visible in the same commit. */
static int write_block(unsigned id, unsigned logical, unsigned old, unsigned end);

int home_utimes(const char *p, const unsigned long times[4], unsigned mask)
{
    int id = home_ino(p);
    if (id < 0) return id;
    if (format < 3) return -95;
    unsigned long *t = timestamps(id);
    for (unsigned i = 0; i < 2; ++i)
        if (mask & (1u << i)) {
            t[i * 2] = times[i * 2];
            t[i * 2 + 1] = times[i * 2 + 1];
        }
    stamp(id, 4);
    touch(id);
    return commit();
}

static int create_node(const char *p, unsigned type, unsigned mode, unsigned marker,
                       const char *target, unsigned owner)
{
    unsigned parent = 0;
    const char *name = 0;
    int r = resolve(p, &parent, &name);
    if (r > 0) return -17;
    if (r != -2 || !parent) return r;
    if (owner && link_domain(parent) != link_domain(node(owner)->parent)) return -18;
    unsigned id = vol->first_free;
    if (!id || (target && vol->available <= 1)) return -28;
    vol->first_free = indices->sibling[id];
    --vol->unused;
    node(id)->type = type;
    *mode_word(id) = owner ? 0 : (0x8000 | marker | (mode & 07777));
    set_size(id, target ? strlen(target) : owner);
    if (format >= 3) {
        *short_block(id) = (struct prefix){0};
        memset(timestamps(id), 0, 6 * sizeof(long));
        if (!owner) stamp(id, 7);
        else {
            add_alias(id);
            stamp(owner, 4);
            touch(owner);
        }
    }
    if (target) {
        ++vol->links;
        vol->cached = 0;
        memset(vol->buf, 0, 512);
        strcpy((char *)vol->buf, target);
        if (write_block(id, 0, NONE, 512)) return failed();
    }
    link_name(id, parent, name);
    return commit();
}

int home_create(const char *p, int directory, unsigned mode)
{
    return create_node(p, directory ? DIR : REG, mode, 0, 0, 0);
}

int home_symlink(const char *p, const char *target)
{
    if (format < 3) return -95;
    if (!*target || strlen(target) >= 512) return -22;
    return create_node(p, LINK, 0777, 0, target, 0);
}

int home_link(const char *old, const char *to)
{
    if (format < 3) return -95;
    int id = home_ino(old);
    if (id < 0) return id;
    if (node(id)->type != REG || (*mode_word(id) & SESSION_DIR)) return -1;
    return create_node(to, HARD, 0, 0, 0, id);
}

int home_session_dir(const char *p, int create)
{
    int id = home_ino(p);
    if (id == -2 && create) return create_node(p, DIR, 0700, SESSION_DIR, 0, 0);
    if (id < 0) return id;
    return id && node(id)->type == DIR && (*mode_word(id) & 0xc000) == 0xc000 ? 0 : -17;
}

static void invalidate_input(unsigned b)
{
    for (unsigned i = 0; i < 2; ++i)
        if (vol->input[i] == b + 1) vol->input[i] = 0;
}

static void retire(unsigned b)
{
    struct block *m = block(b);
    unsigned id = block_owner(m);
    *find_block(id, m->logical) = vol->next[b];
    if (format >= 3 && short_block(id)->logical == m->logical)
        short_block(id)->sectors = 0;
    --indices->allocated[id];
    memset(m, 0, sizeof *m);
    touch_block(b);
    vol->pending[vol->retired++] = b;
    if (vol->cached == b + 1) vol->cached = 0;
    invalidate_input(b);
}

static void discard(unsigned id, unsigned first)
{
    /* Most unlinks are tiny. Look up their logical blocks directly instead
       of visiting every physical block on disk for each archive member. */
    unsigned end = (file_size(id) + block_bytes - 1) / block_bytes;
    if (end <= first + 256) {
        for (unsigned i = first; i < end; ++i) {
            unsigned b = *find_block(id, i);
            if (b != NONE) retire(b);
        }
    } else {
        for (unsigned b = 0; b < BLOCKS && indices->allocated[id]; ++b) {
            struct block *m = block(b);
            if (block_owner(m) == id && m->logical >= first) retire(b);
        }
    }
}

static int remove_node(unsigned id, int directory, unsigned opens)
{
    if (id <= 2 || (*mode_word(id) & SESSION_DIR)) return -16;
    struct inode *n = node(id);
    if (n->type == DIR) {
        if (!directory) return -21;
        if (indices->child[id]) return -39;
    } else if (directory) return -20;

    unlink_name(id);
    if (n->type == REG && indices->next_name[id]) {
        /* The REG slot owns all blocks and is the public inode number.
           Promote one remaining name into it in this same commit. */
        unsigned alias = indices->next_name[id];
        unlink_name(alias);
        link_name(id, node(alias)->parent, node(alias)->name);
        id = alias;
        n = node(id);
    }
    if (n->type == HARD) drop_alias(id);
    else if (n->type != DIR) {
        if (n->type == LINK) --vol->links;
        discard(id, 0);
    }
    if (opens) {
        /* Only detached empty directories reach here. Their disk records
           are free, but reserve the serial number in RAM through last close.
           The child list no longer uses peer, and NONE is not a valid next
           free slot. A reboot rebuilds the ordinary free list from disk. */
        indices->sibling[id] = NONE;
        indices->peer[id] = opens;
    } else {
        indices->sibling[id] = vol->first_free;
        vol->first_free = id;
        ++vol->unused;
    }
    *mode_word(id) = 0;
    set_size(id, 0);
    memset(n, 0, sizeof *n);
    return 0;
}

int home_unlink(const char *p, int directory)
{
    int id = resolve(p, 0, 0);
    if (id < 0) return id;
    int r = remove_node(id, directory, 0);
    return r ? r : commit();
}

int home_detach_dir(const char *p, unsigned id, unsigned opens)
{
    int found = resolve(p, 0, 0);
    if (found < 0) return found;
    if (!opens || opens >= NONE || (unsigned)found != id) return -22;
    int r = remove_node(id, 1, opens);
    return r ? r : commit();
}

void home_put_dir(unsigned id)
{
    if (mounted <= 0 || id <= 2 || id > limit || node(id)->type ||
        indices->sibling[id] != NONE || !indices->peer[id]) return;
    if (--indices->peer[id]) return;
    indices->sibling[id] = vol->first_free;
    vol->first_free = id;
    ++vol->unused;
}

int home_rename(const char *old, const char *to)
{
    int id = resolve(old, 0, 0);
    if (id < 0) return id;
    if (id <= 2 || (*mode_word(id) & SESSION_DIR)) return -16;
    unsigned parent = 0;
    const char *name = 0;
    int dst = resolve(to, &parent, &name);
    unsigned owner = canonical(id);
    if (dst > 0 && canonical(dst) == owner) return 0;
    if (dst < 0 && (dst != -2 || !parent)) return dst;
    if (!parent) return -16;
    int directory = node(id)->type == DIR;
    int crossing = format >= 3 && link_domain(node(id)->parent) != link_domain(parent);
    if (crossing && indices->alias_count[owner]) return -18;
    if (directory) {
        if (suffix(parent, id) >= 0) return -22;
        unsigned len = strlen(to);
        if (process_game_app() && game_prefix(to)) len += GAME_TAG;
        /* A larger empty volume must not slow every directory rename. */
        for (unsigned i = 3; i <= vol->last_used; ++i) {
            if (!node(i)->type) continue;
            int extra = suffix(i, id);
            if (extra < 0) continue;
            if (len + (unsigned)extra >= 512) return -36;
            if (crossing && indices->alias_count[canonical(i)]) return -18;
        }
    }
    if (dst > 0) {
        int r = remove_node(dst, directory, 0);
        if (r) return r;
    }
    unlink_name(id);
    stamp(owner, 4);
    touch(owner);
    link_name(id, parent, name);
    return commit();
}

static unsigned stored_bytes(unsigned b)
{
    if (hole(b)) return 0;
    if (format >= 3) {
        struct block *m = block(b);
        const struct prefix *p = short_block(m->owner);
        if (p->sectors && p->logical == m->logical) return p->sectors * 512u;
    }
    return block_bytes;
}

static int load_verified(unsigned b, uint8_t *buf)
{
    unsigned bytes = stored_bytes(b);
    if (!bytes || ide_home_transfer(data_lba(b), bytes / 512, buf, 0) ||
        checksum(buf, bytes) != block(b)->crc) return failed();
    return 0;
}

/* Return only the stored prefix. Callers synthesize zeros for any portion
   of a sparse read beyond it. Invalidate the tag before starting I/O. */
static const uint8_t *read_input(unsigned b)
{
    if (vol->cached == b + 1) return vol->buf;
    for (unsigned i = 0; i < 2; ++i)
        if (vol->input[i] == b + 1) {
            vol->victim = i ^ 1;
            return vol->read_buf[i];
        }
    unsigned i = vol->victim;
    vol->input[i] = 0;
    if (load_verified(b, vol->read_buf[i])) return NULL;
    vol->input[i] = b + 1;
    vol->victim ^= 1;
    return vol->read_buf[i];
}

static int read_block(unsigned b)
{
    if (vol->cached == b + 1) return 0;
    vol->cached = 0;
    if (load_verified(b, vol->buf)) return -5;
    vol->cached = b + 1;
    return 0;
}

/* Returns a positive inode for a link, zero for anything else. The text
   is untrusted even after a CRC check. The VFS revalidates confinement. */
int home_readlink(const char *p, char target[512])
{
    if (format < 3 || mounted <= 0 || !vol->links) return 0;
    int id = home_ino(p);
    if (id < 0 || !home_is_link(id)) return 0;
    unsigned b = *find_block(id, 0);
    const uint8_t *input = read_input(b);
    if (!input) return -5;
    unsigned n = file_size(id);
    memcpy(target, input, n);
    target[n] = 0;
    return strlen(target) == n ? id : -5;
}

static unsigned output_bytes(unsigned id, unsigned logical, unsigned end)
{
    struct prefix *p = short_block(id);
    if (format >= 3 && (!p->sectors || p->logical == logical))
        return (end + 511u) & ~511u;
    return block_bytes;
}

/* Data is never overwritten in place. A replacement keeps one spare
   block. M3 stores one short block per inode without writing its zero
   suffix. Earlier formats and additional partial blocks stay full size. */
static int write_block(unsigned id, unsigned logical, unsigned old, unsigned end)
{
    if (!vol->available || (old == NONE && vol->available == 1)) return -28;
    unsigned b = vol->free[--vol->available];
    unsigned bytes = output_bytes(id, logical, end);
    struct prefix *p = short_block(id);
    if (ide_home_transfer(data_lba(b), bytes / 512, vol->buf, 1))
        return failed();
    if (old != NONE) retire(old);
    if (bytes < block_bytes) {
        *p = (struct prefix){logical, bytes / 512};
        touch(id);
    } else if (format >= 3 && old != NONE) touch(id);
    struct block *m = block(b);
    ++indices->allocated[id];
    m->owner = id;
    m->logical = logical;
    m->crc = checksum(vol->buf, bytes);
    *find_block(id, logical) = b;
    vol->next[b] = NONE;
    touch_block(b);
    vol->cached = b + 1;
    return 0;
}

/* fallocate(mode=0). Reserve every missing block or leave the map and
   file size untouched on ENOSPC. Written blocks retain all their data. */
int home_allocate(const char *p, unsigned long offset, unsigned long length)
{
    int id = home_ino(p);
    if (id < 0) return id;
    if (node(id)->type != REG) return -21;
    if (format < 3) return -95;
    if (!length) return -22;
    if (offset >= file_limit || length > file_limit - offset) return -27;
    unsigned first = offset / block_bytes;
    unsigned end = (offset + length + block_bytes - 1) / block_bytes;
    unsigned needed = 0;
    for (unsigned logical = first; logical < end; ++logical)
        if (*find_block(id, logical) == NONE && ++needed >= vol->available)
            return -28;
    if (!needed && offset + length <= file_size(id)) return 0;
    for (unsigned logical = first; logical < end; ++logical) {
        uint16_t *entry = find_block(id, logical);
        if (*entry != NONE) continue;
        unsigned b = vol->free[--vol->available];
        *block(b) = (struct block){NONE, logical, id};
        *entry = b;
        vol->next[b] = NONE;
        ++indices->allocated[id];
        touch_block(b);
    }
    if (offset + length > file_size(id)) set_size(id, offset + length);
    stamp(id, 6);
    touch(id);
    return commit();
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
            if (!hole(old)) {
                if (read_block(old)) return -5;
                vol->cached = 0;
                unsigned end = size % block_bytes;
                unsigned keep = stored_bytes(old);
                if (keep > end) keep = end;
                memset(vol->buf + keep, 0, output_bytes(id, logical, end) - keep);
                int r = write_block(id, logical, old, end);
                if (r) return r;
            }
        }
        discard(id, (size + block_bytes - 1) / block_bytes);
    }
    set_size(id, size);
    stamp(id, 6);
    return commit();
}

/* Adapted from Linux v6.12 fs/iomap/seek.c, GPL-2.0
 * Copyright (C) 2017 Red Hat, Inc.
 * Copyright (c) 2018-2021 Christoph Hellwig.
 * https://github.com/torvalds/linux/blob/v6.12/fs/iomap/seek.c
 * Home has no delayed allocation or page-cache extents, so find_block
 * reports the map directly. SEEK_DATA=3 and SEEK_HOLE=4 are Linux UAPI. */
long home_seek(const char *p, long pos, int whence)
{
    int id = home_ino(p);
    if (id < 0) return id;
    if (node(id)->type != REG || (whence != 3 && whence != 4)) return -22;
    long size = file_size(id);
    if (pos < 0 || pos >= size) return -6; /* ENXIO */
    while (pos < size) {
        unsigned logical = pos / block_bytes;
        if (hole(*find_block(id, logical)) == (whence == 4)) return pos;
        pos = (long)(logical + 1) * block_bytes;
    }
    return whence == 4 ? size : -6;
}

long home_read(const char *p, unsigned long offset, void *data, unsigned long bytes)
{
    int id = home_ino(p);
    return id < 0 ? id : home_pinned_read(id, offset, data, bytes);
}

long home_pinned_size(unsigned id)
{
    if (mounted != 1 || !id || id > limit) return -5;
    if (node(id)->type != REG) return -21;
    return (long)file_size(id);
}

long home_pinned_read(unsigned id, unsigned long offset, void *data, unsigned long bytes)
{
    long length = home_pinned_size(id);
    if (length < 0) return length;
    unsigned long size = length;
    if (offset >= size) return 0;
    if (bytes > size - offset) bytes = size - offset;
    unsigned long done = 0;
    while (done < bytes) {
        unsigned pos = offset % block_bytes, len = block_bytes - pos;
        if (len > bytes - done) len = bytes - done;
        unsigned b = *find_block(id, offset / block_bytes);
        unsigned stored = stored_bytes(b), part = 0;
        uint8_t *dest = (uint8_t *)data + done;
        if (pos < stored) {
            const uint8_t *input = read_input(b);
            if (!input) return done ? (long)done : -5;
            part = stored - pos;
            if (part > len) part = len;
            memcpy(dest, input + pos, part);
        }
        if (part < len) memset(dest + part, 0, len - part);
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
        unsigned start = stored_bytes(old);
        if (start && len != block_bytes && read_block(old)) return durable ? (long)durable : -5;
        vol->cached = 0;
        if (pos > start) memset(vol->buf + start, 0, pos - start);
        memcpy(vol->buf + pos, (const uint8_t *)data + done, len);
        unsigned end = pos + len;
        /* An overwrite cannot discard still-live bytes after the write.
           Clear only the padding that will actually reach the disk. */
        if (end < start) end = start;
        unsigned rounded = output_bytes(id, logical, end);
        if (rounded > end) memset(vol->buf + end, 0, rounded - end);
        int r = 0;
        if (start && pos >= start) {
            /* The previous selector cannot address sectors past the
               stored prefix. Append there without recopying existing
               sectors. A torn append leaves the old prefix intact. */
            invalidate_input(old);
            if (ide_home_transfer(data_lba(old) + start / 512, (rounded - start) / 512,
                                  vol->buf + start, 1)) {
                failed();
                return durable ? (long)durable : -5;
            }
            block(old)->crc = disk_crc32_extend(&vol->crc_table, block(old)->crc,
                                              vol->buf + start, rounded - start);
            short_block(id)->sectors = rounded == block_bytes ? 0 : rounded / 512;
            touch_block(old);
            vol->cached = old + 1;
        } else r = write_block(id, logical, old, end);
        if (r) return durable ? (long)durable : r;
        done += len;
        offset += len;
        if (offset > file_size(id)) set_size(id, offset);
        if (format >= 3) { stamp(id, 6); touch(id); }
    }
    if (commit()) return durable ? (long)durable : -5;
    return done ? (long)done : -28;
}
#endif
