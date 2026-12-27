/* SPDX-License-Identifier: GPL-2.0-only */
/* Usherb's ext2 subset. One trusted, single-group disk made by mkfs.sh.
 * The shell is the sole writer. All disk structures are little-endian. */
#include "fs.h"
#include "kernel.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    IO = -1, FORMAT = -2, OFFLINE = -3, MISSING = -4, NOTDIR = -5,
    EXISTS = -6, FULL = -7, UNSUPPORTED = -8, TOOLONG = -9, ISDIR = -10
};

const char *fs_error(int code)
{
    switch (code) {
    case 0: return "OK";
    case IO: return "IDE disk unavailable or I/O error";
    case FORMAT: return "expected a clean Usherb ext2 disk";
    case OFFLINE: return "no filesystem mounted";
    case MISSING: return "no such file or directory";
    case NOTDIR: return "not a directory";
    case EXISTS: return "already exists";
    case FULL: return "no space in directory or filesystem";
    case UNSUPPORTED: return "unsupported ext2 entry";
    case TOOLONG: return "name or file too long";
    case ISDIR: return "is a directory";
    default: return "filesystem error";
    }
}

#define TRY(expr) do { int rc_ = (expr); if (rc_ < 0) return rc_; } while (0)
enum {
    BS = 1024, BLOCKS = 4096, INODES = 256, ROOT = 2,
    TABLE = 5, FIRST_DATA = TABLE + INODES / 4,
    TYPE = 0170000, DIR = 0040000, REG = 0100000
};

struct super {
    uint32_t inodes, blocks, reserved, free_blocks, free_inodes;
    uint32_t first, log_block, log_cluster, bpg, cpg, ipg, mtime, wtime;
    uint16_t mounts, max_mounts, magic, state;
    uint8_t pad[24];
    uint32_t first_ino;
    uint16_t inode_size, group;
    uint32_t compat, incompat, ro_compat;
    uint8_t uuid[16];
    char label[16];
};

struct group {
    uint32_t block_map, inode_map, table;
    uint16_t free_blocks, free_inodes, directories;
};

struct inode {
    uint16_t mode, uid;
    uint32_t size, atime, ctime, mtime, dtime;
    uint16_t gid, links;
    uint32_t sectors, flags, os, block[15], generation, acl, size_high;
    uint8_t tail[144];
};

struct entry {
    uint32_t ino;
    uint16_t span;
    uint8_t len, type;
    char name[];
};

union page {
    uint8_t data[BS];
    struct inode node[4];
    struct super super;
    struct group group;
};

_Static_assert(offsetof(struct super, label) == 120, "superblock layout");
_Static_assert(sizeof(struct inode) == 256, "inode layout");
_Static_assert(sizeof(struct entry) == 8, "directory layout");

static int mounted;
static union page super_page, group_page, block_map, inode_map;
#define SB (super_page.super)
#define GD (group_page.group)

/* ATA PIO on the legacy primary IDE master. Poll with a finite timeout. */
static inline void out8(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0,%1" :: "a"(value), "Nd"(port));
}

static inline uint8_t in8(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1,%0" : "=a"(value) : "Nd"(port));
    return value;
}

static int wait_ata(int need_data)
{
    for (int i = 0; i < 4; ++i) (void)in8(0x3f6);
    /* A VM can be descheduled while the drive is completing its cache flush.
       Never replay a possibly completed write on timeout. */
    uint8_t status = 0;
    for (unsigned i = 0; i < 2000000; ++i) {
        status = in8(0x1f7);
        if (!status || status == 0xff) break;
        if (status & 0x80) continue;  /* BSY */
        if (status & 0x21) break;     /* DF or ERR */
        if (!!(status & 8) == need_data) return 0;
    }
    if (mounted) {
        const char *digits = "0123456789abcdef";
        console_write(need_data ? "IDE data wait failed, status 0x" :
                                  "IDE completion failed, status 0x");
        console_putc(digits[status >> 4]);
        console_putc(digits[status & 15]);
        console_write(". Disk taken offline.\n");
    }
    mounted = 0;
    return IO;
}

