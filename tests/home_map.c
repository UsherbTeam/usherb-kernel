/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise the actual kernel map and commit code with RAM-backed IDE.
 * Pass a pristine M4 image from host/home_disk.py, or append --m3
 * when testing a volume made with its --m3 option. The source is opened
 * read-only. All simulated writes are private COW mappings. */
#include "home_ide.h"
#include <sys/wait.h>

static unsigned seen;

#define STAGE "/home/desktop/staging"
#define SAVED "/home/desktop/installed"
#define SAMPLE SAVED "/14000"
enum { MEMBERS = 14001 };

static void count_entry(const char *name, int dir)
{
    assert(*name && !dir && home_listing_id());
    ++seen;
}

static void tree(void)
{
    unsigned before = home_free_inodes();
    assert(home_capacity() == expected && before == expected - 3);
    assert(!home_create(STAGE, 1, 0700));
    for (unsigned i = 0; i < MEMBERS; ++i) {
        char name[80];
        snprintf(name, sizeof name, STAGE "/%u", i);
        assert(!home_create(name, 0, 0644));
        assert(home_write(name, 0, &i, sizeof i) == sizeof i);
    }
    assert(data_sectors == MEMBERS);
    assert(home_free_inodes() == before - 1 - MEMBERS);
    assert(!home_list(STAGE, count_entry) && seen == MEMBERS);
    assert(!home_symlink(STAGE "/current", "./14000"));
    int moved = home_ino(STAGE "/14000");
    assert(moved > 9216 && home_ino(STAGE "/14000") == moved);
    assert(!home_rename(STAGE, SAVED));
    assert(home_ino(STAGE "/14000") == -2 && home_ino(SAMPLE) == moved);
    /* Equal length and equal tail select the same path cache slot. */
    int second = home_ino(SAVED "/11000");
    assert(second > 0 && second != moved && home_ino(SAMPLE) == moved);
    const char *leaf = NULL;
    unsigned parent = 0;
    assert(resolve(SAMPLE, &parent, &leaf) == moved);
    assert(parent == (unsigned)home_ino(SAVED) && !strcmp(leaf, "14000"));
    assert(home_mount() == 1 && home_ino(SAMPLE) == moved);
    char target[512];
    assert(home_readlink(SAVED "/current", target) > 0 && !strcmp(target, "./14000"));
    for (unsigned i = 0; i < MEMBERS; ++i) {
        char name[80];
        unsigned value = ~0u;
        snprintf(name, sizeof name, SAVED "/%u", i);
        assert(home_read(name, 0, &value, sizeof value) == sizeof value && value == i);
    }
    assert(!home_unlink(SAVED "/current", 0) && !home_unlink(SAVED "/0", 0));
    assert(!home_create(SAVED "/replacement", 0, 0600));
    int replacement = home_ino(SAVED "/replacement");
    assert(replacement > 0 && home_ino(SAVED "/0") == -2);
    assert(home_ino(SAVED "/1") != replacement);
    assert(!home_rename(SAVED "/replacement", SAVED "/1"));
    assert(home_ino(SAVED "/replacement") == -2 && home_ino(SAVED "/1") == replacement);
    assert(home_mount() == 1 && home_free_inodes() == before - MEMBERS);
    assert(home_ino(SAVED "/0") == -2 && home_ino(SAVED "/current") == -2);
    unsigned long size;
    assert(!home_stat(SAVED "/1", &size) && !size);
}

/* Deliberately corrupt a checked name on the private COW image. Recompute
 * the CRC to exercise structural validation independently of torn writes. */
static void bad_reference(const char *path, unsigned wrong)
{
    int id = resolve(path, 0, 0);
    assert(id > 0 && node(id)->type == HARD);
    unsigned index = inode_page(id);
    struct page *p = (void *)(image + 512UL * page_lba(index));
    struct page backup = *p;
    p->u.files[(id - 1) % 3].size = wrong;
    p->crc = checksum(p, sizeof *p - 4);
    assert(home_mount() == -1);
    *p = backup;
    assert(home_mount() == 1);
}

