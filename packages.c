/* SPDX-License-Identifier: GPL-2.0-only */
/* Index an uncompressed POSIX ustar module once. The image is kept in
 * supervisor memory. The host writes regular files and same-archive executable aliases. */
#include "arch.h"
#include "ide.h"
#include "packages.h"
#include "fs.h"
#include "string.h"
#include <stdint.h>

enum { SECTOR = 512, MAX_FILES = 768 };
extern uint32_t package_bytes;
static struct entry {
    char path[101];
    const unsigned char *data;
    unsigned long size;
    int executable;
} items[MAX_FILES];
static unsigned count;
static unsigned char manifest[16384];
static unsigned manifest_size;
#define MANIFEST "/etc/usherb.packages"

static long octal(const unsigned char *p, unsigned n)
{
    long value = 0;
    unsigned i = 0;
    for (; i < n && p[i] && p[i] != ' '; ++i) {
        if (p[i] < '0' || p[i] > '7') return -1;
        value = value * 8 + (p[i] - '0');
    }
    for (; i < n; ++i) if (p[i] && p[i] != ' ') return -1;
    return value;
}

static int all_zero(const unsigned char *p, unsigned long n)
{
    while (n--) if (*p++) return 0;
    return 1;
}

static int header_checksum_ok(const unsigned char *p)
{
    unsigned sum = 0;
    for (unsigned i = 0; i < SECTOR; ++i)
        sum += i >= 148 && i < 156 ? 32 : p[i];
    return octal(p + 148, 8) == sum;
}

int pkg_valid_name(const char *name, unsigned length)
{
    if (!length || length > 63) return 0;
    for (unsigned i = 0; i < length; ++i) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              (i && c && strchr("+._-", c)))) return 0;
    }
    return 1;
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