static int transfer(unsigned block, union page *page, int write)
{
    if (!block || block >= BLOCKS || (write && !mounted)) return FORMAT;
    for (unsigned half = 0; half < 2; ++half) {
        unsigned sector = block * 2 + half;
        uint8_t *ptr = page->data + half * 512;
        size_t count = 256;
        out8(0x1f6, 0xe0);
        for (int i = 0; i < 4; ++i) (void)in8(0x3f6);
        out8(0x1f2, 1);
        out8(0x1f3, sector);
        out8(0x1f4, sector >> 8);
        out8(0x1f5, 0);
        out8(0x1f7, write ? 0x30 : 0x20);
        TRY(wait_ata(1));
        if (write)
            __asm__ volatile ("cld; rep outsw" : "+S"(ptr), "+c"(count)
                              : "d"((uint16_t)0x1f0) : "memory");
        else
            __asm__ volatile ("cld; rep insw" : "+D"(ptr), "+c"(count)
                              : "d"((uint16_t)0x1f0) : "memory");
        TRY(wait_ata(0));
    }
    return 0;
}

/* Block 1 is the first bit of the block bitmap. Inodes also start at 1. */
static int allocated(const union page *map, unsigned number)
{
    unsigned bit = number - 1;
    return map->data[bit / 8] & (1u << (bit % 8));
}

static int valid_data(unsigned block)
{
    return block >= FIRST_DATA && block < BLOCKS && allocated(&block_map, block);
}

static int load_inode(unsigned ino, struct inode *node)
{
    if (!ino || ino > INODES || !allocated(&inode_map, ino)) return FORMAT;
    union page page;
    TRY(transfer(TABLE + (ino - 1) / 4, &page, 0));
    *node = page.node[(ino - 1) % 4];
    return 0;
}

static int save_inode(unsigned ino, const struct inode *node)
{
    union page page;
    unsigned block = TABLE + (ino - 1) / 4;
    TRY(transfer(block, &page, 0));
    page.node[(ino - 1) % 4] = *node;
    return transfer(block, &page, 1);
}

int fs_mount(void)
{
    mounted = 0;
    out8(0x3f6, 2);  /* disable IDE interrupts */
    TRY(transfer(1, &super_page, 0));
    if (SB.magic != 0xef53 || SB.state != 1 || SB.first != 1 || SB.log_block ||
        SB.blocks != BLOCKS || SB.bpg < BLOCKS || SB.inodes != INODES ||
        SB.ipg != INODES || SB.first_ino != 11 || SB.inode_size != 256 ||
        SB.compat || SB.incompat != 2 || (SB.ro_compat & ~2u) ||
        memcmp(SB.label, "USHERB_DATA", sizeof("USHERB_DATA"))) return FORMAT;
    TRY(transfer(2, &group_page, 0));
    if (GD.block_map != 3 || GD.inode_map != 4 || GD.table != TABLE ||
        GD.free_blocks != SB.free_blocks || GD.free_inodes != SB.free_inodes)
        return FORMAT;
    TRY(transfer(3, &block_map, 0));
    TRY(transfer(4, &inode_map, 0));
    unsigned blocks = 0, inodes = 0;
    for (unsigned n = 1; n < BLOCKS; ++n) {
        if (allocated(&block_map, n)) continue;
        if (n < FIRST_DATA) return FORMAT;
        ++blocks;
    }
    for (unsigned n = 1; n <= INODES; ++n) {
        if (allocated(&inode_map, n)) continue;
        if (n < SB.first_ino) return FORMAT;
        ++inodes;
    }
    if (blocks != SB.free_blocks || inodes != SB.free_inodes) return FORMAT;
    struct inode root;
    TRY(load_inode(ROOT, &root));
    if ((root.mode & TYPE) != DIR || !valid_data(root.block[0])) return FORMAT;
    mounted = 1;
    return 0;
}

struct location {
    struct inode parent;
    unsigned parent_ino;
    const char *name;
    unsigned block, offset, keep;
};

typedef void (*emit_fn)(const char *, int);

static unsigned span_for(unsigned length)
{
    return (sizeof(struct entry) + length + 3) & ~3u;
}

/* Return the inode number or MISSING. For an insertion, remember a free
 * record or the spare bytes after an existing name in a directory block. */