static unsigned shared;
static void check_name(const char *name, int dir)
{
    assert(*name && !dir && home_listing_id() == shared);
    ++seen;
}

static void hardlinks(void)
{
    const char *a = SAVED "/original", *b = STAGE "/second", *c = STAGE "/third";
    const char *d = STAGE "/renamed", *other = SAVED "/other";
    unsigned long before = home_free(), size, times[6] = {0};
    unsigned char buf[8];
    assert(!home_create(a, 0, 0644));
    assert(!home_create(STAGE, 1, 0700));
    assert(!home_session_dir("/home/guest", 1));
    assert(!home_create("/home/guest/private", 0, 0600));
    assert(!home_symlink(SAVED "/soft", "original"));
    assert(home_link(SAVED "/soft", b) == -1 && home_link(STAGE, b) == -1);
    assert(!home_unlink(SAVED "/soft", 0));
    assert(home_link(a, "/tmp/outside") == -18 && home_link(a, "/home/guest/outside") == -18);
    assert(home_link(a, STAGE "/missing/file") == -2 && home_link(b, a) == -2);
    assert(home_link(a, STAGE "/../alias") == -22);
    assert(home_write(a, 0, "data", 4) == 4);
    assert(home_ino(a) > 0);
    shared = home_ino(a);
    unsigned slots = home_free_inodes();
    data_sectors = 0;
    assert(!home_link(a, b) && !home_link(b, c) && home_link(a, c) == -17);
    assert(!data_sectors && home_free_inodes() == slots - 2);
    assert(home_free() == before - V2_BLOCK && home_nlink(shared) == 3);
    seen = 0;
    assert(!home_list(STAGE, check_name) && seen == 2);
    assert(home_rename(a, "/tmp/new") == -18 && home_rename(b, "/home/guest/new") == -18);
    assert(home_rename(STAGE, "/tmp/moved") == -18);
    assert(!home_rename(a, b) && !home_rename(c, a));
    assert(!home_rename(b, d) && home_ino(b) == -2);
    assert(!home_chmod(d, 0600) && !home_utimes(c, (unsigned long[]){4, 5, 6, 7}, 3));
    assert(home_mount() == 1 && home_nlink(shared) == 3);
    assert(home_ino(a) == (int)shared && home_ino(d) == (int)shared && home_ino(c) == (int)shared);
    assert(home_mode(home_ino(a)) == 0600);
    home_times(home_ino(d), times);
    assert(times[0] == 4 && times[1] == 5 && times[2] == 6 && times[3] == 7);
    bad_reference(c, resolve(c, 0, 0));  /* Self */
    bad_reference(c, resolve(d, 0, 0));  /* Another HARD */
    bad_reference(c, home_ino(STAGE));
    bad_reference(c, home_ino("/home/guest/private"));
    bad_reference(c, FILES + 1);
    assert(home_write(c, 1, "X", 1) == 1);
    assert(home_read(d, 0, buf, sizeof buf) == 4 && !memcmp(buf, "dXta", 4));
    assert(!home_allocate(d, V2_BLOCK, V2_BLOCK));
    assert(!home_stat(a, &size) && size == 2 * V2_BLOCK);
    assert(home_sectors(home_ino(c)) == 2 * V2_BLOCK / 512);
    assert(!home_truncate(c, 2));
    stop_before_selector = 1;
    assert(home_unlink(a, 0) == -5);
    stop_before_selector = 0;
    assert(home_mount() == 1 && home_nlink(shared) == 3);
    assert(home_read(a, 0, buf, sizeof buf) == 2 && !memcmp(buf, "dX", 2));
    assert(!home_unlink(c, 0) && home_nlink(shared) == 2);
    assert(!home_unlink(a, 0) && home_ino(a) == -2);
    assert(home_mount() == 1 && home_ino(d) == (int)shared && home_nlink(shared) == 1);
    assert(!home_link(d, a) && !home_create(other, 0, 0600));
    assert(!home_rename(other, d)); /* Replace the primary again. */
    assert(home_mount() == 1 && home_ino(a) == (int)shared && home_nlink(shared) == 1);
    assert(home_read(a, 0, buf, sizeof buf) == 2 && !memcmp(buf, "dX", 2));
    assert(home_ino(d) != (int)shared && !home_stat(d, &size) && !size);
    assert(!home_unlink(a, 0) && !home_unlink(d, 0) && home_free() == before);

    /* A Steam-sized tree of links incurs no data I/O, even across the two
       metadata ranges. The interrupted-write test uses one of these files. */
    data_sectors = read_sectors = 0;
    for (unsigned i = 1; i < MEMBERS; ++i) {
        char src[80], dst[80];
        snprintf(src, sizeof src, SAVED "/%u", i);
        snprintf(dst, sizeof dst, STAGE "/%u", i);
        assert(!home_link(src, dst));
    }
    assert(home_mount() == 1 && !data_sectors && !read_sectors && home_free() == before);
    assert(home_ino(STAGE "/14000") == home_ino(SAMPLE) && home_nlink(home_ino(SAMPLE)) == 2);
    printf("Home M%u: 14000 hardlinks, zero data I/O, shared inode and commit recovery OK\n", format);
}

