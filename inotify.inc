/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c on Native only. Event constants and record layout:
 * Linux v6.12 include/uapi/linux/inotify.h (GPL-2.0 WITH Linux-syscall-note,
 * Copyright (C) 2005 John McCutchan). Queue coalescing, name alignment and
 * self events follow fs/notify/inotify/{inotify_user,inotify_fsnotify}.c
 * (GPL-2.0-or-later, John McCutchan, Robert Love, Hewlett-Packard, Eric Paris).
 * https://github.com/torvalds/linux/tree/v6.12/fs/notify/inotify
 *
 * Home disallows unlink of referenced files and has no hard links. Marks
 * follow the canonical names in the same commit as open fds on rename.
 * Immutable /usr package paths also support access, open and close events.
 * Never monitor /proc, devices, account files or a different UID's I/O. */
enum {
    IN_ACCESS = 1, IN_MODIFY = 2, IN_ATTRIB = 4,
    IN_CLOSE_WRITE = 8, IN_CLOSE_NOWRITE = 16, IN_OPEN = 32,
    IN_MOVED_FROM = 64, IN_MOVED_TO = 128, IN_CREATE = 256,
    IN_DELETE = 512, IN_DELETE_SELF = 1024, IN_MOVE_SELF = 2048,
    IN_ALL_EVENTS = 4095, IN_Q_OVERFLOW = 0x4000, IN_IGNORED = 0x8000,
    IN_ONLYDIR = 0x01000000, IN_DONT_FOLLOW = 0x02000000,
    IN_EXCL_UNLINK = 0x04000000, IN_MASK_CREATE = 0x10000000,
    IN_MASK_ADD = 0x20000000, IN_ISDIR = 0x40000000, IN_ONESHOT = 0x80000000u
};
_Static_assert(sizeof(struct in_header) == 16 && offsetof(struct in_record, name) == 16,
               "Linux i386 and x86-64 inotify_event");
_Static_assert(IN_GROUPS <= 32, "inotify active bitmap");

static int user_path(int at, unsigned long addr, int flags, char *path, int how);
static void home_update_name(char *path, const char *old, const char *dest);

static long notify_open(unsigned flags)
{
    if (flags & ~(CLOEXEC | NONBLOCK)) return -EINVAL;
    int fd = free_fd(0);
    struct file *f = free_file();
    if (fd < 0 || !f) return -EMFILE;
    for (unsigned i = 0; i < IN_GROUPS; ++i) {
        struct in_group *g = &table->notify[i];
        if (g->next) continue;
        g->next = 1;
        g->uid = process_ipc_owner();
        *f = (struct file){ .kind = INOTIFY_NODE, .refs = 1, .device = i, .flags = flags & NONBLOCK };
        strcpy(f->path, "anon_inode:inotify");
        current.fd[fd] = (struct descriptor){f, !!(flags & CLOEXEC)};
        return fd;
    }
    return -EMFILE;
}

static void notify_close(struct file *f)
{
    table->watching &= ~(1u << f->device);
    memset(&table->notify[f->device], 0, sizeof(struct in_group));
}

