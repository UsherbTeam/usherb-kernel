/* SPDX-License-Identifier: GPL-2.0-only */
/* VFS name transitions are serialized with all file and task operations.
   Never redirect an existing handle to a different file on replacement. */
static int beneath(const char *p, const char *prefix)
{
    size_t n = strlen(prefix);
    return !strncmp(p, prefix, n) && (!p[n] || p[n] == '/');
}

static int home_busy(const char *path)
{
    for (unsigned i = 0; i < NOPEN; ++i)
        if (files[i].refs && beneath(files[i].path, path)) return 1;
    for (unsigned i = 0; i < VFS_SLOTS; ++i)
        if (contexts[i].cwd[0] && beneath(contexts[i].cwd, path)) return 1;
    return 0;
}

static int home_remove(const char *path, int directory)
{
    if (home_busy(path)) return -EBUSY;
    return home_unlink(path, directory);
}

static void home_update_name(char *path, const char *old, const char *dest)
{
    if (!beneath(path, old)) return;
    size_t before = strlen(old), after = strlen(dest);
    memmove(path + after, path + before, strlen(path + before) + 1);
    memcpy(path, dest, after);
}

static int home_move(long nr, unsigned long a, unsigned long b, unsigned long c,
                     unsigned long d, unsigned long e)
{
    char old[PATH], dest[PATH];
    if (nr == 316 && (e & ~1UL)) return -EOPNOTSUPP;
    TRY(user_path(nr == 82 ? CWD : (int)a, nr == 82 ? a : b, 0, old, 0));
    TRY(user_path(nr == 82 ? CWD : (int)c, nr == 82 ? b : d, 0, dest, 0));
    if (!home_path(old) || !home_path(dest)) return -18; /* EXDEV */
    size_t length;
    int type = home_stat(old, &length);
    if (type < 0) return type;
    if (nr == 316 && e && home_stat(dest, &length) >= 0) return -EEXIST;
    if (EQ(old, dest)) return 0;
    if (bound_name(dest) || home_busy(dest)) return -EBUSY;
    for (unsigned i = 0; i < NSOCK; ++i)
        if (ipc->bindings[i].owner && beneath(ipc->bindings[i].path, old)) return -EBUSY;
    /* The disk checks the new length of every descendant before committing. */
    TRY(home_rename(old, dest));
    for (unsigned i = 0; i < NOPEN; ++i)
        if (files[i].refs && (files[i].kind == FILE_NODE || files[i].kind == DIR_NODE))
            home_update_name(files[i].path, old, dest);
    for (unsigned i = 0; i < VFS_SLOTS; ++i)
        home_update_name(contexts[i].cwd, old, dest);
    return 0;
}

static int home_stats(const char *path, unsigned long dst)
{
    if (!home_path(path)) return -EOPNOTSUPP;
    unsigned long bytes;
    TRY(home_stat(path, &bytes));
    unsigned long block_size = home_block_size();
    unsigned long avail = home_free() / block_size;
    /* x86-64 statfs. File slots remaining are not maintained as a counter. */
    unsigned long result[15] = {0x55534842, block_size, 64512, avail, avail,
                                9216, ~0UL, 8, 255, block_size, 0x26};
    if (!user_writable(dst, sizeof result)) return -EFAULT;
    memcpy((void *)dst, result, sizeof result);
    return 0;
}

/* Linux x86-64 POSIX process locks. An open home file cannot be unlinked
   or replaced while referenced. Its inode is preserved across rename. */
enum { GETLK = 5, SETLK = 6, SETLKW = 7, RDLCK = 0, WRLCK = 1, UNLCK = 2,
       ENOLCK = 37, EOVERFLOW = 75 };
struct linux_flock {
    int16_t type, whence;
    uint32_t pad;
    long start, length;
    int pid, reserved;
};
_Static_assert(sizeof(struct linux_flock) == 32, "x86-64 flock");

static void close_record_locks(struct file *file)
{
    if (file->kind != FILE_NODE || !home_path(file->path)) return;
    int pid = process_id(), ino = home_ino(file->path);
    for (unsigned i = 0; i < table->nlocks;) {
        struct record_lock *r = &table->locks[i];
        if (r->ino == ino && r->pid == pid) *r = table->locks[--table->nlocks];
        else ++i;
    }
}

