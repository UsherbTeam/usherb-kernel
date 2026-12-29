/* SPDX-License-Identifier: GPL-2.0-only */
/* Per-identity SysV IPC for Qt's QSharedMemory and QSystemSemaphore.
   Use the same physical extent allocator and map reference counts as memfd.
   A deleted ID cannot refer to a newly created segment in the same slot. */
enum { IPC_NEW = 01000, IPC_ONLY = 02000, IPC_NOWAIT = 04000, SEM_UNDO = 010000 };
enum { SHM_DESTROY = 01000 };
struct segment {
    int id, key, pid, mode, uid, last;
    unsigned long attached, detached, changed;
};
static struct segment segments[SHM_COUNT];
/* Linux v6.12 ipc/shm.c. The key disappears on IPC_RMID. The object
   survives, including ID-based attachment, until its last mapping goes. */
int vfs_is_segment(unsigned slot)
{
    return slot < SHM_COUNT && segments[slot].id != 0;
}

static void segment_detach(unsigned slot)
{
    if (!vfs_is_segment(slot)) return;
    struct segment *s = &segments[slot];
    s->last = process_id();
    s->detached = runtime_realtime_ms() / 1000;
    if ((s->mode & SHM_DESTROY) && !ipc->shared[slot].maps) {
        s->id = 0;
        ipc->shared[slot].open = 0;
    }
}

/* Layouts from Linux v6.12 x86 asm/{shmbuf,sembuf}.h and
   asm-generic/ipcbuf.h. Marshal into zeroed structures of the caller's
   ABI, including reserved words and the split 64-bit time fields. */
struct ipc_perm64 {
    int key;
    uint32_t uid, gid, cuid, cgid, mode;
    uint16_t sequence, pad;
    uint32_t reserved[5];
};
struct ipc_perm32 {
    int key;
    uint32_t uid, gid, cuid, cgid, mode;
    uint16_t sequence, pad;
    uint32_t reserved[2];
};
_Static_assert(sizeof(struct ipc_perm64) == 48 && sizeof(struct ipc_perm32) == 36,
               "IPC_64 permission metadata");

static struct ipc_perm64 ipc_metadata(int id, int key, int uid, int mode)
{
    uid = ipc_linux_uid(uid);
    unsigned owner = process_map_id(uid, 0), group = process_map_id(uid, 1);
    return (struct ipc_perm64){ .key = key, .uid = owner, .gid = group,
        .cuid = owner, .cgid = group, .mode = mode, .sequence = (unsigned)id >> 10 };
}

static long ipc_copy(unsigned long target, const void *data, size_t size)
{
    if (!user_writable(target, size)) return -EFAULT;
    memcpy((void *)target, data, size);
    return 0;
}

static unsigned ipc_sequence;
static int ipc_id(unsigned index)
{
    ipc_sequence = (ipc_sequence % 0x1ffffe) + 1;
    return (int)(ipc_sequence * 1024 + index);
}

static long segment_get(int key, unsigned long bytes, unsigned flags)
{
    if (flags & ~03777u) return -EINVAL;
    int slot = -1;
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        struct shared_file *m = &ipc->shared[i];
        if (key && segments[i].id && segments[i].key == key && segments[i].uid == process_ipc_owner()) {
            if ((flags & (IPC_NEW | IPC_ONLY)) == (IPC_NEW | IPC_ONLY)) return -EEXIST;
            return bytes > m->length ? -EINVAL : segments[i].id;
        }
        if (!m->open && !m->maps && slot < 0) slot = i;
    }
    if (key && !(flags & IPC_NEW)) return -ENOENT;
    if (!bytes || bytes > SHM_MAX) return -EINVAL;
    if (slot < 0) return -ENOSPC;
    struct shared_file *m = &ipc->shared[slot];
    *m = (struct shared_file){ .open = 1, .ipc_uid = process_ipc_owner() };
    struct file f = {.kind = SHM_NODE, .shm = slot, .flags = 2};
    int rc = shm_resize(&f, bytes);
    if (rc) { m->open = 0; return rc; }
    segments[slot] = (struct segment){ .id = ipc_id(slot), .key = key, .pid = process_id(),
        .mode = flags & 0777, .uid = process_ipc_owner(), .changed = runtime_realtime_ms() / 1000 };
    return segments[slot].id;
}

