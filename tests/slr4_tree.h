/* SPDX-License-Identifier: GPL-2.0-only */
/* Independent host-side verifier for the read-only, freshly remounted M4.
 * Enumerate names from Home itself rather than replaying the import list.
 * No host pathname ever derives from a member of this tree. */
#ifndef USHERB_TEST_SLR4_TREE_H
#define USHERB_TEST_SLR4_TREE_H

#include "../sha256.c"

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "The M4 writer and SLR4 input protocol require a little-endian host"
#endif

struct slr4_member {
    char name[512];
    unsigned inode;
    int directory;
};

static struct slr4_member *slr4_members;
static uint32_t slr4_count, slr4_aliases[FILES + 1];
static const char *slr4_parent;

static void slr4_append(const char *base, int directory)
{
    assert(slr4_count < FILES && *base && strlen(base) <= 255);
    assert(strcmp(base, ".") && strcmp(base, "..") && !strpbrk(base, "/\\"));
    struct slr4_member *item = &slr4_members[slr4_count++];
    int n = snprintf(item->name, sizeof item->name, "%s%s%s",
                     slr4_parent, *slr4_parent ? "/" : "", base);
    assert(n > 0 && (size_t)n < sizeof item->name - sizeof ROOT);
    item->inode = home_listing_id();
    assert(item->inode && item->inode <= FILES);
    ++slr4_aliases[item->inode];
    item->directory = directory;
}

static int slr4_compare(const void *x, const void *y)
{
    const struct slr4_member *a = x, *b = y;
    return strcmp(a->name, b->name);
}

static void slr4_full_path(char path[512], const char *name)
{
    int n = snprintf(path, 512, ROOT "/%s", name);
    assert(n > 0 && n < 512);
}

static void slr4_record(Sha256Context *tree, const struct slr4_member *item)
{
    unsigned long size = 0;
    char path[512];
    slr4_full_path(path, item->name);
    assert(home_stat(path, &size) == item->directory && size <= (1u << 30));
    int id = home_ino(path);
    assert(id > 0 && (unsigned)id == item->inode);
    assert(slr4_aliases[id] == home_nlink(id)); /* no aliases outside this tree */
    unsigned mode = home_mode(id);
    assert(!(mode & 07000));
    uint32_t kind;
    Sha256Context payload;
    Sha256Initialise(&payload);
    if (item->directory) {
        assert(!size && !home_is_link(id));
        kind = 1;
    } else if (home_is_link(id)) {
        char target[512];
        assert(size && size < sizeof target && home_readlink(path, target) == id);
        assert(strlen(target) == size);
        Sha256Update(&payload, target, size);
        kind = 2;
    } else {
        kind = (mode & 0111) ? 4 : 3;
        for (unsigned long offset = 0; offset < size;) {
            unsigned n = size - offset < sizeof chunk ? size - offset : sizeof chunk;
            assert(home_read(path, offset, chunk, n) == (long)n);
            Sha256Update(&payload, chunk, n);
            offset += n;
        }
    }
    SHA256_HASH digest;
    Sha256Finalise(&payload, &digest);
    uint32_t header[3] = {kind, strlen(item->name), size};
    Sha256Update(tree, header, sizeof header);
    Sha256Update(tree, item->name, header[1]);
    Sha256Update(tree, digest.bytes, sizeof digest.bytes);
}

static void slr4_verify(const SHA256_HASH *expected_root)
{
    slr4_members = calloc(FILES, sizeof *slr4_members);
    assert(slr4_members && home_stat(ROOT, NULL) == 1);
    slr4_parent = "";
    assert(!home_list(ROOT, slr4_append));
    /* Breadth first, without recursion or following symbolic links. */
    for (unsigned i = 0; i < slr4_count; ++i) {
        if (!slr4_members[i].directory) continue;
        char path[512];
        slr4_parent = slr4_members[i].name;
        slr4_full_path(path, slr4_parent);
        assert(!home_list(path, slr4_append));
    }
    assert(slr4_count);
    qsort(slr4_members, slr4_count, sizeof *slr4_members, slr4_compare);
    static const char magic[] = "Usherb SLR4 tree v1"; /* include the NUL */
    Sha256Context tree;
    Sha256Initialise(&tree);
    Sha256Update(&tree, magic, sizeof magic);
    Sha256Update(&tree, &slr4_count, sizeof slr4_count);
    for (unsigned i = 0; i < slr4_count; ++i) {
        if (i) assert(slr4_compare(&slr4_members[i - 1], &slr4_members[i]) < 0);
        slr4_record(&tree, &slr4_members[i]);
    }
    SHA256_HASH root;
    Sha256Finalise(&tree, &root);
    assert(!memcmp(root.bytes, expected_root->bytes, sizeof root.bytes));
    printf("SLR4 read-only M4 independently verified %u entries SHA256 ", slr4_count);
    for (unsigned i = 0; i < sizeof root.bytes; ++i) printf("%02x", root.bytes[i]);
    putchar('\n');
    free(slr4_members);
}

#endif