static int notify_add(int fd, unsigned long address, unsigned mask)
{
    struct file *f = get(fd);
    if (!f) return -EBADF;
    if (f->kind != INOTIFY_NODE) return -EINVAL;
    struct in_group *g = &table->notify[f->device];
    if (g->uid != process_ipc_owner()) return -EACCES;
    if (!(mask & IN_ALL_EVENTS) ||
        (mask & ~(IN_ALL_EVENTS | IN_ONLYDIR | IN_DONT_FOLLOW | IN_EXCL_UNLINK |
                  IN_MASK_CREATE | IN_MASK_ADD | IN_ONESHOT)) ||
        ((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE))) return -EINVAL;
    char path[PATH];
    TRY(user_path(CWD, address, (mask & IN_DONT_FOLLOW) ? 0x100 : 0, path, 0));
    if (home_path(path)) {
        if (g->uid && !desktop_tree(path)) return -EACCES;
    } else if (!beneath(path, "/usr")) return -EOPNOTSUPP;
    size_t size;
    int type = inspect(path, &size);
    if (type < 0) return type;
    if ((mask & IN_ONLYDIR) && type != DIR_NODE) return -ENOTDIR;
    if (home_path(path)) {
        if (type != FILE_NODE && type != DIR_NODE) return -EOPNOTSUPP;
    } else if (type != PACKAGE_NODE && !(type == DIR_NODE && pkg_is_dir(path)))
        return -EOPNOTSUPP;

    /* IN_EXCL_UNLINK is inherent here: Home forbids removing a referenced
     * object, and the notification is committed before path reuse. */
    unsigned events = mask & (IN_ALL_EVENTS | IN_ONESHOT);
    for (unsigned i = 0; i < g->count; ++i) {
        struct in_mark *m = &g->marks[i];
        if (!EQ(path, m->path)) continue;
        if (mask & IN_MASK_CREATE) return -EEXIST;
        if (mask & IN_MASK_ADD) events |= m->mask;
        m->mask = events;
        return m->wd;
    }
    if (g->count == IN_MARKS || g->next > INT32_MAX) return -ENOSPC;
    struct in_mark *m = &g->marks[g->count++];
    m->wd = g->next++;
    m->mask = events;
    m->dir = type == DIR_NODE;
    strcpy(m->path, path);
    table->watching |= 1u << f->device;
    return m->wd;
}

/* Reserve room for one overflow marker. Readers get complete, zero-padded
 * records only, even after wraparound or a short user buffer. */
static void notify_queue(struct in_group *g, int wd, unsigned mask, unsigned cookie,
                         const char *name)
{
    unsigned len = *name ? (strlen(name) + 16) & ~15u : 0;
    if (g->pending && mask != IN_IGNORED) {
        const struct in_record *last = &g->queue[(g->head + g->pending - 1) % COUNT(g->queue)];
        if (last->header.wd == wd && last->header.mask == mask && EQ(last->name, name)) return;
    }
    if (g->pending >= IN_QUEUE || len > sizeof g->queue[0].name) {
        if (g->overflow) return;
        g->overflow = 1;
        wd = -1;
        mask = IN_Q_OVERFLOW;
        cookie = len = 0;
    }
    struct in_record *entry = &g->queue[(g->head + g->pending) % COUNT(g->queue)];
    entry->header = (struct in_header){wd, mask, cookie, len};
    memset(entry->name, 0, len ? len : 1);
    if (len) strcpy(entry->name, name);
    ++g->pending;
    g->bytes += sizeof entry->header + len;
}

static void notify_remove(struct in_group *g, unsigned index)
{
    notify_queue(g, g->marks[index].wd, IN_IGNORED, 0, "");
    --g->count;
    if (index != g->count) g->marks[index] = g->marks[g->count];
    if (!g->count) table->watching &= ~(1u << (g - table->notify));
}

static int notify_rm(int fd, int wd)
{
    struct file *f = get(fd);
    if (!f) return -EBADF;
    if (f->kind != INOTIFY_NODE) return -EINVAL;
    struct in_group *g = &table->notify[f->device];
    if (g->uid != process_ipc_owner()) return -EACCES;
    for (unsigned i = 0; i < g->count; ++i)
        if (g->marks[i].wd == wd) {
            notify_remove(g, i);
            return 0;
        }
    return -EINVAL;
}

/* Only an immediate parent receives a child name. Events for the watched
 * object itself have zero name length. The active bitmap skips idle fds. */