/* Keep staged entries past 'count' until the entire archive is valid. */
static int index_tar(const unsigned char *p, unsigned long left, int boot)
{
    unsigned n = count, info_len = 0;
    const unsigned char *info = NULL;
    if (left % SECTOR) return -1;
    while (left >= SECTOR) {
        if (!p[0]) {
            if (left < 2 * SECTOR || !all_zero(p, left)) return -1;
            if (!info || !info_len || info[info_len - 1] != '\n') return -1;
            for (unsigned i = 0; i < info_len; ++i)
                if (info[i] != '\n' && (info[i] < 32 || info[i] > 126)) return -1;
            /* Multiple packages may ship an identical provider. Keep one
               row per version while leaving the underlying blobs immutable. */
            for (unsigned from = 0; from < info_len; ) {
                unsigned end = from;
                while (info[end++] != '\n') {}
                unsigned len = end - from, j = 0;
                while (j < manifest_size) {
                    if (len <= manifest_size - j && !memcmp(info + from, manifest + j, len))
                        break;
                    while (manifest[j++] != '\n') {}
                }
                if (j == manifest_size) {
                    memcpy(manifest + manifest_size, info + from, len);
                    manifest_size += len;
                }
                from = end;
            }
            manifest[manifest_size] = 0;
            count = n;
            return 0;
        }
        if (n == MAX_FILES || memcmp(p + 257, "ustar", 5) ||
            p[345] || (p[156] != '0' && p[156] != '1' && p[156]) || !safe_name(p)) return -1;
        if (!header_checksum_ok(p)) return -1;
        long len = octal(p + 124, 12), mode = octal(p + 100, 8);
        if (len < 0 || mode < 0 || (unsigned long)len > left - SECTOR) return -1;
        unsigned long step = SECTOR + ((len + 511UL) & ~511UL);
        if (step > left) return -1;
        struct entry *e = &items[n];
        e->path[0] = '/';
        strcpy(e->path + 1, (const char *)p);
        e->data = p + SECTOR;
        e->size = (unsigned long)len;
        e->executable = (mode & 0111) != 0;
        /* A USTAR hard link is only an alias for an already checked
           program in this same archive. No filesystem links are created. */
        if (p[156] == '1') {
            if (len || !e->executable || !safe_name(p + 157)) return -1;
            unsigned target = count;
            while (target < n && strcmp(items[target].path + 1, (const char *)p + 157))
                ++target;
            if (target == n || !items[target].executable) return -1;
            e->data = items[target].data;
            e->size = items[target].size;
        }
        int meta = !strcmp(e->path, MANIFEST);
        if (meta) {
            if (info || e->executable || e->size >= sizeof manifest - manifest_size) return -1;
            info = e->data;
            info_len = e->size;
            e->data = manifest;
        } else {
            const char *file;
            /* Only the GRUB module can supply PID 1 and its three stages.
               Neither the persistent disk nor a live import can replace them. */
            if (boot && ((e->executable && !strcmp(e->path, "/usr/lib/usherb-calc/python")) ||
                         (!e->executable && (!strcmp(e->path, "/usr/lib/usherb-calc/lib/python312.zip") ||
                                             !strcmp(e->path, "/usr/share/usherb/hrghuiet.py")))))
                file = "calculator"; /* exact immutable paths allowed only at boot */
            else if (boot && !e->executable && !strcmp(e->path, "/usr/share/usherb/ushell2.png"))
                file = "ushell2.png";
            /* Flat, read-only artwork from the boot module only. The
               archive path check below also rejects nested names. */
            else if (boot && !e->executable && !strncmp(e->path, "/usr/share/usherb/icons/", 24))
                file = e->path + 24;
            else if (boot && e->executable && !strcmp(e->path, INIT_PATH))
                file = e->path + 6;
            else if (boot && e->executable && (!strcmp(e->path, "/etc/runit/1") ||
                     !strcmp(e->path, "/etc/runit/2") || !strcmp(e->path, "/etc/runit/3")))
                file = e->path + 11;
            else if (boot && !e->executable && !strncmp(e->path, "/usr/lib/usherb-repo/", 21))
                file = e->path + 21;
            else if (boot && !e->executable &&
                     !strcmp(e->path, "/usr/lib/usherb-qt6/platforms/libqminimal.so"))
                file = "libqminimal.so";
            else if (!e->executable && !strncmp(e->path, "/usr/bin/", 9)) {
                file = e->path + 9;
                unsigned len = strlen(file);
                if (len <= 6 || len > 30 || !pkg_valid_name(file, len - 6)) return -1;
                if (!strcmp(file + len - 6, ".qtapp")) {
                    if (e->size != 7 || (memcmp(e->data, "qt5-wl\n", 7) &&
                                         memcmp(e->data, "qt6-wl\n", 7))) return -1;
                } else if (strcmp(file + len - 6, ".lxapp") || e->size != 8 ||
                           memcmp(e->data, "linux-1\n", 8)) return -1;
            }
            else if (e->executable && !strncmp(e->path, "/usr/bin/", 9)) file = e->path + 9;
            else if (e->executable && !strncmp(e->path, "/bin/", 5)) file = e->path + 5;
            else if (!e->executable && !strncmp(e->path, "/lib64/", 7)) file = e->path + 7;
            else if (!e->executable && !strncmp(e->path, "/lib/x86_64-linux-gnu/", 22))
                file = e->path + 22;
            else if (!e->executable && !strncmp(e->path, "/usr/lib/usherb-arch/", 21))
                file = e->path + 21;
            else if (!e->executable && !strncmp(e->path, "/usr/lib/python3", 16)) {
                /* Stored stdlib ZIP and a flat directory of extension modules. */
                file = e->path + 16;
                if (*file == '.') ++file;
                const char *minor = file;
                while (*file >= '0' && *file <= '9') ++file;
                if (minor == file) return -1;
                if (!strcmp(file, ".zip")) file = e->path + 9;
                else if (!strncmp(file, "/lib-dynload/", 13)) file += 13;
                else return -1;
            } else return -1;
            if (!*file || strchr(file, '/')) return -1;
        }
        unsigned j;
        for (j = 0; j < n; ++j) {
            if (strcmp(e->path, items[j].path)) continue;
            if (j >= count) return -1;
            if (!meta && (e->size != items[j].size ||
                e->executable != items[j].executable ||
                memcmp(e->data, items[j].data, e->size))) return -3;
            break;
        }
        if (j == n) ++n;
        p += step;
        left -= step;
    }
    return -1;
}

