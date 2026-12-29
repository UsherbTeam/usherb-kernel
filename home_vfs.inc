/* SPDX-License-Identifier: GPL-2.0-only */
/* VFS name transitions are serialized with all file and task operations.
   Never redirect an existing handle to a different file on replacement. */
static int socket_below(const char *path)
{
    /* A pathname binding survives close(2) until unlink(2). It is not
       listed by the on-disk backend when checking directory emptiness. */
    for (unsigned i = 0; i < NSOCK; ++i)
        if (ipc->bindings[i].path[0] && beneath(ipc->bindings[i].path, path)) return 1;
    return 0;
}

static int home_busy(const char *path, unsigned *open_dirs)
{
    if (m_busy(path) || fifo_below(path) || guest_link_below(path) || home_map_busy(path)) return 1;
    for (unsigned i = 0; i < NOPEN; ++i) {
        const struct file *f = &files[i];
        if (!f->refs || !beneath(f->path, path)) continue;
        if (!open_dirs || f->kind != DIR_NODE || !EQ(f->path, path)) return 1;
        ++*open_dirs;
    }
    if (open_dirs && socket_below(path)) return 1;
    for (unsigned i = 0; i < VFS_SLOTS; ++i) {
        const struct context *ctx = &contexts[i];
        if (!ctx->cwd[0]) continue;
        if (beneath(ctx->cwd_alias[0] ? ctx->cwd_alias : ctx->cwd, path)) return 1;
    }
    return 0;
}

/* A pinned executable is a verified snapshot, not an open disk handle.
   Let the updater replace it, but never let a stale proc link resolve
   to the replacement or to another object reusing that inode. */
static void forget_exec_name(const char *path)
{
    if (!m_active) return;
    for (unsigned i = 0; i < VFS_SLOTS; ++i) {
        struct context *ctx = &contexts[i];
        const char *program = ctx->exe_mount ? process_exec_path_at(i) : NULL;
        if (program && beneath(program, path)) ctx->exe_mount = 0;
    }
}

static int home_remove(const char *path, int directory)
{
    unsigned opens = 0;
    if (home_busy(path, directory ? &opens : NULL)) return -EBUSY;
    if (opens) {
        /* Like Linux v6.12 fs/namei.c:vfs_rmdir, disconnect the name
           from all live handles. Only change them after a successful
           commit, including the disk's own emptiness and root checks. */
        int ino = home_ino(path);
        if (ino < 0) return ino;
        unsigned mode = home_mode(ino), owner = desktop_tree(path) ? DESKTOP_UID : 0;
        TRY(home_detach_dir(path, ino, opens));
        for (unsigned i = 0; i < NOPEN; ++i) {
            struct file *f = &files[i];
            if (!f->refs || f->kind != DIR_NODE || !EQ(f->path, path)) continue;
            f->removed_ino = ino;
            f->removed_mode = mode;
            f->removed_uid = owner;
            /* No absolute path remains for lookup, rename, SCM_RIGHTS or
               metadata updates. Never expose a hidden bind source in proc. */
            strcpy(f->path, "dir:[");
            strcpy(proc_number(f->path + 5, ino), "] (deleted)");
        }
    } else {
        TRY(home_unlink(path, directory));
    }
    forget_exec_name(path);
    notify_deleted(path, directory, 0);
    return 0;
}

static void home_update_name(char *path, const char *old, const char *dest)
{
    if (!beneath(path, old)) return;
    size_t before = strlen(old), after = strlen(dest);
    memmove(path + after, path + before, strlen(path + before) + 1);
    memcpy(path, dest, after);
}

static int home_hardlink(long nr, unsigned long a, unsigned long b, unsigned long c,
                         unsigned long d, unsigned long flags)
{
    if (nr == 86) flags = 0;
    if (flags & ~0x400UL) return -EINVAL; /* AT_SYMLINK_FOLLOW only */
    char src[PATH], dst[PATH];
    TRY(user_path(nr == 86 ? CWD : (int)a, nr == 86 ? a : b, 0,
                  src, flags ? 0 : RES_NOFOLLOW));
    TRY(user_path(nr == 86 ? CWD : (int)c, nr == 86 ? b : d, 0, dst, RES_ENTRY));
    if (!home_extended()) return -EOPNOTSUPP;
    if (!home_path(src) || !home_path(dst)) return -18;
    if (!may_change(src) || !may_change(dst)) return -EACCES;
    const char *root = guest_link_root(src);
    if (!root || !beneath(dst, root)) return -18;
    size_t bytes;
    int type = inspect(src, &bytes);
    if (type < 0) return type;
    if (type != FILE_NODE) return -EPERM;
    type = inspect(dst, &bytes);
    if (type != -ENOENT) return type < 0 ? type : -EEXIST;
    int map = home_mapping(home_ino(src));
    if (map >= 0 && ipc->shared[map].writer) return -EBUSY;
    TRY(home_link(src, dst));
    notify_created(dst, 0);
    notify_event(src, IN_ATTRIB, 0, 0);
    return 0;
}