static int overlaps(const struct record_lock *a, const struct record_lock *b)
{
    return a->first < b->end && b->first < a->end;
}

static int replace_range(struct record_lock wanted)
{
    /* Existing ranges for one process and inode are disjoint and adjacent
       locks of the same type are merged. Extend to cover both neighbours. */
    for (unsigned i = 0; i < table->nlocks; ++i) {
        const struct record_lock *r = &table->locks[i];
        if (r->ino != wanted.ino || r->pid != wanted.pid || r->type != wanted.type ||
            r->end < wanted.first || wanted.end < r->first) continue;
        if (r->first < wanted.first) wanted.first = r->first;
        if (r->end > wanted.end) wanted.end = r->end;
    }

    unsigned n = 0;
    for (unsigned i = 0; i < table->nlocks; ++i) {
        struct record_lock r = table->locks[i];
        if (r.ino != wanted.ino || r.pid != wanted.pid || !overlaps(&wanted, &r)) {
            table->staged[n++] = r;
            continue;
        }
        if (r.first < wanted.first) {
            table->staged[n] = r;
            table->staged[n++].end = wanted.first;
        }
        if (r.end > wanted.end) {
            table->staged[n] = r;
            table->staged[n++].first = wanted.end;
        }
    }
    if (wanted.type != UNLCK) table->staged[n++] = wanted;
    if (n > NLOCK) return -ENOLCK;
    memcpy(table->locks, table->staged, n * sizeof wanted);
    table->nlocks = n;
    return 0;
}

static long record_lock(struct file *file, int cmd, unsigned long arg)
{
    if (!file) return -EBADF;
    if (file->kind != FILE_NODE || !home_path(file->path)) return -EOPNOTSUPP;
    struct linux_flock l;
    if (!user_ok(arg, sizeof l) || (cmd == GETLK && !user_writable(arg, sizeof l)))
        return -EFAULT;
    memcpy(&l, (const void *)arg, sizeof l);
    if (l.type < RDLCK || l.type > UNLCK || (cmd == GETLK && l.type == UNLCK))
        return -EINVAL;
    if (cmd != GETLK && ((l.type == RDLCK && (file->flags & 3) == 1) ||
                         (l.type == WRLCK && !(file->flags & 3)))) return -EBADF;

    int ino = home_ino(file->path);
    if (ino < 0) return ino;
    unsigned long base = 0;
    if (l.whence == 1) base = file->pos;
    else if (l.whence == 2) {
        TRY(home_stat(file->path, &base));
    } else if (l.whence) return -EINVAL;
    long start;
    if (__builtin_add_overflow((long)base, l.start, &start)) return -EOVERFLOW;
    if (start < 0) return -EINVAL;
    const unsigned long infinity = 1UL << 63;
    struct record_lock wanted = {start, infinity, ino, process_id(), l.type};
    if (l.length < 0) {
        if (start + l.length < 0) return -EINVAL;
        wanted.first = start + l.length;
        wanted.end = start;
    } else if (l.length) {
        wanted.end = (unsigned long)start + l.length;
        if (wanted.end > infinity) return -EOVERFLOW;
    }

    if (l.type == UNLCK) return replace_range(wanted);
    const struct record_lock *conflict = NULL;
    for (unsigned i = 0; i < table->nlocks; ++i) {
        const struct record_lock *r = &table->locks[i];
        if (r->ino != ino || r->pid == wanted.pid || !overlaps(&wanted, r) ||
            (r->type == RDLCK && wanted.type == RDLCK)) continue;
        if (cmd != GETLK) return cmd == SETLKW ? VFS_RETRY : -EAGAIN;
        if (!conflict || r->first < conflict->first) conflict = r;
    }
    if (cmd != GETLK) return replace_range(wanted);
    l.type = UNLCK;
    if (conflict) {
        l.type = conflict->type;
        l.pid = conflict->pid;
        l.whence = 0;
        l.start = conflict->first;
        l.length = conflict->end == infinity ? 0 : (long)(conflict->end - conflict->first);
    }
    memcpy((void *)arg, &l, sizeof l);
    return 0;
}