#ifdef NATIVE_DESKTOP
/* The desktop index misses many speculative theme and plugin paths.
   Keep the much smaller USTAR fallback searchable without moving its
   entries, since BusyBox and other users retain pointers into items. */
static uint16_t order[MAX_FILES];
static unsigned sorted;

static unsigned lower(const char *path, unsigned end)
{
    unsigned lo = 0;
    while (lo < end) {
        unsigned mid = lo + (end - lo) / 2;
        if (strcmp(items[order[mid]].path, path) < 0) lo = mid + 1;
        else end = mid;
    }
    return lo;
}

static struct entry *successor(const char *path)
{
    while (sorted < count) {
        unsigned pos = lower(items[sorted].path, sorted);
        memmove(order + pos + 1, order + pos, (sorted - pos) * sizeof *order);
        order[pos] = sorted++;
    }
    unsigned i = lower(path, sorted);
    return i == sorted ? NULL : &items[order[i]];
}
#endif

static struct entry *find(const char *path)
{
#ifdef NATIVE_DESKTOP
    struct entry *e = successor(path);
    return e && !strcmp(path, e->path) ? e : NULL;
#else
    for (unsigned i = 0; i < count; ++i)
        if (!strcmp(items[i].path, path)) return &items[i];
    return NULL;
#endif
}

static int cache_filename(const char *path)
{
    if (strncmp(path, PKG_CACHE_DIR, sizeof PKG_CACHE_DIR - 1)) return 0;
    const char *file = path + (sizeof PKG_CACHE_DIR - 1);
    unsigned n = strlen(file);
    const char *suffix[] = {PKG_DEB_SUFFIX, PKG_ARCH_SUFFIX};
    for (unsigned i = 0; i < sizeof suffix / sizeof suffix[0]; ++i) {
        unsigned len = strlen(suffix[i]);
        if (n > len && !strcmp(file + n - len, suffix[i]))
            return pkg_valid_name(file, n - len);
    }
    return 0;
}

/* A cache record is exactly one opaque, read-only file. Live downloads
 * must also match the path requested by the caller. Never touch manifest. */
static int index_cache(const unsigned char *p, unsigned length, const char *expected)
{
    if (count == MAX_FILES || length < 3 * SECTOR || length % SECTOR ||
        p[156] != '0' || octal(p + 100, 8) != 0444 || !header_checksum_ok(p) ||
        memcmp(p + 257, "ustar\0" "00", 8) || !all_zero(p + 157, 100) ||
        !all_zero(p + 345, SECTOR - 345) || !safe_name(p)) return -1;

    char path[101] = "/";
    strcpy(path + 1, (const char *)p);
    unsigned n = strlen(path + 1);
    if (!all_zero(p + n, 100 - n) || !cache_filename(path) ||
        (expected && strcmp(path, expected))) return -1;
    long len = octal(p + 124, 12);
    /* Require zero padding, two end blocks and no other entries. */
    if (len <= 0 || (unsigned long)len > length - 3 * SECTOR ||
        !all_zero(p + SECTOR + len, length - SECTOR - len)) return -1;
    if (find(path)) return -3;
    struct entry *e = &items[count];
    strcpy(e->path, path);
    e->data = p + SECTOR;
    e->size = (unsigned long)len;
    e->executable = 0;
    ++count;
    return 0;
}

/* BusyBox dispatches by argv[0]. Keep these virtual names out of items[]:
 * a later package can provide an applet's real executable without a catalog
 * conflict. /bin is searched before /usr/bin, so leave /bin to packages. */
