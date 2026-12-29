/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c in Native only. Names live until unlink or shutdown,
 * contents until the last close. Anonymous pipes share the same allocator. */
static struct channel *fifo_find(const char *p)
{
    if (*p != '/' || (p[1] != 't' && p[1] != 'h')) return NULL;
    for (unsigned i = 0; i < NPIPE; ++i)
        if (table->fifos[i].path[0] && EQ(table->fifos[i].path, p)) return &ipc->pipes[i];
    return NULL;
}

static struct fifo *fifo_meta(const struct channel *q)
{
    return &table->fifos[q - ipc->pipes];
}

static int fifo_below(const char *dir)
{
    for (unsigned i = 0; i < NPIPE; ++i)
        if (table->fifos[i].path[0] && beneath(table->fifos[i].path, dir)) return 1;
    return 0;
}

/* The mknodat caller checks the exact RW bind before passing the
 * resolved pathname. Re-resolving a backing path here loses that view. */
static int fifo_create(const char *p, unsigned mode)
{
    if ((mode & 0170000u) != 0010000u) return -EOPNOTSUPP;
    if (process_uid() != DESKTOP_UID) return -EACCES;
    size_t unused;
    int type = inspect(p, &unused);
    if (type != -ENOENT) return type < 0 ? type : -EEXIST;
    unsigned slot = NPIPE, used = 0;
    for (unsigned i = 0; i < NPIPE; ++i) {
        struct channel *q = &ipc->pipes[i];
        if (table->fifos[i].ino) ++used;
        else if (!q->readers && !q->writers) slot = i;
    }
    if (slot == NPIPE || used >= 16) return -ENOSPC;
    struct fifo *fifo = &table->fifos[slot];
    ipc->pipes[slot].head = ipc->pipes[slot].length = 0;
    ipc->chunks[slot] = (struct pipe_chunks){ .limit = PIPE_SLOTS };
    *fifo = (struct fifo){ .ino = ++next_generation, .ipc_uid = process_ipc_owner(),
                           .mode = mode & ~runtime_umask() & 0777 };
    strcpy(fifo->path, p);
    return 0;
}

static void fifo_idle(struct channel *q)
{
    if (q->readers || q->writers) return;
    struct fifo *fifo = fifo_meta(q);
    queue_discard(q);
    ipc->chunks[q - ipc->pipes] = (struct pipe_chunks){ .limit = PIPE_SLOTS };
    if (fifo->ino && !fifo->path[0]) memset(fifo, 0, sizeof *fifo);
}

static void fifo_cancel(unsigned slot)
{
    struct fifo_wait *wait = &table->fifo_waits[slot];
    if (!wait->file) return;
    release_file(wait->file);
    wait->file = NULL;
}

static int pipe_end(struct channel *q, unsigned flags);

static int fifo_open(struct channel *q, unsigned flags, unsigned direct, unsigned root)
{
    struct fifo *fifo = fifo_meta(q);
    if (flags & 010000000u) return -EOPNOTSUPP; /* O_PATH */
    unsigned access = flags & 3;
    if (process_uid() != DESKTOP_UID || fifo->ipc_uid != process_ipc_owner() || access == 3 ||
        (access != 1 && !(fifo->mode & 0400)) || (access && !(fifo->mode & 0200)))
        return -EACCES;
    if (access == 1 && !q->readers && (flags & NONBLOCK)) return -6; /* ENXIO */
    int block = !(flags & NONBLOCK) &&
                ((!access && !q->writers) || (access == 1 && !q->readers));
    int fd = pipe_end(q, flags);
    if (fd < 0) return fd;
    struct file *f = get(fd);
    f->mnt_serial = process_mnt_serial();
    f->mnt_id = direct;
    f->home_root = root;
    if (access != 1) ++fifo->readers;
    if (access) ++fifo->writers;
    /* A nonblocking reader opened before any writer sees no initial HUP. */
    f->fifo_epoch = fifo->writers - !!q->writers;
    if (!block) return fd;
    /* Count a waiting endpoint so its peer can open, but do not expose
       a descriptor to sibling threads until the rendezvous succeeds. */
    struct fifo_wait *wait = &table->fifo_waits[process_slot()];
    wait->file = f;
    wait->cloexec = current.fd[fd].cloexec;
    wait->epoch = access ? fifo->readers : fifo->writers;
    current.fd[fd] = (struct descriptor){0};
    return VFS_RETRY;
}

static int fifo_resume(struct fifo_wait *wait)
{
    struct file *f = wait->file;
    struct fifo *fifo = fifo_meta(f->pipe);
    unsigned epoch = (f->flags & 3) ? fifo->readers : fifo->writers;
    if (wait->epoch == epoch) return fifo->path[0] ? VFS_RETRY : -ENOENT;
    int fd = free_fd(0);
    if (fd < 0) return fd;
    current.fd[fd] = (struct descriptor){ f, wait->cloexec };
    wait->file = NULL;
    return fd;
}

static const struct fifo *listing_fifo;
static void fifo_list(const char *dir, void (*emit)(const char *, int))
{
    size_t len = strlen(dir);
    for (unsigned i = 0; i < NPIPE; ++i) {
        const struct fifo *fifo = &table->fifos[i];
        if (strncmp(fifo->path, dir, len) || fifo->path[len] != '/') continue;
        const char *name = fifo->path + len + 1;
        if (strchr(name, '/')) continue;
        listing_fifo = fifo;
        emit(name, 0);
        listing_fifo = NULL;
    }
}