static void allocation(void)
{
    const char *path = SAVED "/1";
    unsigned long before = home_free(), size;
    unsigned char bytes[513];
    unsigned stride = home_block_size();
    data_sectors = 0;
    assert(home_allocate(path, 0, 8UL << 30) == -28);
    assert(home_free() == before && !home_stat(path, &size) && !size);
    assert(!home_allocate(path, 100, 2 * stride));
    assert(!home_allocate(path, 0, stride));
    assert(home_free() == before - 3UL * stride && !data_sectors);
    assert(home_mount() == 1 && !home_stat(path, &size) && size == 100 + 2 * stride);
    assert(home_seek(path, 0, 3) == -6);
    memset(bytes, 0xaa, sizeof bytes);
    assert(home_read(path, 0, bytes, sizeof bytes) == sizeof bytes);
    for (unsigned i = 0; i < sizeof bytes; ++i) assert(!bytes[i]);
    assert(home_write(path, stride + 257, "x", 1) == 1);
    assert(home_seek(path, 0, 3) == stride);
    assert(!home_allocate(path, stride + 1, 2000));
    assert(home_mount() == 1 && home_free() == before - 3UL * stride);
    assert(home_read(path, stride, bytes, sizeof bytes) == sizeof bytes);
    for (unsigned i = 0; i < sizeof bytes; ++i) assert(bytes[i] == (i == 257 ? 'x' : 0));
    assert(!home_truncate(path, 0) && home_free() == before);
}

/* A decompressor alternates reads from one archive with writes to many
 * extracted files. Count actual sector transfers independent of CPU speed. */
static void extraction(void)
{
    const char *archive = SAVED "/archive", *output = SAVED "/output";
    static unsigned char payload[V2_BLOCK], result[V2_BLOCK];
    unsigned char chunk[4096];
    for (unsigned i = 0; i < sizeof payload; ++i) payload[i] = (unsigned char)(i + (i >> 12));
    assert(!home_create(archive, 0, 0600));
    assert(!home_create(output, 0, 0600));
    assert(home_write(archive, 0, payload, sizeof payload) == sizeof payload);
    assert(home_mount() == 1);
    data_sectors = read_sectors = 0;
    for (unsigned i = 0; i < sizeof payload; i += sizeof chunk) {
        assert(home_read(archive, i, chunk, sizeof chunk) == sizeof chunk);
        assert(home_write(output, i, chunk, sizeof chunk) == sizeof chunk);
    }
    printf("Home extraction, 32 alternating reads/writes: %u sectors read, %u written\n",
           read_sectors, data_sectors);
    assert(read_sectors == sizeof payload / 512 && data_sectors == sizeof payload / 512);
    assert(home_mount() == 1);
    assert(home_read(output, 0, result, sizeof result) == sizeof result);
    assert(!memcmp(result, payload, sizeof result));
    /* Appending to a cached short block must invalidate the read cache
       even when another write evicts the output buffer. */
    assert(!home_truncate(output, 512));
    assert(home_mount() == 1);
    assert(home_read(output, 0, result, 512) == 512);
    assert(home_write(output, 550, "Z", 1) == 1);
    assert(home_write(archive, 0, "Q", 1) == 1);
    assert(home_read(output, 0, result, 551) == 551);
    assert(!memcmp(result, payload, 512) && result[550] == 'Z');
    for (unsigned i = 512; i < 550; ++i) assert(!result[i]);
    /* Sparse growth followed by an unaligned shrink must never copy the
       previous buffer owner's bytes into the now-initialized prefix. */
    assert(!home_truncate(output, 8192));
    assert(!home_truncate(output, 5123));
    assert(home_mount() == 1);
    assert(home_read(output, 0, result, 5123) == 5123);
    for (unsigned i = 551; i < 5123; ++i) assert(!result[i]);
}

