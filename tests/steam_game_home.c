/* SPDX-License-Identifier: GPL-2.0-only */
/* Test-only writer. The sole destination is an inherited, fresh M4 volume.
 * No member name is resolved as a path on the machine building the VM. */
#include "home_ide.h"
#include "../desktop.h"
#include <stdlib.h>

#ifdef NDEBUG
#error "SLR4 import checks must be enabled"
#endif

#define ROOT "/home/games/SteamLinuxRuntime_4"
static unsigned char chunk[128 * 1024];
#include "slr4_tree.h"

static void read_name(char path[512], unsigned size)
{
    size_t base = sizeof ROOT;
    assert(size && size < 512 - base);
    memcpy(path, ROOT "/", base);
    assert(fread(path + base, 1, size, stdin) == size);
    path[base + size] = 0;
    assert(strlen(path + base) == size && !strchr(path, '\\'));
    const char *entry = path + base;
    for (;;) {
        size_t n = strcspn(entry, "/");
        assert(n && n <= 255 && !(n == 1 && *entry == '.') &&
               !(n == 2 && entry[0] == '.' && entry[1] == '.'));
        if (!entry[n]) break;
        entry += n + 1;
    }
}

static void import_one(const uint32_t header[3])
{
    unsigned kind = header[0], size = header[2];
    char path[512], target[512];
    read_name(path, header[1]);
    if (kind == 1) {
        assert(!size && !home_create(path, 1, 0755));
    } else if (kind == 2) {
        /* Absolute and ../ symlink targets are literal data in M4.
         * home_create and home_link do not follow a symlink parent. */
        assert(size && size < sizeof target && fread(target, 1, size, stdin) == size);
        target[size] = 0;
        assert(strlen(target) == size && !home_symlink(path, target));
    } else if (kind == 5) {
        read_name(target, size);
        assert(!home_link(target, path));
    } else {
        assert((kind == 3 || kind == 4) && size <= (1u << 30));
        assert(!home_create(path, 0, kind == 4 ? 0755 : 0644));
        for (unsigned i = 0; i < size;) {
            unsigned n = size - i < sizeof chunk ? size - i : sizeof chunk;
            assert(fread(chunk, 1, n, stdin) == n);
            assert(home_write(path, i, chunk, n) == (long)n);
            i += n;
        }
    }
}

/* This operation is restricted to the disposable test fixture while the
 * VM is OFF. It uses the public Home API and never rewrites payload blocks.
 * Subsequent snapshots inspect the fixed client library path only. */
static void prepare_inventory(void)
{
    static const char apps[] = STEAM_PROFILE_ROOT "/steamapps";
    static const char common[] = STEAM_PROFILE_ROOT "/steamapps/common";
    static const char target[] = STEAM_PROFILE_ROOT "/steamapps/common/SteamLinuxRuntime_4";
    SHA256_HASH reference;
    assert(fread(reference.bytes, 1, sizeof reference.bytes, stdin) == sizeof reference.bytes);
    assert(fgetc(stdin) == EOF && !ferror(stdin));
    assert(!home_session_dir(STEAM_HOME, 0) && !home_session_dir(GAME_HOME, 0));
    assert(!home_stat(STEAM_PROFILE_TOOL, NULL));
    assert(home_stat(STEAM_PROFILE_ROOT "/steamrt64/steam", NULL) == -2);
    assert(home_stat(apps, NULL) == -2 && home_stat(ROOT, NULL) == 1);
    int id = home_ino(ROOT);
    unsigned long bytes = home_free();
    unsigned inodes = home_free_inodes();
    assert(id > 0 && inodes >= 2 && !mprotect(image, 8UL << 30, PROT_READ));
    slr4_verify(&reference);
    assert(!mprotect(image, 8UL << 30, PROT_READ | PROT_WRITE));
    assert(!home_create(apps, 1, 0700) && !home_create(common, 1, 0700));
    assert(!home_rename(ROOT, target));
    assert(!msync(image, 8UL << 30, MS_SYNC) && !mprotect(image, 8UL << 30, PROT_READ));
    assert(home_mount() == 1 && format == 4 && home_stat(ROOT, NULL) == -2);
    assert(home_ino(target) == id && bytes == home_free());
    assert(inodes == home_free_inodes() + 2 && !data_sectors);
    puts("SLR4 offline fixture moved to local library with zero payload writes");
}

int main(int argc, char **argv)
{
    int paired = argc == 3 && !strcmp(argv[2], "--after-srt");
    int inventory = argc == 3 && !strcmp(argv[2], "--inventory");
    assert(argc == 2 || paired || inventory);
    int fd = atoi(argv[1]);
    struct stat s;
    assert(fd > 2 && !fstat(fd, &s) && S_ISREG(s.st_mode) && s.st_size == (8L << 30));
    expected = 61440;
    image = mmap(NULL, s.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(image != MAP_FAILED);
    scratch(vol, sizeof *vol);
    scratch(extended, (EXTRA + TAIL) * sizeof *extended);
    scratch(indices, sizeof *indices);
    assert(home_mount() == 1 && format == 4);
    if (inventory) {
        assert(s.st_uid == getuid() && s.st_nlink == 1 && (s.st_mode & 07777) == 0600);
        prepare_inventory();
        assert(!munmap(image, s.st_size) && !fsync(fd));
        return 0;
    }
    if (paired) {
        /* Only the disposable client runtime was written by steam-home.
         * Keep its directory and all hard links outside the GAME tree. */
        assert(!home_session_dir(STEAM_HOME, 0) && !home_stat(STEAM_PROFILE_TOOL, NULL));
        assert(home_stat(STEAM_PROFILE_ROOT "/steamrt64/steam", NULL) == -2);
        assert(home_stat(GAME_HOME, NULL) == -2);
        assert(home_free_inodes() >= 17124 && home_free() >= (13501UL << 17));
    } else {
        assert(home_free_inodes() == expected - 3);
    }
    assert(!home_session_dir("/home/games", 1));
    assert(!home_create(ROOT, 1, 0700));
    assert(!home_create("/home/games/.cache", 1, 0700));
    assert(!home_create("/home/games/.config", 1, 0700));
    assert(!home_create("/home/games/.local", 1, 0700));
    assert(!home_create("/home/games/.local/share", 1, 0700));
    uint32_t header[3];
    for (unsigned count = 0; ; ++count) {
        assert(fread(header, sizeof *header, 3, stdin) == 3);
        if (!header[0]) break;
        assert(count < expected);
        import_one(header);
    }
    SHA256_HASH reference;
    assert(!header[1] && !header[2]);
    assert(fread(reference.bytes, 1, sizeof reference.bytes, stdin) == sizeof reference.bytes);
    assert(fgetc(stdin) == EOF && !ferror(stdin));
    assert(!msync(image, s.st_size, MS_SYNC) && !mprotect(image, s.st_size, PROT_READ));
    assert(home_mount() == 1 && format == 4);
    slr4_verify(&reference);
    printf("SLR4 guest M4 remounted, %u free inodes and %lu free bytes\n",
           home_free_inodes(), home_free());
    assert(!munmap(image, s.st_size) && !fsync(fd));
    return 0;
}