static int home_move(long nr, unsigned long a, unsigned long b, unsigned long c,
                     unsigned long d, unsigned long e)
{
    char old[PATH], dest[PATH];
    if (nr == 316 && (e & ~1UL)) return -EOPNOTSUPP;
    unsigned src_id, dst_id;
    TRY(user_path_view(nr == 82 ? CWD : (int)a, nr == 82 ? a : b, 0, old, RES_ENTRY, &src_id));
    const struct m_entry *from = m_ram(old) ? m_last : NULL;
    TRY(user_path_view(nr == 82 ? CWD : (int)c, nr == 82 ? b : d, 0, dest, RES_ENTRY, &dst_id));
    if (from || m_ram(dest)) return m_rename(old, from, dest, nr == 316 && e);
    /* Both operands must independently authorize a mutation of this
       exact user bind. No crossing a mount boundary, even between
       aliases of the same backing directory. */
    TRY(m_home_change(src_id, old, 0));
    TRY(m_home_change(dst_id, dest, 0));
    if (src_id != dst_id) return -18;
    /* Open files follow a rename. Keep their ownership domain stable. */
    if (m_busy(old) || fifo_below(old) || fifo_below(dest) ||
        guest_link_below(old) || guest_link_below(dest)) return -EBUSY;
    if (desktop_tree(old) != desktop_tree(dest)) return -18;
    if (!home_path(old) || !home_path(dest)) return -18; /* EXDEV */
    size_t length;
    int type = home_stat(old, &length);
    if (type < 0) return type;
    if (process_mntns() && type != FILE_NODE) return -EOPNOTSUPP;
    if (nr == 316 && e && home_stat(dest, &length) >= 0) return -EEXIST;
    if (EQ(old, dest) || home_ino(old) == home_ino(dest)) return 0;
    /* home_rename also rejects moving linked subtrees across ownership domains. */
    if (bound_name(dest) || home_busy(dest, NULL)) return -EBUSY;
    if (socket_below(old) || socket_below(dest)) return -EBUSY;
    /* A private cwd with a different logical name cannot follow a
       rename of its backing directory or any of that directory's parents. */
    if (m_active)
        for (unsigned i = 0; i < VFS_SLOTS; ++i)
            if (contexts[i].cwd_alias[0] && beneath(contexts[i].cwd_alias, old)) return -EBUSY;
    /* The disk checks the new length of every descendant before committing. */
    TRY(home_rename(old, dest));
    forget_exec_name(old);
    forget_exec_name(dest);
    notify_moved(old, dest, type);
    for (unsigned i = 0; i < NOPEN; ++i)
        if (files[i].refs && (files[i].kind == FILE_NODE || files[i].kind == DIR_NODE ||
                              files[i].kind == LINK_NODE))
            home_update_name(files[i].path, old, dest);
    for (unsigned i = 0; i < VFS_SLOTS; ++i)
        if (!contexts[i].cwd_alias[0]) home_update_name(contexts[i].cwd, old, dest);
    return 0;
}

/* x86-64 statfs, i386 statfs and i386 statfs64 have different layouts.
 * Keep block counts in filesystem units until user space multiplies by
 * f_bsize, even when the number of free bytes exceeds UINT32_MAX. */
