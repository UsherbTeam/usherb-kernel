/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c only for Native. Guest links live in the supervisor's
 * file table, never on a disk that another OS might mount as trusted data.
 * Both their paths and their absolute targets belong to the desktop UID. */
static struct guest_link *guest_link_find(const char *p)
{
    if (*p != '/' || (p[1] != 't' && p[1] != 'h')) return NULL;
    for (unsigned i = 0; i < COUNT(table->links); ++i)
        if (table->links[i].path[0] && EQ(table->links[i].path, p)) return &table->links[i];
    return NULL;
}

static int guest_link_below(const char *dir)
{
    for (unsigned i = 0; i < COUNT(table->links); ++i)
        if (table->links[i].path[0] && beneath(table->links[i].path, dir)) return 1;
    return 0;
}

static const char *guest_link_root(const char *target)
{
    if (beneath(target, DESKTOP_HOME)) return DESKTOP_HOME;
    if (beneath(target, DESKTOP_TMP)) return DESKTOP_TMP;
    return NULL;
}

static int guest_link_create(const char *path, unsigned long src)
{
    if (process_uid() != DESKTOP_UID || !may_change(path)) return -EACCES;
    if (!user_str(src, PATH)) return -EFAULT;
    const char *target = (const char *)src;
    if (!*target) return -ENOENT;
    const char *root = guest_link_root(target);
    if (!root || !desktop_tree(root)) return -EACCES;
    /* Check lexical confinement now, and actual confinement after each
     * substitution during lookup. Preserve the original text for readlink.
     * A missing target is legal. No traversal of other links on creation. */
    unsigned depth = 0;
    const char *p = target + strlen(root);
    while (*p) {
        if (*p == '/') { ++p; continue; }
        const char *start = p;
        while (*p && *p != '/') ++p;
        size_t n = p - start;
        if (n > 255) return -ENAMETOOLONG;
        if (n == 1 && *start == '.') continue;
        if (n == 2 && !memcmp(start, "..", 2)) {
            if (!depth) return -EACCES;
            --depth;
        } else ++depth;
    }
    size_t unused;
    int type = inspect(path, &unused);
    if (type != -ENOENT) return type < 0 ? type : -EEXIST;
    for (unsigned i = 0; i < COUNT(table->links); ++i) {
        struct guest_link *link = &table->links[i];
        if (link->path[0]) continue;
        strcpy(link->path, path);
        strcpy(link->target, target);
        link->ino = 0x10000000u | (++next_generation & 0x0fffffffu);
        return 0;
    }
    return -ENOSPC;
}

/* Restart from the designated root, folding the unconsumed suffix into a
 * single bounded scratch buffer. No recursion, even for cyclic link chains. */
static int guest_link_expand(const struct guest_link *link, char *scratch,
                             const char **rest, char *out, size_t *used)
{
    const char *root = guest_link_root(link->target);
    if (!root || !desktop_tree(root)) return -EACCES;
    *used = strlen(root);
    const char *suffix = link->target + *used;
    size_t n = strlen(suffix), m = strlen(*rest);
    if (*used + n + m >= PATH) return -ENAMETOOLONG;
    memmove(scratch + n, *rest, m + 1);
    memcpy(scratch, suffix, n);
    *rest = scratch;
    strcpy(out, root);
    return 0;
}

static const struct guest_link *listing_link;

static void guest_link_list(const char *dir, void (*emit)(const char *, int))
{
    if (process_uid() != DESKTOP_UID) return;
    size_t len = strlen(dir);
    for (unsigned i = 0; i < COUNT(table->links); ++i) {
        const struct guest_link *link = &table->links[i];
        if (strncmp(link->path, dir, len) || link->path[len] != '/') continue;
        const char *name = link->path + len + 1;
        if (strchr(name, '/')) continue;
        listing_link = link;
        emit(name, 0);
        listing_link = NULL;
    }
}