static const struct entry *busybox;
static const char *const applets[] = {
    "/usr/bin/awk",      "/usr/bin/base64",   "/usr/bin/basename", "/usr/bin/cmp",
    "/usr/bin/cut",      "/usr/bin/date",     "/usr/bin/diff",     "/usr/bin/dirname",
    "/usr/bin/env",      "/usr/bin/expr",     "/usr/bin/fold",     "/usr/bin/grep",
    "/usr/bin/head",     "/usr/bin/hexdump",  "/usr/bin/id",       "/usr/bin/nproc",
    "/usr/bin/od",       "/usr/bin/paste",    "/usr/bin/printf",   "/usr/bin/ps",
    "/usr/bin/readlink",
    "/usr/bin/realpath", "/usr/bin/sed",      "/usr/bin/seq",      "/usr/bin/sha256sum",
    "/usr/bin/sleep",    "/usr/bin/sort",     "/usr/bin/stat",     "/usr/bin/tail",
    "/usr/bin/tee",      "/usr/bin/tr",       "/usr/bin/uniq",     "/usr/bin/wc"
};
enum { APPLET_COUNT = sizeof applets / sizeof applets[0] };

static const struct entry *lookup(const char *path)
{
    const struct entry *e = find(path);
    if (e || !busybox || strncmp(path, "/usr/bin/", 9)) return e;
    for (unsigned i = 0; i < APPLET_COUNT; ++i)
        if (!strcmp(path, applets[i]))
            return fs_ino(path) > 0 ? NULL : busybox;
    return NULL;
}

#ifdef NATIVE_DESKTOP
#include "native_disk.inc"
#endif

static const unsigned char *archive_data(const char *path, unsigned long *size)
{
    const struct entry *e = lookup(path);
    if (size) *size = !e ? 0 : e->data == manifest ? manifest_size : e->size;
    return e ? e->data : NULL;
}

#ifdef NATIVE_DESKTOP
static int approved_hash(const char *policy, const unsigned char digest[32])
{
    /* Never take policy from an imported package or a writable volume. */
    const struct native_node *n = native_find(policy);
    unsigned long bytes;
    const unsigned char *p = n ? native_load(n, &bytes) : NULL;
    if (!p || !bytes || bytes > 48*32 || bytes % 32) return 0;
    for (unsigned i = 0; i < bytes; i += 32)
        if (!memcmp(p + i, digest, 32)) return 1;
    return 0;
}

int pkg_approved_tool(const char *tool, const unsigned char digest[32])
{
    static const char *const paths[] = {
        "/usr/share/usherb/approved-rt-dash", "/usr/share/usherb/approved-rt-bash",
        "/usr/share/usherb/approved-rt-env", "/usr/share/usherb/approved-rt-dirname",
        "/usr/share/usherb/approved-rt-readlink",
        "/usr/share/usherb/approved-rt-steam-runtime-launch-client",
        "/usr/share/usherb/approved-rt-lsof"
    };
    for (unsigned i = 0; i < sizeof paths / sizeof *paths; ++i)
        if (!strcmp(tool, paths[i] + sizeof("/usr/share/usherb/approved-rt-") - 1))
            return approved_hash(paths[i], digest);
    return 0;
}

int pkg_approved_elf(unsigned elf_class, const unsigned char digest[32])
{
    /* 0 is reserved for verified, immutable shell snapshots. */
    if (elf_class > 2) return 0;
    return approved_hash(!elf_class ? "/usr/share/usherb/approved-shell" : elf_class == 1 ?
        "/usr/share/usherb/approved-i386" : "/usr/share/usherb/approved-amd64", digest);
}

int pkg_approved_interpreter(unsigned elf_class, const unsigned char digest[32])
{
    if (elf_class != 1 && elf_class != 2) return 0;
    return approved_hash(elf_class == 1 ? "/usr/share/usherb/approved-ld-i386" :
        "/usr/share/usherb/approved-ld-amd64", digest);
}
#endif

const unsigned char *pkg_lookup(const char *path, unsigned long *size)
{
#ifdef NATIVE_DESKTOP
    const struct native_node *node = native_find(path);
    if (node) return native_load(node, size);
#endif
    return archive_data(path, size);
}