static int home_stats(int by_fd, unsigned long source, unsigned long dst, int width)
{
    char path[PATH];
    int removed = 0;
    unsigned mount_flags = 0;
    struct file *file = NULL;
    if (by_fd) {
        file = get((int)source);
        if (!file) return -EBADF;
        removed = removed_dir(file);
        strcpy(path, file->path);
        if (file->mnt_serial && process_mntns()) {
            const struct m_entry *e = m_from_fd(file);
            if (e) mount_flags = e->flags;
        }
    } else {
        TRY(user_path(CWD, source, 0, path, 0));
        if (process_mntns() && !current.empty_root && m_last) mount_flags = m_last->flags;
    }
    unsigned long result[15] = {0};
    if (removed || home_path(path)) {
        unsigned long bytes;
        if (!removed) TRY(home_stat(path, &bytes));
        unsigned long block_size = home_block_size();
        result[0] = 0x55534842;
        result[1] = result[9] = block_size;
        result[2] = 64512;
        result[3] = result[4] = home_free() / block_size;
        result[5] = home_capacity();
        result[6] = home_free_inodes();
        result[7] = 8;
        result[10] = 0x26;
    } else {
        /* Only report a backing filesystem for a reachable object.
           A directory opened through /proc/self/root resolves to / here. */
        /* An anonymous fd can be the last reference after unlink.
           Its backing type is intrinsic and does not require /proc or
           a path lookup in the caller's current mount namespace. */
        struct linux_stat st = {0};
        if (file && file->kind == SHM_NODE) st.dev = 5;
        else if (file && (file->kind == SOCKET_NODE || file->kind == INET_NODE)) st.dev = 6;
        else if (file && file->kind == PIPE_NODE && !fifo_meta(file->pipe)->ino) st.dev = 2;
        else if (file && (file->kind == INOTIFY_NODE || file->kind == SIGNAL_NODE ||
                          file->kind == EVENT_NODE || file->kind == EPOLL_NODE)) st.dev = 7;
        else if (file && file->kind == NS_NODE) st.dev = 9;
        else TRY(file_info(path, &st, 0));
        if (st.dev == 1) {
            TRY(status(fs_space(&result[2], &result[3], &result[5], &result[6])));
            result[0] = 0xef53; /* EXT2_SUPER_MAGIC */
            result[1] = result[9] = 1024;
            result[4] = result[3]; /* mkfs.sh reserves no blocks */
            result[10] = 0x20;
        } else if (st.dev == 4) {
            result[0] = 0x55534850; /* Usherb package volume */
            result[1] = result[9] = 4096;
            pkg_native_space(&result[2], &result[5]);
            result[10] = 0x27; /* RDONLY | NOSUID | NODEV | VALID */
        } else if (st.dev == 2 || st.dev == 6 || st.dev == 7 || st.dev == 9) {
            /* Linux include/uapi/linux/magic.h. These anonymous
               filesystems don't expose a storage allocation quota. */
            result[0] = st.dev == 2 ? 0x50495045 : st.dev == 6 ? 0x534f434b :
                        st.dev == 7 ? 0x09041934 : 0x6e736673;
            result[1] = result[9] = 4096;
            result[10] = 0x2e;
        } else if (st.dev == 5) {
            result[0] = 0x01021994; /* TMPFS_MAGIC */
            result[1] = result[9] = SHM_PAGE;
            result[2] = result[3] = SHM_PAGES;
            result[5] = result[6] = SHM_COUNT;
            for (unsigned i = 0; i < SHM_COUNT; ++i) {
                struct shared_file *m = &ipc->shared[i];
                if (!m->open && !m->maps) continue;
                result[3] -= shm_pages(m->length);
                --result[6];
            }
            result[4] = result[3];
            result[10] = 0x26;
            if (EQ(path, PSHM) || posix_key(path) || memfd_noexec(file)) result[10] |= 8;
        } else if (st.dev == 10 && m_ram(path)) {
            result[0] = 0x01021994;
            result[1] = result[9] = 4096;
            struct m_store *store = m_backing(path);
            if (!store) return -ENOENT;
            result[2] = result[3] = result[5] = M_NODES;
            for (unsigned i = 0; i < M_NODES; ++i)
                if (store->nodes[i].name[0]) --result[3];
            result[4] = result[6] = result[3];
            result[10] = 0x2e;
        } else if (st.dev == SYSFS_DEV && sysfs_tree(path)) {
            result[0] = 0x62656572; /* SYSFS_MAGIC, Linux include/uapi/linux/magic.h */
            result[1] = result[9] = 4096;
            result[10] = 0x2f; /* read-only, nosuid, nodev, noexec, valid */
        } else if (proc_tree(path) && st.dev == 3) {
            result[0] = 0x9fa0; /* PROC_SUPER_MAGIC */
            result[1] = result[9] = 4096;
            result[10] = 0x2e;
        } else return -EOPNOTSUPP;
        result[7] = st.dev;
    }
    /* Bind flags belong to the view, not the underlying inode. A
       restrict-only remount is immediately visible to an existing fd. */
    result[10] |= mount_flags & (M_RO | M_NOSUID | M_NODEV | M_NOEXEC);
    result[8] = 255;
    if (width) {
        /* f_type, f_bsize, five counters, two-word fsid, f_namelen,
         * f_frsize, f_flags, four spare words. */
        uint32_t compat[21] = { result[0], result[1] };
        unsigned n = 2;
        for (unsigned i = 2; i < 7; ++i) {
            compat[n++] = result[i];
            if (width == 64) compat[n++] = result[i] >> 32;
        }
        compat[n++] = result[7];
        compat[n++] = result[7] >> 32;
        for (unsigned i = 8; i <= 10; ++i) compat[n++] = result[i];
        size_t length = (n + 4) * sizeof compat[0];
        if (!user_writable(dst, length)) return -EFAULT;
        memcpy((void *)dst, compat, length);
    } else {
        if (!user_writable(dst, sizeof result)) return -EFAULT;
        memcpy((void *)dst, result, sizeof result);
    }
    return 0;
}