static long segment_op(int nr, int id, unsigned long a, unsigned long b)
{
    int slot = id & 1023;
    if (!id || slot >= SHM_COUNT || segments[slot].id != id) return -EINVAL;
    struct segment *s = &segments[slot];
    if (s->uid != process_ipc_owner()) return -EACCES;
    struct shared_file *m = &ipc->shared[slot];
    if (nr == 30) { /* shmat. Use a private transient descriptor for map_shared. */
        if (a || (b & ~010000UL)) return -EINVAL;
        if (!(s->mode & 0400) || (!(b & 010000) && !(s->mode & 0200))) return -EACCES;
        int fd = free_fd(0);
        if (fd < 0) return fd;
        struct file f = {.kind = SHM_NODE, .shm = slot, .flags = (b & 010000) ? 0u : 2u};
        current.fd[fd].file = &f;
        long rc = runtime_call(9, 0, m->length, (b & 010000) ? 1 : 3, 1, fd, 0);
        current.fd[fd].file = NULL;
        if (rc >= 0) {
            s->last = process_id();
            s->attached = runtime_realtime_ms() / 1000;
        }
        return rc;
    }
    a &= ~0x100UL;
    if (a == 0) {
        if (m->maps) {
            s->key = 0;
            s->mode |= SHM_DESTROY;
        } else {
            s->id = 0;
            m->open = 0;
        }
        return 0;
    }
    if (a != 2) return -EINVAL;
    if (!(s->mode & 0400)) return -EACCES;
    struct ipc_perm64 perm = ipc_metadata(s->id, s->key, s->uid, s->mode);
    if (runtime_is_compat()) {
        struct shm32 {
            struct ipc_perm32 perm;
            uint32_t size, times[6];
            int creator, last;
            uint32_t attachments, reserved[2];
        } info = { .size = m->length, .creator = process_local_pid(s->pid), .last = process_local_pid(s->last), .attachments = m->maps };
        _Static_assert(sizeof(info) == 84 && offsetof(struct shm32, creator) == 64, "i386 shmid64_ds");
        memcpy(&info.perm, &perm, sizeof info.perm);
        unsigned long times[] = {s->attached, s->detached, s->changed};
        memcpy(info.times, times, sizeof times);
        return ipc_copy(b, &info, sizeof info);
    }
    struct shm64 {
        struct ipc_perm64 perm;
        unsigned long size, times[3];
        int creator, last;
        unsigned long attachments, reserved[2];
    } info = { .perm = perm, .size = m->length,
        .times = {s->attached, s->detached, s->changed},
        .creator = process_local_pid(s->pid), .last = process_local_pid(s->last), .attachments = m->maps };
    _Static_assert(sizeof(info) == 112 && offsetof(struct shm64, creator) == 80, "x86-64 shmid_ds");
    return ipc_copy(b, &info, sizeof info);
}

static long sem_get(int key, int n, int flags)
{
    if (n < 0 || n > SEM_MAX || (flags & ~03777)) return -EINVAL;
    int empty = -1;
    for (int i = 0; i < SEM_SETS; ++i) {
        if (!ipc->sems[i].id) { if (empty < 0) empty = i; continue; }
        if (!key || ipc->sems[i].key != key || ipc->sems[i].uid != process_ipc_owner()) continue;
        if ((flags & (IPC_NEW | IPC_ONLY)) == (IPC_NEW | IPC_ONLY)) return -EEXIST;
        return n > ipc->sems[i].count ? -EINVAL : ipc->sems[i].id;
    }
    if (key && !(flags & IPC_NEW)) return -ENOENT;
    if (!n) return -EINVAL;
    if (empty < 0) return -ENOSPC;
    struct sem_set *s = &ipc->sems[empty];
    memset(s, 0, sizeof *s);
    s->id = ipc_id(empty);
    s->key = key;
    s->uid = process_ipc_owner();
    s->count = n;
    s->mode = flags & 0777;
    s->changed = runtime_realtime_ms() / 1000;
    return s->id;
}