int pkg_stat(const char *path, unsigned long *size)
{
#ifdef NATIVE_DESKTOP
    const struct native_node *node = native_find(path);
    if (node) {
        if (size) *size = node->id ? native_objects[node->id - 1].size : 0;
        return node->id != 0;
    }
#endif
    return archive_data(path, size) != NULL;
}

int pkg_exec(const char *path)
{
#ifdef NATIVE_DESKTOP
    const struct native_node *node = native_find(path);
    if (node) return node->id && native_objects[node->id - 1].executable;
#endif
    const struct entry *e = lookup(path);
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
#ifdef NATIVE_DESKTOP
    const struct native_node *node = native_find(path);
    if (node) return !node->id;
    size_t n = strlen(path);
    char prefix[sizeof items[0].path];
    if (n == 1 && *path == '/') return count != 0;
    if (n + 1 >= sizeof prefix) return 0;
    memcpy(prefix, path, n);
    prefix[n++] = '/';
    prefix[n] = 0;
    const struct entry *e = successor(prefix);
    return e && !strncmp(e->path, prefix, n);
#else
    size_t n = strlen(path);
    for (unsigned i = 0; i < count; ++i)
        if (relative(path, n, items[i].path)) return 1;
    return 0;
#endif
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
#ifdef NATIVE_DESKTOP
        if (native_find(full)) continue;
#endif
        if (fs_ino(full) > 0) continue;
        if (slash && (!strcmp(full,"/bin") || !strcmp(full,"/usr") ||
                      !strcmp(full,"/usr/bin") || !strcmp(full,"/dev") ||
                      !strcmp(full,"/proc"))) continue;
        memcpy(name, p, len);
        name[len] = 0;
        emit(name, slash != NULL);
    }
#ifdef NATIVE_DESKTOP
    native_list(dir, emit);
#endif
    if (!busybox || strcmp(dir, "/usr/bin")) return;
    for (unsigned i = 0; i < APPLET_COUNT; ++i) {
#ifdef NATIVE_DESKTOP
        if (native_find(applets[i])) continue;
#endif
        if (lookup(applets[i]) == busybox)
            emit(applets[i] + 9, 0);
    }
}

int pkg_init(void)
{
    if (!package_bytes) return 0;
    if (package_bytes > (128UL << 20)) return -1;
    int rc = index_tar((const unsigned char *)(352UL << 20), package_bytes, 1);
    if (rc < 0) return rc;

    /* Only the immutable boot module can supply the fallback binary. */
    const struct entry *e = find("/usr/bin/busybox");
    if (!e) e = find("/bin/busybox");
    if (e && e->executable && e->size >= 4 && !memcmp(e->data, "\177ELF", 4))
        busybox = e;
    return 0;
}

/* Append-only primary slave. Commit the catalog last, so an interrupted
 * payload write cannot become a package at next boot. Never reformat here. */
#define STORE ((unsigned char *)(224UL << 20))
enum { DELTA = 32 << 20, SLOTS = 62 };
static unsigned capacity;
static struct catalog {
    char magic[16];
    struct record { uint32_t length, checksum; } record[SLOTS];
} disk;
_Static_assert(sizeof disk == SECTOR, "package catalog size");
static unsigned used, slots;
static int writable;

static uint32_t checksum(const unsigned char *data, unsigned length)
{
    uint32_t h = 2166136261u;
    while (length--) h = (h ^ *data++) * 16777619u;
    return h;
}

/* Both catalog versions store USTAR records. Only a cache record may
 * start with this prefix. Ordinary installs still require a manifest. */
static int index_record(const unsigned char *data, unsigned length)
{
    if (!memcmp(data, &PKG_CACHE_DIR[1], sizeof PKG_CACHE_DIR - 2))
        return index_cache(data, length, NULL);
    return index_tar(data, length, 0);
}