static void full_tree(void)
{
    /* home_mount builds the free list in ascending order. Fill through
       the last slot and exercise the last bit of the final selector. */
    const char *alias = SAVED "/last", *high = SAVED "/high";
    unsigned available = home_free_inodes();
    unsigned long bytes = home_free();
    assert(available > 2);
    data_sectors = read_sectors = 0;
    for (unsigned i = 0; i < available - 2; ++i) {
        char path[80];
        snprintf(path, sizeof path, SAVED "/fill%u", i);
        assert(!home_create(path, 0, 0600));
    }
    assert(!data_sectors && !read_sectors && home_free() == bytes);
    assert(!home_create(high, 0, 0600) && home_ino(high) == (int)expected - 1);
    assert(home_write(high, 0, "data", 4) == 4);
    assert(!home_allocate(high, V2_BLOCK, V2_BLOCK));
    assert(home_mount() == 1 && home_free_inodes() == 1);
    assert(home_nlink(home_ino(SAMPLE)) == 2);
    assert(inode_page(home_ino(SAMPLE)) >= PAGES && inode_page(home_ino(SAMPLE)) < M3_PAGES);
    /* In M4 this updates both banked bitmaps. Neither half of the name
       transition may become visible before the sector commit. */
    data_sectors = 0;
    stop_before_selector = 1;
    assert(home_link(SAMPLE, alias) == -5);
    stop_before_selector = 0;
    assert(home_mount() == 1 && home_free_inodes() == 1 && home_ino(alias) == -2);
    assert(home_nlink(home_ino(SAMPLE)) == 2 && !home_link(SAMPLE, alias));
    assert(home_mount() == 1 && !home_free_inodes() && !data_sectors);
    assert(home_ino(alias) == home_ino(SAMPLE) && home_nlink(home_ino(SAMPLE)) == 3);
    assert(resolve(alias, 0, 0) == (int)expected);
    assert(home_create(SAVED "/overflow", 0, 0600) == -28);
    assert(home_link(SAMPLE, SAVED "/overflow") == -28);
    assert(!home_unlink(alias, 0) && !home_symlink(alias, "high"));
    char target[512];
    assert(home_mount() == 1 && home_readlink(alias, target) == (int)expected);
    assert(!strcmp(target, "high") && !home_unlink(alias, 0));
    assert(!home_create(alias, 0, 0600) && home_ino(alias) == (int)expected);
    assert(home_write(alias, 0, "last", 4) == 4);
    assert(home_mount() == 1 && !home_free_inodes() && home_free() == bytes - 3UL * V2_BLOCK);
    assert(home_read(alias, 0, target, 4) == 4 && !memcmp(target, "last", 4));
    assert(home_read(high, 0, target, 4) == 4 && !memcmp(target, "data", 4));
    assert(home_read(high, V2_BLOCK, target, 4) == 4 && !memcmp(target, "\0\0\0\0", 4));
    assert(!home_unlink(alias, 0) && !home_unlink(high, 0));
    assert(home_mount() == 1 && home_free_inodes() == 2 && home_free() == bytes);
    printf("Home M%u: %u slots, ENOSPC, reuse and interrupted hardlink commit OK\n",
           format, expected);
}

static void rejected_page(unsigned lba)
{
    image[512UL * lba] ^= 1;
    assert(home_mount() == -1);
    image[512UL * lba] ^= 1;
    assert(home_mount() == 1 && home_capacity() == expected);
}

