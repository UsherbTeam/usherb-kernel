/* SPDX-License-Identifier: GPL-2.0-only */
/* Populate a new, disposable M4 image for the network-free SteamRT
   probe. Names from the authenticated ZIP are never host filesystem
   paths. The only writable fd is inherited from the fixture builder. */
#include "home_ide.h"
#include <stdlib.h>

#define ROOT "/home/guest/.local/share/Steam"
static unsigned char chunk[128 * 1024];

static void import_one(const uint32_t header[3])
{
    unsigned kind = header[0], bytes = header[2];
    char path[512] = ROOT "/", target[512];
    const unsigned base = sizeof ROOT;
    assert(header[1] && header[1] < sizeof path - base);
    assert(fread(path + base, 1, header[1], stdin) == header[1]);
    assert(strlen(path + base) == header[1] && !strncmp(path + base, "steamrt64/", 10));
    assert(!strstr(path, "//") && !strstr(path, "/./") && !strstr(path, "/../"));
    const char *leaf = strrchr(path, '/') + 1;
    assert(*leaf && strcmp(leaf, ".") && strcmp(leaf, ".."));
    if (kind == 1) {
        assert(!bytes && !home_create(path, 1, 0755));
    } else if (kind == 2) {
        assert(bytes && bytes < sizeof target && fread(target, 1, bytes, stdin) == bytes);
        target[bytes] = 0;
        assert(strlen(target) == bytes && !home_symlink(path, target));
    } else {
        assert((kind == 3 || kind == 4) && bytes <= (128u << 20));
        assert(!home_create(path, 0, kind == 4 ? 0755 : 0644));
        for (unsigned i = 0; i < bytes;) {
            unsigned n = bytes - i < sizeof chunk ? bytes - i : sizeof chunk;
            assert(fread(chunk, 1, n, stdin) == n);
            assert(home_write(path, i, chunk, n) == (long)n);
            i += n;
        }
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    int fd = atoi(argv[1]);
    struct stat s;
    assert(fd > 2 && !fstat(fd, &s) && S_ISREG(s.st_mode) && s.st_size == (8L << 30));
    expected = 61440;
    image = mmap(NULL, s.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(image != MAP_FAILED);
    scratch(vol, sizeof *vol);
    scratch(extended, (EXTRA + TAIL) * sizeof *extended);
    scratch(indices, sizeof *indices);
    assert(home_mount() == 1 && format == 4 && home_free_inodes() == expected - 3);
    assert(!home_session_dir("/home/guest", 1));
    assert(!home_create("/home/guest/.local", 1, 0700));
    assert(!home_create("/home/guest/.local/share", 1, 0700));
    assert(!home_create(ROOT, 1, 0700));
    assert(!home_create(ROOT "/steamrt64", 1, 0755));
    uint32_t header[3];
    for (;;) {
        assert(fread(header, sizeof *header, 3, stdin) == 3);
        if (!header[0]) break;
        import_one(header);
    }
    assert(!header[1] && !header[2] && fgetc(stdin) == EOF && !ferror(stdin));
    assert(home_mount() == 1 && format == 4);
    printf("Mounted verified SteamRT guest tree, %u inodes\n", expected - home_free_inodes());
    assert(!munmap(image, s.st_size) && !fsync(fd));
    return 0;
}