long vfs_compat_statfs(unsigned nr, unsigned long a, unsigned long b, unsigned long c)
{
    if (nr == 99 || nr == 100) return home_stats(nr == 100, a, b, 32);
    if (b != 84) return -EINVAL; /* sizeof(struct compat_statfs64) */
    return home_stats(nr == 269, a, c, 64);
}

/* Adapted from Linux v6.12 fs/utimes.c, GPL-2.0
 * https://github.com/torvalds/linux/blob/v6.12/fs/utimes.c
 * Both ABIs share the same validation, OMIT semantics and Home update.
 * No 32-bit conversion is performed on the i386 time64 seconds field. */
enum { UTIME_NOW = (1L << 30) - 1, UTIME_OMIT = (1L << 30) - 2 };

static int nsec_valid(long nsec)
{
    if (nsec == UTIME_OMIT || nsec == UTIME_NOW) return 1;
    return nsec >= 0 && nsec <= 999999999;
}

static long file_utimes(unsigned nr, unsigned long a, unsigned long b, unsigned long c,
                        unsigned long d, int compat)
{
    int at = nr == 132 || nr == 235 ? CWD : (int)a;
    unsigned long path_arg = nr == 132 || nr == 235 ? a : b;
    unsigned long times = nr == 132 || nr == 235 ? b : c;
    unsigned flags = nr == 280 ? d : 0;
    unsigned long result[4] = {0, UTIME_NOW, 0, UTIME_NOW};
    if (times) {
        long raw[4] = {0};
        unsigned n = nr == 132 ? 2 : 4;
        if (compat == 32) {
            int32_t small[4];
            if (!user_ok(times, n * 4)) return -EFAULT;
            memcpy(small, (void *)times, n * 4);
            for (unsigned i = 0; i < n; ++i) raw[i] = small[i];
        } else {
            if (!user_ok(times, n * 8)) return -EFAULT;
            memcpy(raw, (void *)times, n * 8);
        }
        for (unsigned i = 0; i < 2; ++i) {
            long sec = nr == 132 ? raw[i] : raw[2 * i];
            long ns = nr == 132 ? 0 : raw[2 * i + 1];
            if (compat == 64) ns = (int32_t)ns;
            if (nr == 235 || nr == 261) {
                if (ns < 0 || ns >= 1000000) return -EINVAL;
                ns *= 1000;
            }
            if (!nsec_valid(ns)) return -EINVAL;
            result[i * 2] = sec;
            result[i * 2 + 1] = ns;
        }
        if (result[1] == UTIME_OMIT && result[3] == UTIME_OMIT) return 0;
    }
    if (flags & ~(EMPTY_PATH | 0x100u)) return -EINVAL;
    if (!path_arg && at != CWD) {
        if (flags) return -EINVAL;
        flags = EMPTY_PATH;
    }
    char path[PATH];
    unsigned direct;
    TRY(user_path_view(at, path_arg, flags, path, 0, &direct));
    if ((flags & EMPTY_PATH) && at != CWD && (!path_arg || !*(const char *)path_arg)) {
        struct file *f = get(at);
        if (!f || (f->flags & PATH_ONLY)) return -EBADF;
        TRY(m_home_fd_write(f));
    } else TRY(m_home_change(direct, path, 0));
    if (!home_path(path)) return -EROFS;
    unsigned mask = 0;
    unsigned long now = 0;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned long ns = result[i * 2 + 1];
        if (ns == UTIME_OMIT) continue;
        if (ns == UTIME_NOW) {
            if (!now) now = runtime_realtime_ms();
            if (!now) return -EIO;
            result[i * 2] = now / 1000;
            result[i * 2 + 1] = now % 1000 * 1000000;
        }
        mask |= 1u << i;
    }
    return notify_change(path, IN_ATTRIB, home_utimes(path, result, mask));
}