static int scan(const struct inode *dir, const char *name, size_t length,
                struct location *slot, emit_fn emit)
{
    if ((dir->mode & TYPE) != DIR) return NOTDIR;
    if (dir->flags || !dir->size || dir->size > 12 * BS || dir->size % BS)
        return UNSUPPORTED;
    for (unsigned i = 0; i < dir->size / BS; ++i) {
        union page page;
        unsigned block = dir->block[i];
        if (!valid_data(block)) return FORMAT;
        TRY(transfer(block, &page, 0));
        for (unsigned off = 0; off < BS; ) {
            if (BS - off < sizeof(struct entry)) return FORMAT;
            struct entry *e = (struct entry *)(page.data + off);
            if ((e->span & 3) || e->span > BS - off || e->span < span_for(e->len))
                return FORMAT;
            if (e->ino) {
                if (e->ino > INODES || !allocated(&inode_map, e->ino)) return FORMAT;
                if (emit) {
                    char buf[256];
                    memcpy(buf, e->name, e->len);
                    buf[e->len] = 0;
                    if (strcmp(buf, ".") && strcmp(buf, "..")) emit(buf, e->type == 2);
                } else if (e->len == length && !memcmp(e->name, name, length)) {
                    if (slot) {
                        slot->block = block;
                        slot->offset = off;
                        slot->keep = 0;
                    }
                    return e->ino;
                }
            }
            unsigned keep = e->ino ? span_for(e->len) : 0;
            if (slot && !slot->block && e->span - keep >= span_for(length)) {
                slot->block = block;
                slot->offset = off;
                slot->keep = keep;
            }
            off += e->span;
        }
    }
    return emit ? 0 : MISSING;
}

static int walk(const char *path, struct inode *node, struct location *last)
{
    if (!mounted) return OFFLINE;
    if (*path != '/') return MISSING;
    unsigned ino = ROOT;
    TRY(load_inode(ino, node));
    for (const char *name = path + 1; *name; ) {
        const char *slash = strchr(name, '/');
        size_t len = slash ? (size_t)(slash - name) : strlen(name);
        if (!len || len > 255) return TOOLONG;
        if (!slash && last) {
            last->parent = *node;
            last->parent_ino = ino;
            last->name = name;
        }
        int next = scan(node, name, len, slash ? NULL : last, NULL);
        if (next < 0) return next;
        ino = next;
        TRY(load_inode(ino, node));
        if (!slash) break;
        name = slash + 1;
    }
    return ino;
}

int fs_ino(const char *path)
{
    struct inode node;
    return walk(path, &node, NULL);
}

int fs_is_dir(const char *path)
{
    struct inode n;
    TRY(walk(path, &n, NULL));
    return (n.mode & TYPE) == DIR ? 0 : NOTDIR;
}

int fs_list(const char *path, emit_fn emit)
{
    struct inode n;
    TRY(walk(path, &n, NULL));
    return scan(&n, NULL, 0, NULL, emit);
}

/* No symbolic links, extended attributes or indirect file blocks. */
static int check_file(const struct inode *n)
{
    if ((n->mode & TYPE) == DIR) return ISDIR;
    if ((n->mode & TYPE) != REG || n->size_high || n->size > FS_MAX_FILE ||
        n->flags || n->acl || n->links != 1) return UNSUPPORTED;
    if (n->size) {
        if (n->sectors != 2 || !valid_data(n->block[0])) return UNSUPPORTED;
    } else if (n->sectors || n->block[0]) return UNSUPPORTED;
    return 0;
}

int fs_read(const char *path, char *out)
{
    struct inode n;
    TRY(walk(path, &n, NULL));
    TRY(check_file(&n));
    if (n.size) {
        union page page;
        TRY(transfer(n.block[0], &page, 0));
        memcpy(out, page.data, n.size);
    }
    out[n.size] = 0;
    return 0;
}

static unsigned first_free(const union page *map, unsigned first, unsigned end)
{
    for (unsigned n = first; n <= end; ++n)
        if (!allocated(map, n)) return n;
    return 0;
}

/* Only called on a transition from free to used or used to free. */
static void account(union page *map, unsigned number, int used)
{
    unsigned bit = number - 1;
    map->data[bit / 8] ^= 1u << (bit % 8);
    int delta = used ? -1 : 1;
    if (map == &block_map) {
        SB.free_blocks += delta;
        GD.free_blocks += delta;
    } else {
        SB.free_inodes += delta;
        GD.free_inodes += delta;
    }
}