static long sem_status(const struct sem_set *s, unsigned long target)
{
    struct ipc_perm64 perm = ipc_metadata(s->id, s->key, s->uid, s->mode);
    if (runtime_is_compat()) {
        struct sem32 {
            struct ipc_perm32 perm;
            uint32_t times[4], count, reserved[2];
        } info = { .count = s->count };
        _Static_assert(sizeof(info) == 64 && offsetof(struct sem32, count) == 52,
                       "i386 semid64_ds");
        memcpy(&info.perm, &perm, sizeof info.perm);
        unsigned long times[] = { s->operated, s->changed };
        memcpy(info.times, times, sizeof times);
        return ipc_copy(target, &info, sizeof info);
    }
    struct sem64 {
        struct ipc_perm64 perm;
        unsigned long operated, pad1, changed, pad2, count, reserved[2];
    } info = { .perm = perm, .operated = s->operated, .changed = s->changed, .count = s->count };
    _Static_assert(sizeof(info) == 104 && offsetof(struct sem64, count) == 80, "x86-64 semid64_ds");
    return ipc_copy(target, &info, sizeof info);
}

static long sem_op(int nr, int id, unsigned long arg, unsigned long n, unsigned long value)
{
    struct sem_wait *wait = &ipc->sem_waits[process_slot()];
    int retry = nr == 65 && id && wait->id == id;
    if (nr == 65) wait->id = 0;
    int index = id & 1023;
    if (!id || index >= SEM_SETS || ipc->sems[index].id != id)
        return retry ? -43 : -EINVAL; /* EIDRM for a waiter after IPC_RMID */
    struct sem_set *s = &ipc->sems[index];
    if (s->uid != process_ipc_owner()) return -EACCES;
    if (nr == 66) { /* semctl */
        n &= ~0x100UL; /* IPC_64 */
        if (!n) { s->id = 0; return 0; }
        if ((n == 2 || (n >= 11 && n <= 15)) && !(s->mode & 0400)) return -EACCES;
        if ((n == 16 || n == 17) && !(s->mode & 0200)) return -EACCES;
        if (n == 2) return sem_status(s, value); /* IPC_STAT ignores semnum */
        if (n == 13 || n == 17) { /* GETALL, SETALL */
            uint16_t values[SEM_MAX] = {0};
            size_t bytes = (unsigned)s->count * sizeof values[0];
            if (n == 13) {
                if (!user_writable(value, bytes)) return -EFAULT;
                for (int j = 0; j < s->count; ++j) values[j] = s->value[j];
                memcpy((void *)value, values, bytes);
            } else {
                if (!user_ok(value, bytes)) return -EFAULT;
                memcpy(values, (const void *)value, bytes);
                for (int j = 0; j < s->count; ++j)
                    if (values[j] > 32767) return -ERANGE;
                for (int j = 0; j < s->count; ++j) {
                    s->value[j] = values[j];
                    s->last_pid[j] = process_id();
                }
                s->changed = runtime_realtime_ms() / 1000;
                memset(s->undo, 0, sizeof s->undo);
            }
            return 0;
        }
        if (arg >= (unsigned)s->count) return -EINVAL;
        if (n == 11) return process_local_pid(s->last_pid[arg]); /* GETPID */
        if (n == 12) return s->value[arg]; /* GETVAL */
        if (n == 14 || n == 15) { /* GETNCNT, GETZCNT */
            /* Count a compound operation exactly once, against the
               first step that prevented the whole batch committing. */
            unsigned total = 0;
            for (unsigned i = 0; i < VFS_SLOTS; ++i) {
                const struct sem_wait *w = &ipc->sem_waits[i];
                if (w->id != id) continue;
                struct sem_step first = w->steps[w->blocker];
                if (first.index == arg && (n == 15 ? !first.delta : first.delta < 0))
                    ++total;
            }
            return total;
        }
        if (n != 16) return -EINVAL;
        if ((unsigned)value > 32767) return -ERANGE;
        s->value[arg] = (unsigned)value;
        s->last_pid[arg] = process_id();
        s->changed = runtime_realtime_ms() / 1000;
        for (int i = 0; i < VFS_SLOTS; ++i) s->undo[i][arg] = 0;
        return 0;
    }
    if (retry) n = wait->count;
    else {
        if (!n || n > SEM_BATCH) return -EINVAL;
        if (!user_ok(arg, sizeof(struct sem_step) * n)) return -EFAULT;
        memcpy(wait->steps, (const void *)arg, n * sizeof(struct sem_step));
        wait->count = n;
        for (unsigned i = 0; i < n; ++i) {
            struct sem_step op = wait->steps[i];
            if (op.index >= s->count || (op.flags & ~(SEM_UNDO | IPC_NOWAIT))) return -EINVAL;
            if (!(s->mode & (op.delta ? 0200 : 0400))) return -EACCES;
        }
    }
    unsigned touched = 0;
    int next[SEM_MAX], undo[SEM_MAX];
    memcpy(next, s->value, sizeof next);
    memcpy(undo, s->undo[active_slot], sizeof undo);
    /* A batch either commits in full or is retried by the scheduler. */
    for (unsigned i = 0; i < n; ++i) {
        struct sem_step op = wait->steps[i];
        int j = op.index;
        touched |= 1U << j;
        if ((!op.delta && next[j]) || next[j] + op.delta < 0) {
            if (op.flags & IPC_NOWAIT) return -EAGAIN;
            wait->blocker = i;
            wait->ipc_uid = s->uid;
            wait->id = id;
            return VFS_RETRY;
        }
        next[j] += op.delta;
        if (op.flags & SEM_UNDO) undo[j] -= op.delta;
        if (next[j] > 32767 || undo[j] < -32767 || undo[j] > 32767) return -ERANGE;
    }
    for (int j = 0; j < s->count; ++j)
        if (touched & (1U << j)) s->last_pid[j] = process_id();
    s->operated = runtime_realtime_ms() / 1000;
    memcpy(s->value, next, sizeof next);
    memcpy(s->undo[active_slot], undo, sizeof undo);
    return 0;
}