int pkg_mount(void)
{
    static const char old[16] = "USHERB-PKG-1", magic[16] = "USHERB-PKG-2";
    if (ide_transfer(1, 0, 1, &disk, 0) < 0) return 0; /* optional */
    if (!memcmp(magic, disk.magic, sizeof magic)) capacity = 64 << 20;
    else if (!memcmp(old, disk.magic, sizeof old)) capacity = 24 << 20;
    else return -1;
    for (; slots < SLOTS; ++slots) {
        struct record r = disk.record[slots];
        unsigned len = r.length;
        if (!len) break;
        if (len > DELTA || len > capacity - used || len % SECTOR ||
            ide_transfer(1, 1 + used / SECTOR, len / SECTOR, STORE + used, 0) < 0 ||
            checksum(STORE + used, len) != r.checksum || index_record(STORE + used, len) < 0)
            return -1;
        used += len;
    }
    for (unsigned i = slots; i < SLOTS; ++i)
        if (disk.record[i].length || disk.record[i].checksum) return -1;
    writable = 1;
    return 1;
}

unsigned char *pkg_buffer(unsigned *limit)
{
    *limit = capacity - used;
    if (*limit > DELTA) *limit = DELTA;
    if (slots == SLOTS) *limit = 0;
    return writable ? STORE + used : NULL;
}

static int contains(const char *p, const char *name)
{
    size_t n = strlen(name);
    while (*p) {
        const char *end = strchr(p, '\n');
        if (!end) break;
        const char *start = strchr(p, ' ');
        if (start && start < end && (size_t)(end - start) > n + 1 &&
            !strncmp(start + 1, name, n) && start[n + 1] == ' ') return 1;
        p = end + 1;
    }
    return 0;
}

#ifdef NATIVE_DESKTOP
/* Only advertise programs that really have executable files on this disk. */
void pkg_desktop_list(void)
{
    static const char *names[] = {"dolphin", "kate", "konsole", "firefox"};
    unsigned long bytes;
    const unsigned char *p = pkg_lookup("/usr/share/usherb/native-list", &bytes);
    if (!p || !bytes || bytes > 512 || bytes >= sizeof manifest - manifest_size) return;
    unsigned off = 0;
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
        char path[40] = "/usr/bin/";
        strcpy(path + 9, names[i]);
        size_t len = strlen(names[i]);
        if (!pkg_exec(path) || bytes - off < len + 10 ||
            memcmp(p + off, "native ", 7) || memcmp(p + off + 7, names[i], len) ||
            p[off + 7 + len] != ' ') return;
        off += len + 8;
        unsigned start = off;
        while (off < bytes && p[off] >= 33 && p[off] <= 126) ++off;
        if (off == start || off == bytes || p[off++] != '\n') return;
    }
    if (off == bytes) {
        memcpy(manifest + manifest_size, p, bytes);
        manifest_size += bytes;
        manifest[manifest_size] = 0;
    }
}
#endif

int pkg_installed(const char *name)
{
    return contains((const char *)manifest, name);
}

static int store(unsigned length, const char *expected, int cache)
{
    unsigned limit, old_count = count, old_size = manifest_size;
    unsigned char *data = pkg_buffer(&limit);
    if (!expected || !data || !length || length > limit) return -1;
    int indexed = cache ? index_cache(data, length, expected) : index_tar(data, length, 0);
    if (indexed < 0) return indexed;
    if (cache || contains((const char *)manifest + old_size, expected)) {
        disk.record[slots] = (struct record){length, checksum(data, length)};
        if (ide_transfer(1, 1 + used / SECTOR, length / SECTOR, data, 1) == 0 &&
            ide_flush(1) == 0 && ide_transfer(1, 0, 1, &disk, 1) == 0 &&
            ide_flush(1) == 0) {
            ++slots;
            used += length;
            return 0;
        }
        writable = 0;
    }
    count = old_count;
#ifdef NATIVE_DESKTOP
    if (sorted > count) sorted = 0;
#endif
    manifest_size = old_size;
    manifest[old_size] = 0;
    return writable ? -1 : -2;
}

int pkg_store(unsigned length, const char *name)
{
    return store(length, name, 0);
}

int pkg_store_cache(unsigned length, const char *path)
{
    return store(length, path, 1);
}
