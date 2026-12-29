/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c only for Native. M3 links are Home inodes. On older
 * volumes keep using the supervisor table, preserving their disk format.
 * Only the desktop UID may follow guest links, including after a reboot.
 * VFS calls are serialized. A disk result is borrowed until next lookup. */
static struct guest_link disk_link;
static struct guest_link *guest_link_find(const char *p)
{
    if (*p != '/' || (p[1] != 't' && p[1] != 'h')) return NULL;
    if (home_extended()) {
        int id = home_readlink(p, disk_link.target);
        if (!id) return NULL;
        disk_link.ino = id > 0 ? (uint32_t)id : 0;
        return &disk_link;
    }
    for (unsigned i = 0; i < COUNT(table->links); ++i)
        if (table->links[i].path[0] && EQ(table->links[i].path, p)) return &table->links[i];
    return NULL;
}

static int guest_link_below(const char *dir)
{
    /* Disk links already participate in home_rename and home_unlink. */
    if (home_extended()) return 0;
    for (unsigned i = 0; i < COUNT(table->links); ++i)
        if (table->links[i].path[0] && beneath(table->links[i].path, dir)) return 1;
    return 0;
}

static const char *guest_link_root(const char *target)
{
    if (beneath(target, profile_home())) return profile_home();
    if (beneath(target, profile_tmp())) return profile_tmp();
    return NULL;
}

static const char *m_session_target(const char *path, const char *target);

static int guest_link_create(const char *path, unsigned long src, int at_dir, const char *scope)
{
    if (process_uid() != DESKTOP_UID || (!scope && !may_change(path))) return -EACCES;
    if (!user_str(src, PATH)) return -EFAULT;
    const char *target = (const char *)src;
    if (!*target) return -ENOENT;
    int absolute = *target == '/';
    const char *root = guest_link_root(absolute ? target : path);
    const char *session = NULL;
    if (scope) {
        /* A direct, identity-mapped profile may refer to a socket name in
           its own session. Other links must stay inside the source bind. */
        if (!home_extended() || !beneath(path, scope)) return -EACCES;
        if (absolute && !beneath(target, scope)) {
            session = m_session_target(path, target);
            if (!session) return -EACCES;
        }
        if (!session && !root) return -EACCES;
        root = session ? session : scope;
    }
    /* Package trees created with symlinkat(dirfd, leaf) may contain
     * absolute links into their future container. Store the literal
     * text in M3 only. Outside a pivoted private tree guest_link_expand
     * continues to refuse those links, even after a rename/reboot. */
    if (!root && absolute && at_dir && home_extended() && beneath(path, profile_home()))
        root = "/";
    else if (!root || (!session && !desktop_tree(root))) return -EACCES;
    /* Check lexical confinement now, and actual confinement after each
     * substitution during lookup. Preserve the original text for readlink.
     * A missing target is legal. No traversal of other links on creation. */
    unsigned depth = 0;
    const char *p = target;
    if (absolute) p += strlen(root);
    else {
        /* Count directories between root and the link's parent. */
        const char *part = path + strlen(root);
        if (*part != '/') return -EACCES;
        while (*++part) if (*part == '/') ++depth;
    }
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
    if (home_extended()) return home_symlink(path, target);
    for (unsigned i = 0; i < COUNT(table->links); ++i) {
        struct guest_link *link = &table->links[i];
        if (link->path[0]) continue;
        strcpy(link->path, path);
        strcpy(link->target, target);
        link->ipc_uid = process_ipc_owner();
        link->ino = 0x10000000u | (++next_generation & 0x0fffffffu);
        return 0;
    }
    return -ENOSPC;
}

/* Linux v6.12 include/linux/namei.h (GPL-2.0) */
#define MAXSYMLINKS 40

/* Start a relative target at the link's parent, even after rename.
 * Never normalize a ".." ahead of a nested link substitution. */
static int guest_link_expand(const struct guest_link *link, char *scratch,
                             const char **rest, char *out, size_t *used)
{
    const char *suffix = link->target;
    if (*suffix == '/') {
        const char *root = guest_link_root(suffix);
        if (!root || !desktop_tree(root)) return -EACCES;
        *used = strlen(root);
        suffix += *used;
        strcpy(out, root);
    } else {
        while (*used > 1 && out[*used - 1] != '/') --*used;
        if (*used > 1) --*used;
        out[*used] = 0;
        if (!desktop_tree(out)) return -EACCES;
    }
    size_t n = strlen(suffix), m = strlen(*rest);
    if (*used + n + m >= PATH) return -ENAMETOOLONG;
    memmove(scratch + n, *rest, m + 1);
    memcpy(scratch, suffix, n);
    *rest = scratch;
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