static void sem_exit(void)
{
    for (int i = 0; i < SEM_SETS; ++i) {
        struct sem_set *s = &ipc->sems[i];
        if (!s->id) continue;
        for (int j = 0; j < s->count; ++j) {
            if (!s->undo[active_slot][j]) continue;
            int v = s->value[j] + s->undo[active_slot][j];
            s->last_pid[j] = process_id();
            s->operated = runtime_realtime_ms() / 1000;
            s->value[j] = v < 0 ? 0 : v > 32767 ? 32767 : v;
            s->undo[active_slot][j] = 0;
        }
    }
}

/* A BSD lock is attached to one open description, but contention is
   on the underlying inode. A named pipe can be unlinked and re-created
   while the old channel still has readers. */
static int lock_target(const struct file *a, const struct file *b)
{
    if (a->kind != b->kind) return 0;
    if (a->kind == PIPE_NODE) return a->pipe == b->pipe;
    if (a->kind == SHM_NODE) return a->shm == b->shm;
    if (removed_dir(a) || removed_dir(b))
        return removed_dir(a) && removed_dir(b) && a->removed_ino == b->removed_ino;
    if (m_ram(a->path) && a->mnt_serial != b->mnt_serial) return 0;
    if (EQ(a->path, b->path)) return 1;
    if (a->kind != FILE_NODE || !home_path(a->path) || !home_path(b->path)) return 0;
    int ino = home_ino(a->path);
    return ino > 0 && ino == home_ino(b->path);
}

/* BSD flock belongs to the open file description, shared by dup and fork. */
static long file_lock(struct file *file, int op)
{
    if (!file || (file->flags & PATH_ONLY)) return -EBADF;
    if (file->kind != FILE_NODE && file->kind != PACKAGE_NODE &&
        file->kind != DIR_NODE && file->kind != PIPE_NODE &&
        file->kind != SHM_NODE) return -EOPNOTSUPP;
    unsigned wanted = op & ~4;
    if (wanted == 8) { file->lock = 0; return 0; }
    if (wanted != 1 && wanted != 2) return -EINVAL;
    if (file->lock == wanted) return 0;
    /* Linux lock conversion drops the old lock before waiting. */
    file->lock = 0;
    for (unsigned i = 0; i < NOPEN; ++i) {
        struct file *other = &files[i];
        if (other != file && other->refs && other->lock && (wanted == 2 || other->lock == 2) &&
            lock_target(other, file)) return op & 4 ? -EAGAIN : VFS_RETRY;
    }
    file->lock = wanted;
    return 0;
}
