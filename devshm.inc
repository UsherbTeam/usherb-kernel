/* SPDX-License-Identifier: GPL-2.0-only */
/* Named POSIX shared memory for native applications. Linux shm_open()
 * is an openat under /dev/shm. Each name holds one pin separately from
 * file descriptions and mappings. The immutable internal fd name stays
 * unique until the last pin goes away, including after unlink/recreate. */
#define PSHM "/dev/shm"
_Static_assert(COUNT(table->names) == SHM_COUNT, "one key per shared object");

static int posix_child(const char *p)
{
    return !strncmp(p, PSHM "/", sizeof(PSHM));
}

static int posix_lookup(const char *p)
{
    if (!posix_child(p)) return -ENOENT;
    const char *leaf = p + sizeof(PSHM);
    if (!*leaf || strchr(leaf, '/')) return -ENOENT;
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        struct posix_key *n = &table->names[i];
        if (n->name[0] && EQ(n->name, leaf)) {
            if ((n->uid == STEAM_IPC_OWNER) != process_steam()) continue;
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
        const char *leaf = p + sizeof(PSHM);
        if (!*leaf || strchr(leaf, '/') || strlen(leaf) > 255) return -EINVAL;
        for (id = 0; id < SHM_COUNT; ++id)
            if (!ipc->shared[id].open && !ipc->shared[id].maps) break;
        if (id == SHM_COUNT) return -ENOSPC;
        struct posix_key *n = &table->names[id];
        n->uid = process_ipc_owner();
        n->mode = mode & ~runtime_umask() & 0666;
        n->ino = ++next_generation;
        strcpy(n->name, leaf);
        ipc->shared[id] = (struct shared_file){ .open = 1, .seals = 1 | F_SEAL_EXEC };
    } else {
        if (id < 0) return id;
        if ((flags & (CREATE | EXCL)) == (CREATE | EXCL)) return -EEXIST;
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

static int posix_unlink(const char *path)
{
    int id = posix_lookup(path);
    if (id < 0) return id;
    table->names[id].name[0] = 0;
    --ipc->shared[id].open;
    return 0;
}