static void reject_geometry(void)
{
    struct selector *s = (void *)(image + 512 * (1 + (vol->active.generation & 1)));
    struct selector backup = *s;
    /* Even with correct CRCs, two different formats must not be mixed. */
    strcpy(s->magic, expected == 36864 ? "USHERB-HOME-M4" : "USHERB-HOME-M3");
    s->crc = checksum(s, sizeof *s - 4);
    assert(home_mount() == -1);
    *s = backup;
    assert(home_mount() == 1);
    if (expected == 61440) {
        s->tail_bank = 2;
        s->crc = checksum(s, sizeof *s - 4);
        assert(home_mount() == -1);
        *s = backup;
        assert(home_mount() == 1);
        rejected_page(tail_lba(&vol->active));
        rejected_page(page_lba(TOTAL - 1));
    }
}

static void tail(void)
{
    unsigned char bytes[1536];
    memset(bytes, 0x5a, sizeof bytes);
    data_sectors = 0;
    assert(home_write(SAMPLE, 0, bytes, 512) == 512);
    assert(home_write(SAMPLE, 512, bytes, 512) == 512);
    assert(data_sectors == 2);
    stop_before_selector = 1;
    assert(home_write(SAMPLE, 1024, bytes, 512) == -5);
    stop_before_selector = 0;
    unsigned long size;
    assert(home_mount() == 1 && !home_stat(SAMPLE, &size) && size == 1024);
    /* A failed append must remain invisible even after growing the file. */
    assert(!home_truncate(SAMPLE, 1536));
    assert(home_read(SAMPLE, 0, bytes, sizeof bytes) == sizeof bytes);
    for (unsigned i = 0; i < sizeof bytes; ++i) assert(bytes[i] == (i < 1024 ? 0x5a : 0));
    assert(home_write(SAMPLE, 20, "q", 1) == 1);
    assert(!home_truncate(SAMPLE, 513) && !home_truncate(SAMPLE, 4096));
    assert(home_mount() == 1);
    assert(home_read(SAMPLE, 0, bytes, sizeof bytes) == sizeof bytes);
    for (unsigned i = 0; i < sizeof bytes; ++i)
        assert(bytes[i] == (i == 20 ? 'q' : i < 513 ? 0x5a : 0));
    /* Reject corrupt extended metadata without attempting repair. */
    image[512UL * extra_lba(&vol->active)] ^= 1;
    assert(home_mount() == -1);
}

/* This child runs on a private copy of the test image, so the exact
   free-inode and commit-count assertions in the parent stay meaningful. */
static void game_views(void)
{
    char backing[512], long_path[512], value;
    const unsigned apps[] = {1, 0xfffffffeu};
    const char *roots[] = {GAME_HOME, GAME_TMP};
    const char *files[] = {GAME_HOME "/data", GAME_TMP "/data"};
    for (unsigned i = 0; i < 2; ++i) {
        test_game_app = 0;
        for (unsigned j = 0; j < 2; ++j) {
            assert(!home_game_path(backing, sizeof backing, roots[j], apps[i]));
            assert(!home_session_dir(backing, 1));
        }
        test_game_app = apps[i];
        for (unsigned j = 0; j < 2; ++j) {
            assert(!home_session_dir(roots[j], 0));
            assert(home_ino(files[j]) == -2);
            assert(!home_create(files[j], 0, 0600));
            value = (char)(i * 2 + j);
            assert(home_write(files[j], 0, &value, 1) == 1);
            assert(!home_rename(files[j], j ? GAME_TMP "/saved" : GAME_HOME "/saved"));
            assert(!home_rename(j ? GAME_TMP "/saved" : GAME_HOME "/saved", files[j]));
        }
    }
    assert(!home_game_path(backing, sizeof backing, GAME_HOME, test_game_app));
    assert(!strcmp(backing, GAME_HOME "-fffffffe"));
    assert(home_game_path(backing, 10, GAME_TMP, test_game_app) == -36);
    assert(home_game_path(backing, sizeof backing, GAME_HOME "other", 1) == -22);
    memset(long_path, 'a', sizeof long_path);
    memcpy(long_path, GAME_HOME "/", sizeof GAME_HOME);
    long_path[sizeof long_path - 1] = 0;
    assert(home_ino(long_path) == -36);
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < 6; ++i) {
            test_game_app = apps[i & 1];
            for (unsigned j = 0; j < 2; ++j) {
                assert(home_read(files[j], 0, &value, 1) == 1);
                assert(value == (char)((i & 1) * 2 + j));
            }
        }
        test_game_app = 0;
        assert(home_ino(GAME_HOME "/data") == -2);
        assert(home_link(GAME_HOME "-00000001/data", GAME_HOME "-fffffffe/cross") == -18);
        assert(home_mount() == 1);
    }
}

