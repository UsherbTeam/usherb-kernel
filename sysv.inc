/* SPDX-License-Identifier: GPL-2.0-only */
/* Per-identity SysV IPC for Qt's QSharedMemory and QSystemSemaphore.
   Use the same physical extent allocator and map reference counts as memfd.
   A deleted ID cannot refer to a newly created segment in the same slot. */
enum { IPC_NEW = 01000, IPC_ONLY = 02000, IPC_NOWAIT = 04000, SEM_UNDO = 010000,
       SEM_BATCH = 32 };
struct segment { int id, key, pid, mode, uid; };
static struct segment segments[SHM_COUNT];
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
        if (key && segments[i].id && segments[i].key == key && segments[i].uid == process_uid()) {
            if ((flags & (IPC_NEW | IPC_ONLY)) == (IPC_NEW | IPC_ONLY)) return -EEXIST;
            return bytes > m->length ? -EINVAL : segments[i].id;
        }
        if (!m->open && !m->maps && slot < 0) slot = i;
    }
    if (key && !(flags & IPC_NEW)) return -ENOENT;
    if (!bytes || bytes > SHM_MAX) return -EINVAL;
    if (slot < 0) return -ENOSPC;
    struct shared_file *m = &ipc->shared[slot];
    *m = (struct shared_file){.open = 1};
    struct file f = {.kind = SHM_NODE, .shm = slot, .flags = 2};
    int rc = shm_resize(&f, bytes);
    if (rc) { m->open = 0; return rc; }
    segments[slot] = (struct segment){ipc_id(slot), key, process_id(), flags & 0777, process_uid()};
    return segments[slot].id;
}

static long segment_op(int nr, int id, unsigned long a, unsigned long b)
{
    int slot = id & 1023;
    if (!id || slot >= SHM_COUNT || segments[slot].id != id) return -EINVAL;
    struct segment *s = &segments[slot];
    if (s->uid != process_uid()) return -EACCES;
    struct shared_file *m = &ipc->shared[slot];
    if (nr == 30) { /* shmat. Use a private transient descriptor for map_shared. */
        if (a || (b & ~010000UL)) return -EINVAL;
        int fd = free_fd(0);
        if (fd < 0) return fd;
        struct file f = {.kind = SHM_NODE, .shm = slot, .flags = (b & 010000) ? 0u : 2u};
        current.fd[fd].file = &f;
        long rc = runtime_call(9, 0, m->length, (b & 010000) ? 1 : 3, 1, fd, 0);
        current.fd[fd].file = NULL;
        return rc;
    }
    if (a == 0) { /* IPC_RMID. Existing mappings remain pinned until detach. */
        s->id = 0;
        m->open = 0;
        return 0;
    }
    if (a != 2) return -EINVAL;
    struct stat_buf {
        int key, uid, gid, cuid, cgid, mode;
        unsigned long seq, pad[2], size, times[3];
        int creator, last;
        unsigned long attachments, reserved[2];
    } info = {.key = s->key, .mode = s->mode, .size = m->length,
              .uid = process_map_id(s->uid, 0), .gid = process_map_id(s->uid, 1),
              .cuid = process_map_id(s->uid, 0), .cgid = process_map_id(s->uid, 1),
              .creator = s->pid, .attachments = m->maps};
    _Static_assert(sizeof(info) == 112, "x86-64 shmid_ds");
    if (!user_writable(b, sizeof info)) return -EFAULT;
    memcpy((void *)b, &info, sizeof info);
    return 0;
}

static long sem_get(int key, int n, int flags)
{
    if (n < 0 || n > SEM_MAX || (flags & ~03777)) return -EINVAL;
    int empty = -1;
    for (int i = 0; i < SEM_SETS; ++i) {
        if (!ipc->sems[i].id) { if (empty < 0) empty = i; continue; }
        if (!key || ipc->sems[i].key != key || ipc->sems[i].uid != process_uid()) continue;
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
    s->uid = process_uid();
    s->count = n;
    return s->id;
}

static long sem_op(int nr, int id, unsigned long arg, unsigned long n, unsigned long value)
{
    int index = id & 1023;
    if (!id || index >= SEM_SETS || ipc->sems[index].id != id) return -EINVAL;
    struct sem_set *s = &ipc->sems[index];
    if (s->uid != process_uid()) return -EACCES;
    if (nr == 66) { /* semctl */
        n &= ~0x100UL; /* IPC_64 */
        if (!n) { s->id = 0; return 0; }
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
                for (int j = 0; j < s->count; ++j) s->value[j] = values[j];
                memset(s->undo, 0, sizeof s->undo);
            }
            return 0;
        }
        if (arg >= (unsigned)s->count) return -EINVAL;
        if (n == 12) return s->value[arg]; /* GETVAL */
        if (n != 16) return -EINVAL;
        if ((unsigned)value > 32767) return -ERANGE;
        s->value[arg] = (unsigned)value;
        for (int i = 0; i < VFS_SLOTS; ++i) s->undo[i][arg] = 0;
        return 0;
    }
    struct operation { unsigned short index; short delta, flags; };
    _Static_assert(sizeof(struct operation) == 6, "Linux sembuf");
    if (!n || n > SEM_BATCH) return -EINVAL;
    if (!user_ok(arg, sizeof(struct operation) * n)) return -EFAULT;
    int next[SEM_MAX], undo[SEM_MAX];
    memcpy(next, s->value, sizeof next);
    memcpy(undo, s->undo[active_slot], sizeof undo);
    /* A batch either commits in full or is retried by the scheduler. */
    for (unsigned i = 0; i < n; ++i) {
        struct operation op;
        memcpy(&op, (const void *)(arg + i * sizeof op), sizeof op);
        int j = op.index;
        if (j >= s->count || (op.flags & ~(SEM_UNDO | IPC_NOWAIT))) return -EINVAL;
        if ((!op.delta && next[j]) || next[j] + op.delta < 0)
            return op.flags & IPC_NOWAIT ? -EAGAIN : VFS_RETRY;
        next[j] += op.delta;
        if (op.flags & SEM_UNDO) undo[j] -= op.delta;
        if (next[j] > 32767 || undo[j] < -32767 || undo[j] > 32767) return -ERANGE;
    }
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
            int v = s->value[j] + s->undo[active_slot][j];
            s->value[j] = v < 0 ? 0 : v > 32767 ? 32767 : v;
            s->undo[active_slot][j] = 0;
        }
    }
}

/* BSD flock belongs to the open file description, shared by dup and fork. */
static long file_lock(struct file *file, int op)
{
    if (!file) return -EBADF;
    if (file->kind != FILE_NODE && file->kind != PACKAGE_NODE) return -EOPNOTSUPP;
    unsigned wanted = op & ~4;
    if (wanted == 8) { file->lock = 0; return 0; }
    if (wanted != 1 && wanted != 2) return -EINVAL;
    for (unsigned i = 0; i < NOPEN; ++i) {
        struct file *other = &files[i];
        if (other != file && other->refs && other->lock && (wanted == 2 || other->lock == 2) &&
            EQ(other->path, file->path)) return op & 4 ? -EAGAIN : VFS_RETRY;
    }
    file->lock = wanted;
    return 0;
}