static void record(struct entry *e, unsigned span, unsigned ino,
                   const char *name, int is_dir)
{
    memset(e, 0, span);
    e->span = span;
    e->ino = ino;
    if (!ino) return;
    e->type = is_dir ? 2 : 1;
    e->len = strlen(name);
    memcpy(e->name, name, e->len);
}

static int edit_directory(struct location *loc, unsigned ino, int is_dir)
{
    union page page;
    TRY(transfer(loc->block, &page, 0));
    struct entry *e = (struct entry *)(page.data + loc->offset);
    unsigned span = e->span - loc->keep;
    if (loc->keep) {
        e->span = loc->keep;
        e = (struct entry *)(page.data + loc->offset + loc->keep);
    }
    record(e, span, ino, loc->name, is_dir);
    TRY(transfer(loc->block, &page, 1));
    if (is_dir) {
        ++loc->parent.links;
        ++GD.directories;
        TRY(save_inode(loc->parent_ino, &loc->parent));
    }
    return 0;
}

static int sync_maps(void)
{
    TRY(transfer(3, &block_map, 1));
    TRY(transfer(4, &inode_map, 1));
    TRY(transfer(2, &group_page, 1));
    TRY(transfer(1, &super_page, 1));
    out8(0x1f7, 0xe7);  /* FLUSH CACHE */
    return wait_ata(0);
}

enum operation { WRITE, TOUCH, MKDIR, REMOVE };

static int change(const char *path, enum operation op, const char *text)
{
    size_t size = strlen(text);
    if (size > FS_MAX_FILE) return TOOLONG;
    struct location loc = {0};
    struct inode node;
    int ino = walk(path, &node, &loc);
    int create = ino == MISSING && loc.parent_ino && op != REMOVE;
    int is_dir = op == MKDIR;

    /* Check space and entry type before modifying any block or bitmap. */
    if (create) {
        if (!loc.block) return FULL;
        ino = first_free(&inode_map, SB.first_ino, INODES);
        if (!ino) return FULL;
        memset(&node, 0, sizeof node);
        node.mode = is_dir ? DIR | 0755 : REG | 0644;
        node.links = is_dir ? 2 : 1;
        /* Until the kernel has a clock, use the disk's last write time. */
        node.atime = node.ctime = node.mtime = SB.wtime;
    } else {
        if (ino < 0) return ino;
        if (is_dir) return EXISTS;
        TRY(check_file(&node));
        if (op == TOUCH) return 0;
        if (ino < (int)SB.first_ino || !loc.block) return UNSUPPORTED;
    }

    if (size || is_dir) {
        union page page = {0};
        if (!node.block[0]) {
            unsigned b = first_free(&block_map, FIRST_DATA, BLOCKS - 1);
            if (!b) return FULL;
            account(&block_map, b, 1);
            node.block[0] = b;
            node.sectors = 2;
        }
        if (is_dir) {
            record((struct entry *)page.data, 12, ino, ".", 1);
            record((struct entry *)(page.data + 12), BS - 12, loc.parent_ino, "..", 1);
            size = BS;
        } else {
            memcpy(page.data, text, size);
        }
        TRY(transfer(node.block[0], &page, 1));
    } else if (node.block[0]) {
        account(&block_map, node.block[0], 0);
        node.block[0] = node.sectors = 0;
    }
    node.size = size;
    if (op == REMOVE) {
        memset(&node, 0, sizeof node);
        node.dtime = SB.wtime;
        account(&inode_map, ino, 0);
        TRY(edit_directory(&loc, 0, 0));
    }
    TRY(save_inode(ino, &node));
    if (create) {
        account(&inode_map, ino, 1);
        TRY(edit_directory(&loc, ino, is_dir));
    }
    return sync_maps();
}

int fs_write(const char *path, const char *text) { return change(path, WRITE, text); }
int fs_touch(const char *path) { return change(path, TOUCH, ""); }
int fs_mkdir(const char *path) { return change(path, MKDIR, ""); }
int fs_remove(const char *path) { return change(path, REMOVE, ""); }