static void notify_event(const char *path, unsigned event, int dir, unsigned cookie)
{
    if (!table->watching || *path != '/') return;
    const char *slash = path + strlen(path);
    while (*slash != '/') --slash;
    size_t parent = slash - path;
    int uid = process_ipc_owner();
    for (unsigned bits = table->watching; bits; bits &= bits - 1) {
        struct in_group *g = &table->notify[__builtin_ctz(bits)];
        if (g->uid != uid) continue;
        for (unsigned i = g->count; i; --i) {
            const struct in_mark *m = &g->marks[i - 1];
            if (!(m->mask & event)) continue;
            const char *name;
            if (!(event & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO)) && EQ(m->path, path))
                name = "";
            else if (event != IN_MOVE_SELF && m->dir && !strncmp(m->path, path, parent) && !m->path[parent])
                name = slash + 1;
            else continue;
            unsigned mask = event | (dir && event != IN_MOVE_SELF ? IN_ISDIR : 0);
            notify_queue(g, m->wd, mask, cookie, name);
            if (m->mask & IN_ONESHOT) notify_remove(g, i - 1);
        }
    }
}

static void notify_created(const char *path, int directory)
{
    notify_event(path, IN_CREATE, directory, 0);
}

static void notify_deleted(const char *path, int directory, int replaced)
{
    if (!table->watching) return;
    if (!replaced) notify_event(path, IN_DELETE, directory, 0);
    for (unsigned bits = table->watching; bits; bits &= bits - 1) {
        struct in_group *g = &table->notify[__builtin_ctz(bits)];
        for (unsigned i = 0; i < g->count; ++i) {
            const struct in_mark *m = &g->marks[i];
            if (!EQ(m->path, path)) continue;
            if (g->uid == process_ipc_owner()) {
                int attr = !directory && (m->mask & IN_ATTRIB);
                if (attr) notify_queue(g, m->wd, IN_ATTRIB, 0, "");
                if ((m->mask & IN_DELETE_SELF) && !(attr && (m->mask & IN_ONESHOT)))
                    notify_queue(g, m->wd, IN_DELETE_SELF, 0, "");
            }
            notify_remove(g, i);
            break;
        }
    }
}

static void notify_moved(const char *old, const char *dest, int directory)
{
    if (!table->watching) return;
    if (!++table->move_cookie) ++table->move_cookie;
    notify_event(old, IN_MOVED_FROM, directory, table->move_cookie);
    notify_event(dest, IN_MOVED_TO, directory, table->move_cookie);
    notify_deleted(dest, directory, 1);
    notify_event(old, IN_MOVE_SELF, directory, 0);
    for (unsigned bits = table->watching; bits; bits &= bits - 1) {
        struct in_group *g = &table->notify[__builtin_ctz(bits)];
        for (unsigned i = 0; i < g->count; ++i)
            home_update_name(g->marks[i].path, old, dest);
    }
}

static int notify_change(const char *path, unsigned event, int result)
{
    if (result >= 0 && table->watching)
        notify_event(path, event, home_stat(path, NULL) == 1, 0);
    return result;
}

static long notify_read(struct file *f, const struct vector *iov, size_t count, size_t bytes)
{
    struct in_group *g = &table->notify[f->device];
    if (g->uid != process_ipc_owner()) return -EACCES;
    size_t done = 0, index = 0, offset = 0;
    while (g->pending) {
        const struct in_record *r = &g->queue[g->head];
        size_t length = sizeof r->header + r->header.len;
        if (length > bytes - done) {
            if (!done) return -EINVAL;
            break;
        }
        /* The caller copied every iovec and checked all output ranges. */
        for (size_t pos = 0; pos < length; ) {
            while (index < count && offset == iov[index].len) ++index, offset = 0;
            if (index == count) return -EFAULT;
            size_t n = iov[index].len - offset;
            if (n > length - pos) n = length - pos;
            memcpy((void *)(iov[index].base + offset), (const char *)r + pos, n);
            offset += n;
            pos += n;
        }
        done += length;
        g->bytes -= length;
        if (r->header.mask == IN_Q_OVERFLOW) g->overflow = 0;
        --g->pending;
        g->head = (g->head + 1) % COUNT(g->queue);
    }
    return ep_after_io(f, done ? (long)done : would_block(f, 0), 0);
}