/* All paths below are local fixtures in the same disposable child as
   game_views(). The guest profile test covers access by other domains. */
static void steam_views(void)
{
    static const char *roots[] = {DESKTOP_HOME, STEAM_HOME, STEAM_TMP, STEAM_RUN_STORE};
    const char *saved = STEAM_HOME "/saved", *fresh = STEAM_HOME "/new";
    char value;
    assert(!test_game_app);
    for (unsigned i = 0; i < sizeof roots / sizeof *roots; ++i)
        assert(!home_session_dir(roots[i], 1));
    assert(!home_create(saved, 0, 0600) && home_write(saved, 0, "S", 1) == 1);
    assert(!home_create(fresh, 0, 0600) && home_write(fresh, 0, "N", 1) == 1);
    /* Power loss before publication must preserve the previous file
       and all private directory markers on both supported layouts. */
    stop_before_selector = 1;
    assert(home_rename(fresh, saved) == -5);
    stop_before_selector = 0;
    for (int pass = 0; pass < 2; ++pass) {
        assert(home_mount() == 1);
        for (unsigned i = 0; i < sizeof roots / sizeof *roots; ++i) {
            assert(!home_session_dir(roots[i], 0));
            assert(home_mode(home_ino(roots[i])) == 0700);
        }
        assert(home_read(saved, 0, &value, 1) == 1 && value == (pass ? 'N' : 'S'));
        assert(home_mode(home_ino(saved)) == 0600 && home_nlink(home_ino(saved)) == 1);
        assert(home_link(saved, DESKTOP_HOME "/copy") == -18);
        assert(home_link(saved, GAME_HOME "-fffffffe/copy") == -18);
        assert(home_link(saved, STEAM_RUN_STORE "/copy") == -18);
        assert(home_unlink(STEAM_RUN_STORE, 1) == -16);
        assert(home_rename(STEAM_HOME, "/home/other") == -16);
        if (!pass) assert(!home_rename(fresh, saved));
    }
}

int main(int argc, char **argv)
{
    if (argc != 2 && (argc != 3 || strcmp(argv[2], "--m3"))) return 2;
    expected = argc == 3 ? 36864 : 61440;
    int fd = open(argv[1], O_RDONLY);
    struct stat s;
    assert(fd >= 0 && !fstat(fd, &s) && s.st_size == (8L << 30));
    assert((s.st_mode & 0777) == 0600);
    image = mmap(NULL, s.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    assert(image != MAP_FAILED);
    close(fd);
    scratch(vol, sizeof *vol);
    scratch(extended, (EXTRA + TAIL) * sizeof *extended);
    scratch(indices, sizeof *indices);
    assert(home_mount() == 1 && home_extended());
    pid_t games = fork();
    assert(games >= 0);
    if (!games) { game_views(); steam_views(); _exit(0); }
    int status;
    assert(waitpid(games, &status, 0) == games && WIFEXITED(status) && !WEXITSTATUS(status));
    puts("Private AppID storage, warm cache, rename, links and remount OK");
    puts("Steam profile markers, file modes and interrupted replacement OK");
    tree();
    allocation();
    extraction();
    hardlinks();
    full_tree();
    reject_geometry();
    unsigned version = format;
    tail();
    printf("Home M%u: 14001 files, remount, preallocation, short writes and interrupted commit OK\n",
           version);
    return 0;
}
