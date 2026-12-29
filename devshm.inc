/* SPDX-License-Identifier: GPL-2.0-only */
/* Named POSIX shared memory for native applications. Linux shm_open()
 * is an openat under /dev/shm. Each name holds one pin separately from
 * file descriptions and mappings. The immutable internal fd name stays
 * unique until the last pin goes away, including after unlink/recreate. */
#define PSHM "/dev/shm"
_Static_assert(COUNT(table->names) == SHM_COUNT, "one key per shared object");

/* Reserve precisely the generated names in each profile. Do this AFTER
 * normal path and mount resolution so directory fds, guest links, /proc
 * and the backing directory all select the same object. Like m_ram, use
 * a non-absolute internal name: it cannot be a Home link or rename operand,
 * and /dev/shm with the same basename is an independent ordinary file. */
#define XAUTH_NODE '\002'
#define XAUTH_LEAF ".Xauthority-"

static int xauth_path(char *path)
{
    const char *leaf;
    if (!strncmp(path, DESKTOP_RUN_STORE "/" XAUTH_LEAF, sizeof(DESKTOP_RUN_STORE "/" XAUTH_LEAF) - 1))
        leaf = path + sizeof DESKTOP_RUN_STORE;
    else if (!strncmp(path, STEAM_RUN_STORE "/" XAUTH_LEAF, sizeof(STEAM_RUN_STORE "/" XAUTH_LEAF) - 1))
        leaf = path + sizeof STEAM_RUN_STORE;
    else if (!strncmp(path, GAME_RUN_STORE "/" XAUTH_LEAF, sizeof(GAME_RUN_STORE "/" XAUTH_LEAF) - 1))
        leaf = path + sizeof GAME_RUN_STORE;
    else return 0;
    const char *nonce = leaf + sizeof XAUTH_LEAF - 1;
    if (strlen(nonce) != 32) return 0;
    for (unsigned i = 0; i < 32; ++i)
        if (!strchr("0123456789abcdef", nonce[i])) return 0;
    if (process_uid() != DESKTOP_UID || !process_private_tmp() || !beneath(path, profile_run()))
        return -EACCES;
    /* Never adopt an existing file or hide a legacy link under a new key. */
    if (home_ino(path) != -ENOENT || guest_link_find(path) || fifo_find(path) || bound_name(path))
        return -EACCES;
    memmove(path + 1, leaf, strlen(leaf) + 1);
    path[0] = XAUTH_NODE;
    return 0;
}

static int posix_child(const char *p)
{
    return *p == XAUTH_NODE || !strncmp(p, PSHM "/", sizeof(PSHM));
}

static const char *posix_leaf(const char *p)
{
    return p + (*p == XAUTH_NODE ? 1 : sizeof(PSHM));
}

static int posix_lookup(const char *p)
{
    if (!posix_child(p)) return -ENOENT;
    const char *leaf = posix_leaf(p);
    if (!*leaf || strchr(leaf, '/')) return -ENOENT;
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        struct posix_key *n = &table->names[i];
        if (n->name[0] && EQ(n->name, leaf)) {
            if ((n->uid >= STEAM_IPC_OWNER || process_domain()) &&
                n->uid != process_ipc_owner()) continue;
            if (!!ipc->shared[i].xauth_owner != (*p == XAUTH_NODE)) continue;
            if (*p == XAUTH_NODE && n->ino != current.xauth) return -EACCES;
            return n->uid == process_ipc_owner() ? (int)i : -EACCES;
        }
    }
    return -ENOENT;
}

static struct posix_key *posix_key(const char *path)
{
    if (posix_child(path)) {
        int id = posix_lookup(path);
        if (id >= 0) return &table->names[id];
    } else if (!strncmp(path, "pshm:[", 6)) {
        const struct file *f = internal_file(path);
        if (f && f->kind == SHM_NODE) return &table->names[f->shm];
    }
    return NULL;
}