long vfs_compat_utimes(unsigned nr, unsigned long a, unsigned long b,
                       unsigned long c, unsigned long d)
{
    switch (nr) {
    case 30: return file_utimes(132, a, b, 0, 0, 32);
    case 271: return file_utimes(235, a, b, 0, 0, 32);
    case 299: return file_utimes(261, a, b, c, 0, 32);
    case 320: case 412: return file_utimes(280, a, b, c, d, nr == 412 ? 64 : 32);
    default: return -ENOSYS;
    }
}

/* Adapted from Linux v6.12 fs/open.c, vfs_fallocate, GPL-2.0-only
 * Copyright (C) 1991, 1992  Linus Torvalds
 * https://github.com/torvalds/linux/blob/v6.12/fs/open.c
 * Only ordinary space reservation is supported on Home. */
static long file_allocate(struct file *file, unsigned mode, long offset, long len)
{
    if (offset < 0 || len <= 0) return -EINVAL;
    if (mode) return -EOPNOTSUPP;
    if (!(file->flags & 3)) return -EBADF;
    TRY(m_home_fd_write(file));
    if (len > INT64_MAX - offset) return -EFBIG;
    TRY(home_allocate(file->path, offset, len));
    return notify_change(file->path, IN_MODIFY, home_grown(file->path));
}

/* POSIX process locks. An open home file cannot be unlinked or replaced
   while referenced. Its inode is preserved across rename. */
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

static long record_lock_op(struct file *file, int cmd, struct linux_flock *value)
{
    struct linux_flock l = *value;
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
        l.pid = process_local_pid(conflict->pid);
        l.whence = 0;
        l.start = conflict->first;
        l.length = conflict->end == infinity ? 0 : (long)(conflict->end - conflict->first);
    }
    *value = l;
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
    TRY(record_lock_op(file, cmd, &l));
    if (cmd == GETLK) memcpy((void *)arg, &l, sizeof l);
    return 0;
}

/* Adapted from Linux v6.12 fs/fcntl.c, GPL-2.0
 * Copyright (C) 1991, 1992  Linus Torvalds
 * https://github.com/torvalds/linux/blob/v6.12/fs/fcntl.c
 * Linux i386 flock and flock64 use 4-byte alignment. The syscall number
 * alone does not determine the wire layout. fcntl64 accepts both. */
struct flock32 {
    int16_t type, whence;
    int32_t start, length, pid;
};
struct flock64_32 {
    int16_t type, whence;
    int64_t start, length;
    int32_t pid;
} __attribute__((packed, aligned(4)));
_Static_assert(sizeof(struct flock32) == 16 && sizeof(struct flock64_32) == 24,
               "i386 lock layout");

long vfs_compat_lock(int fd, unsigned cmd, unsigned long arg)
{
    struct file *file = get(fd);
    if (!file) return -EBADF;
    if (file->kind != FILE_NODE || !home_path(file->path)) return -EOPNOTSUPP;
    int wide = cmd >= 12 && cmd <= 14;
    if (wide) cmd -= 12 - GETLK;
    if (cmd < GETLK || cmd > SETLKW) return -EINVAL;
    size_t size = wide ? sizeof(struct flock64_32) : sizeof(struct flock32);
    if (!user_ok(arg, size) || (cmd == GETLK && !user_writable(arg, size))) return -EFAULT;
    struct linux_flock l;
    if (wide) {
        struct flock64_32 fl;
        memcpy(&fl, (const void *)arg, sizeof fl);
        l = (struct linux_flock){fl.type, fl.whence, 0, fl.start, fl.length, fl.pid, 0};
    } else {
        struct flock32 fl;
        memcpy(&fl, (const void *)arg, sizeof fl);
        l = (struct linux_flock){fl.type, fl.whence, 0, fl.start, fl.length, fl.pid, 0};
    }
    TRY(record_lock_op(file, cmd, &l));
    if (cmd != GETLK) return 0;
    if (wide) {
        struct flock64_32 fl = {l.type, l.whence, l.start, l.length, l.pid};
        memcpy((void *)arg, &fl, sizeof fl);
    } else {
        /* fixup_compat_flock: the start must fit. Saturate long ranges. */
        if (l.start > INT32_MAX) return -EOVERFLOW;
        if (l.length > INT32_MAX) l.length = INT32_MAX;
        struct flock32 fl = {l.type, l.whence, l.start, l.length, l.pid};
        memcpy((void *)arg, &fl, sizeof fl);
    }
    return 0;
}