static int posix_open(const char *p, unsigned flags, unsigned mode, int fd, struct file *f)
{
    if (!runtime_has_nx()) return -EOPNOTSUPP;
    if (flags & PATH_ONLY) return -EOPNOTSUPP;
    if (flags & DIRECTORY) return -ENOTDIR;
    if ((flags & 3) == 3 || ((flags & TRUNC) && !(flags & 3))) return -EINVAL;
    int id = posix_lookup(p);
    if (id == -ENOENT && (flags & CREATE)) {
        const char *leaf = posix_leaf(p);
        if (*p == XAUTH_NODE) {
            unsigned required = 1 | EXCL | CLOEXEC | NOFOLLOW;
            if (current.xauth || process_mntns() ||
                (flags & (3 | EXCL | CLOEXEC | NOFOLLOW | TRUNC | APPEND)) != required ||
                (mode & ~runtime_umask() & 07777) != 0600) return -EACCES;
        }
        if (!*leaf || strchr(leaf, '/') || strlen(leaf) > 255) return -EINVAL;
        for (id = 0; id < SHM_COUNT; ++id)
            if (!ipc->shared[id].open && !ipc->shared[id].maps) break;
        if (id == SHM_COUNT) return -ENOSPC;
        struct posix_key *n = &table->names[id];
        n->uid = process_ipc_owner();
        n->mode = mode & ~runtime_umask() & 0666;
        n->ino = ++next_generation;
        strcpy(n->name, leaf);
        ipc->shared[id] = (struct shared_file){ .open = 1, .seals = 1 | F_SEAL_EXEC,
                                              .ipc_uid = n->uid };
        if (*p == XAUTH_NODE) {
            ipc->shared[id].xauth_owner = generation[active_slot];
            current.xauth = n->ino;
        }
    } else {
        if (id < 0) return id;
        if ((flags & (CREATE | EXCL)) == (CREATE | EXCL)) return -EEXIST;
        if (*p == XAUTH_NODE && ((flags & (3 | CREATE | TRUNC | APPEND)) ||
            !(ipc->shared[id].seals & 8))) return -EACCES;
        unsigned bits = table->names[id].mode;
        if (((flags & 3) != 1 && !(bits & 0400)) ||
            ((flags & 3) && !(bits & 0200))) return -EACCES;
    }
    struct file object = { .kind = SHM_NODE, .refs = 1, .shm = id,
        .flags = flags & ~(CREATE | EXCL | TRUNC | CLOEXEC) };
    if (flags & TRUNC) TRY(shm_resize(&object, 0));
    strcpy(object.path, "pshm:[");
    strcpy(proc_number(object.path + 6, id), "]");
    *f = object;
    ++ipc->shared[id].open;
    current.fd[fd] = (struct descriptor){f, !!(flags & CLOEXEC)};
    return fd;
}

static void posix_forget(unsigned id)
{
    struct shared_file *m = &ipc->shared[id];
    if (m->xauth_owner) {
        /* No shared mappings, at most one page. Retained descriptors
         * become empty, immutable and still ineligible for SCM_RIGHTS. */
        if (m->length) memset((void *)shm_address(id), 0, SHM_PAGE);
        m->length = 0;
        m->seals |= 2 | 4 | 8;
        current.xauth = 0;
    }
    /* Never leave the Xauthority nonce in a recycled name slot. Keep
     * the inode metadata for fstat on descriptions that are still open. */
    memset(table->names[id].name, 0, sizeof table->names[id].name);
    --m->open;
}

static int posix_unlink(const char *path)
{
    int id = posix_lookup(path);
    if (id < 0) return id;
    if (*path == XAUTH_NODE && (process_mntns() ||
        ipc->shared[id].xauth_owner != generation[active_slot])) return -EACCES;
    posix_forget(id);
    return 0;
}

/* Called even after SIGKILL and on desktop identity changes. A child
 * inherits only the inode grant, never ownership of the name. A later
 * launch in the same process gets a fresh grant even if it reuses a name. */
static void xauth_exit(void)
{
    if (!current.xauth) return;
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        struct posix_key *n = &table->names[i];
        if (n->name[0] && n->ino == current.xauth &&
            ipc->shared[i].xauth_owner == generation[active_slot]) {
            posix_forget(i);
            break;
        }
    }
    current.xauth = 0;
}
