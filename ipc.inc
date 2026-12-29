/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c so pipe ends, sockets, and SCM_RIGHTS use the same
 * open-file descriptions. Kernel operations run to completion or return
 * VFS_RETRY before changing any descriptor, queue, or user buffer. */

#include "unix_abi.h"

enum {
    SHM_PAGE = 4096,
    SCM_MAX_FD = 253, /* Linux v6.12 include/net/scm.h (GPL-2.0) */
#ifdef NATIVE_DESKTOP
    MAX_RIGHTS = SCM_MAX_FD,
    SHM_COUNT = 512, SHM_MAX = VFS_SHM_OBJECT_MAX, SHM_BASE = VFS_IPC_END,
    HOME_SNAPSHOT_MAX = 24 << 20,
    SHM_BYTES = VFS_SHM_END - VFS_IPC_END, NSOCK = 320,
#else
    MAX_RIGHTS = 28,
    SHM_COUNT = 16, SHM_MAX = 4 << 20, SHM_BASE = 288 << 20,
    SHM_BYTES = 16 << 20, NSOCK = 24,
#endif
    SHM_PAGES = SHM_BYTES / SHM_PAGE,
    BACKLOG = 8, MAX_BATCH = 32,
    IOV_MAX = 1024, UNIX_PATH = UNIX_PATH_MAX
};
_Static_assert(SHM_BASE % SHM_PAGE == 0 && SHM_BYTES % SHM_PAGE == 0 &&
               SHM_MAX <= SHM_BYTES, "shared memory extent bounds");
_Static_assert(SHM_COUNT <= 1000, "memfd decimal names and 10-bit SysV slots");
enum {
    ENOTSOCK = 88, EMSGSIZE = 90, ENOPROTOOPT = 92, EPROTONOSUPPORT = 93,
    EAFNOSUPPORT = 97, EADDRINUSE = 98, EISCONN = 106, ENOTCONN = 107,
    ECONNREFUSED = 111
};
enum { SOCK_STREAM = 1, SOCK_DGRAM = 2, SOCK_SEQPACKET = 5 };
enum {
    MSG_PEEK = 2, MSG_CTRUNC = 8, MSG_TRUNC = 32, MSG_DONTWAIT = 64,
    MSG_EOR = 128, MSG_WAITALL = 256,
    MSG_NOSIGNAL = 0x4000, MSG_MORE = 0x8000, MSG_CMSG_CLOEXEC = 0x40000000
};

struct vector { unsigned long base, len; };
struct message {
    unsigned long name;
    unsigned namelen, pad;
    unsigned long iov, iovlen, control, controllen;
    unsigned flags, reserved;
};
struct control_header { size_t length; int level, type; };
/* A leading zero denotes a binary name. Length zero means unbound. */
struct unix_key { unsigned char len; char path[UNIX_PATH]; };
_Static_assert(sizeof(struct message) == 56 && sizeof(struct control_header) == 16 &&
               sizeof(struct sockaddr_un) == 110, "x86-64 socket ABI");

/* ABI selection is kernel state, never a user flag or padding byte. The
 * queue contains file references and a sender PID, not wire-format cmsgs. */
struct message_io { struct message hdr; int compat; };
struct control32 { uint32_t length; int level, type; };
#ifdef NATIVE_DESKTOP
struct message32 { uint32_t name, namelen, iov, iovlen, control, controllen, flags; };
struct vector32 { uint32_t base, len; };
_Static_assert(sizeof(struct message32) == 28 && sizeof(struct vector32) == 8 &&
               sizeof(struct control32) == 12, "Linux i386 socket ABI");
#endif

/* Streams keep an ancillary batch at its byte offset from the queue head.
 * Packet sockets keep one batch per record, including empty records and
 * records without descriptors. A batch owns all its queued references. */
struct rights {
    union { size_t skip, packet_length; };
    unsigned count;
    int sender; /* sending TGID, independent of the connection's SO_PEERCRED */
    int sender_uid;
    /* Indices into the global open-file table, independent of the sender's
       descriptor numbers. Each queued or pending occurrence owns one pin,
       including duplicates, so its slot cannot be recycled. */
    uint16_t index[MAX_RIGHTS];
};
_Static_assert(NOPEN <= UINT16_MAX && sizeof(struct rights) <= 528,
               "bounded SCM_RIGHTS batch");
_Static_assert(MAX_RIGHTS * sizeof(int) + sizeof(struct control_header) <= 4096,
               "one complete native SCM_RIGHTS message fits the control limit");
/* Blocking sendmsg holds one immutable ancillary batch per thread,
 * including an empty one. A sibling may reuse the original fd numbers. */
struct pending_send { int saved; struct rights batch; };

/* Wake counters live on the object, not the descriptor number. A complete
 * drain and refill can occur between two scans, including via another fd. */
struct ep_wakes { uint64_t input, output; };

struct endpoint {
    struct ep_wakes wakes;
    enum { UNUSED, FRESH, LISTENER, CONNECTED, CLOSING } state;
    unsigned type, netns;
    struct endpoint *peer, *pending[BACKLOG];
    unsigned waiting, backlog, batches;
    int no_read, no_write, peer_pid, listener_pid, peer_uid;
    int passcred, priority;
    struct unix_key name, peer_name;
    struct rights rights[MAX_BATCH];
    struct channel rx;
};
/* A short guest address can have a longer backing pathname (e.g. a
   private /tmp). Never truncate it or expose that path via getsockname. */
struct binding { char path[PATH]; unsigned char abstract_len; int uid; struct endpoint *owner; };
/* open counts distinct open descriptions. dup, SCM_RIGHTS and fork
   retain the description via file.refs. Mappings pin the object separately. */
struct shared_file {
    unsigned open, maps, seals, first;
    size_t length;
#ifdef NATIVE_DESKTOP
    unsigned long sequence;
    uint64_t xauth_owner; /* generation of the X server supervisor, or zero */
    int home_node; /* shared Home extent, zero for anonymous */
    unsigned home_writers;
    size_t home_valid; /* bytes in this extent before the real EOF */
    struct file *writer; /* pin an open description through close and rename */
#endif
};

#ifdef NATIVE_DESKTOP
enum { NSETS = 64, NWATCH = VFS_FD_LIMIT };
/* Keep the per-task SEM_UNDO arrays in the IPC reserve, outside .bss. */
enum { SEM_SETS = 32, SEM_MAX = 8, SEM_BATCH = 32 };
struct sem_step { unsigned short index; short delta, flags; };
_Static_assert(sizeof(struct sem_step) == 6, "Linux sembuf");
/* One frozen operation list per blocked thread, independent of the file
   table or SEM_UNDO context shared with its siblings. */
struct sem_wait {
    int id;
    unsigned count, blocker;
    struct sem_step steps[SEM_BATCH];
};
struct sem_set {
    int id, key, uid, count, value[SEM_MAX], undo[VFS_SLOTS][SEM_MAX];
    int mode, last_pid[SEM_MAX];
    unsigned long changed, operated;
};
#else
enum { NSETS = 8, NWATCH = 64 };
#endif
struct poll_event { unsigned events; uint64_t data; } __attribute__((packed));
/* Linux v6.8 include/uapi/linux/eventpoll.h. i386 aligns the 64-bit data
 * member at four bytes naturally. x86-64 packs it to the same wire format. */
_Static_assert(sizeof(struct poll_event) == 12 && offsetof(struct poll_event, data) == 4,
               "Linux i386 and x86-64 epoll_event");
_Static_assert(NFD <= UINT16_MAX && NSETS <= 64, "epoll watch index widths");
enum { WATCH_ONESHOT = 1u << 30, WATCH_EDGE = 1u << 31, WATCH_DISARMED = 0x8000 };
struct watch {
    struct file *file;
    struct poll_event event;
    uint16_t fd, delivered; /* low poll bits, or WATCH_DISARMED after ONESHOT */
    struct ep_wakes seen;
};
struct pollset { unsigned used, cursor, count; struct watch watch[NWATCH]; };

/* Identity mapped, supervisor-only. No scheduler switch occurs during a
 * VFS call. Copy iovec metadata out of userspace before writing any data. */
struct ipc_pool {
    struct pending_send pending[VFS_SLOTS];
#ifdef NATIVE_DESKTOP
    struct sem_set sems[SEM_SETS];
    struct sem_wait sem_waits[VFS_SLOTS];
    unsigned char ip_scratch[65536]; /* scatter/gather, only during a VFS call */
#endif
    struct pollset sets[NSETS];
    uint64_t subscribers[NOPEN]; /* bitmap of sets, not of descriptor numbers */
    struct ep_wakes file_wakes[NOPEN], pipe_wakes[NPIPE];
    struct channel pipes[NPIPE];
    struct pipe_chunks chunks[NPIPE];
    struct endpoint endpoints[NSOCK];
    struct binding bindings[NSOCK];
    /* Each worklist admits an endpoint at most once per traversal. */
    const struct endpoint *walk[NSOCK];
    struct endpoint *closing[NSOCK];
    unsigned char seen[NSOCK];
    unsigned nclosing;
    struct shared_file shared[SHM_COUNT];
    struct vector vectors[IOV_MAX];
};
#ifdef NATIVE_DESKTOP
_Static_assert(VFS_IPC_START < VFS_FILES_START &&
               sizeof(struct ipc_pool) <= VFS_FILES_START - VFS_IPC_START,
               "desktop IPC reserve must precede file tables");
static struct ipc_pool *const ipc = (void *)VFS_IPC_START;
#else
_Static_assert(sizeof(struct ipc_pool) <= (3UL << 20), "reserved IPC space");
static struct ipc_pool *const ipc = (void *)(316UL << 20);
#endif

static int free_fd(int start);
static struct file *free_file(void);
static void drop(int fd);
static void release_file(struct file *f);
static int inspect(const char *path, size_t *size);
static int special(const char *path);
extern int process_id(void);
extern unsigned process_slot(void);

static struct file *right_file(const struct rights *r, unsigned i)
{
    return &files[r->index[i]];
}

static void retain_rights(const struct rights *r)
{
    for (unsigned i = 0; i < r->count; ++i) ++right_file(r, i)->refs;
}

static void release_rights(const struct rights *r)
{
    for (unsigned i = 0; i < r->count; ++i) release_file(right_file(r, i));
}

void vfs_release_send(unsigned slot)
{
    if (slot >= VFS_SLOTS) return;
#ifdef NATIVE_DESKTOP
    /* Interrupted, timed-out or abandoned VFS operations. */
    ipc->sem_waits[slot].id = 0;
    fifo_cancel(slot);
#endif
    struct pending_send *pending = &ipc->pending[slot];
    if (!pending->saved) return;
    release_rights(&pending->batch);
    memset(pending, 0, sizeof *pending);
}

static int would_block(struct file *f, unsigned flags)
{
    return ((f->flags & NONBLOCK) || (flags & MSG_DONTWAIT)) ? -EAGAIN : VFS_RETRY;
}

/* eventfd(2) uses one unsigned 64-bit counter per open description. */
static int event_open(unsigned initial, unsigned flags)
{
    if (flags & ~(CLOEXEC | NONBLOCK | 1u)) return -EINVAL;
    int fd = free_fd(0);
    struct file *f = free_file();
    if (fd < 0 || !f) return -EMFILE;
    *f = (struct file){ .kind = EVENT_NODE, .refs = 1, .flags = 2 | (flags & NONBLOCK),
                        .semaphore = flags & 1, .counter = initial };
    strcpy(f->path, "anon_inode:[eventfd]");
    current.fd[fd] = (struct descriptor){ f, !!(flags & CLOEXEC) };
    return fd;
}

static long event_io(struct file *f, char *buf, size_t count, int writing)
{
    uint64_t value;
    if (count < sizeof value) return -EINVAL;
    if (writing) {
        memcpy(&value, buf, sizeof value);
        if (value == UINT64_MAX) return -EINVAL;
        if (value >= UINT64_MAX - f->counter) return would_block(f, 0);
        f->counter += value;
        ++ipc->file_wakes[f - files].input;
    } else {
        if (!f->counter) return would_block(f, 0);
        value = f->semaphore ? 1 : f->counter;
        f->counter -= value;
        ++ipc->file_wakes[f - files].output;
        memcpy(buf, &value, sizeof value);
    }
    return sizeof value;
}

static long event_vectors(struct file *f, size_t count, size_t bytes, int writing)
{
    char value[8];
    if (bytes < sizeof value) return -EINVAL;
    if (!writing) TRY(event_io(f, value, sizeof value, 0));
    size_t done = 0;
    for (size_t i = 0; i < count && done < sizeof value; ++i) {
        struct vector v = ipc->vectors[i];
        if (!v.len) continue;
        if (v.len > sizeof value - done) v.len = sizeof value - done;
        if (writing) memcpy(value + done, (const void *)v.base, v.len);
        else memcpy((void *)v.base, value + done, v.len);
        done += v.len;
    }
    return writing ? event_io(f, value, sizeof value, 1) : 8;
}

static unsigned long shm_address(unsigned id)
{
    return SHM_BASE + (unsigned long)ipc->shared[id].first * SHM_PAGE;
}

int vfs_shm_get(int fd, unsigned long *physical, unsigned long *length)
{
    struct file *f = get(fd);
    if (!f || f->kind != SHM_NODE || (f->flags & PATH_ONLY) || (f->flags & 3) == 1) return -1;
#ifdef NATIVE_DESKTOP
    /* Revocation must be able to scrub and free even a still-open record. */
    if (ipc->shared[f->shm].xauth_owner) return -1;
#endif
    if (physical) *physical = shm_address(f->shm);
    if (length) *length = ipc->shared[f->shm].length;
    return f->shm;
}

int vfs_shm_readonly(int fd)
{
    struct file *f = get(fd);
    return f && f->kind == SHM_NODE && !(f->flags & 3);
}

int vfs_shm_writable(int id)
{
    if ((unsigned)id >= SHM_COUNT) return 0;
    struct shared_file *m = &ipc->shared[id];
#ifdef NATIVE_DESKTOP
    if (m->home_node) return m->maps && m->home_writers;
#endif
    return (m->open || m->maps) && !(m->seals & 8);
}

int vfs_shm_new_writer(int id)
{
    return vfs_shm_writable(id) && !(ipc->shared[id].seals & 16);
}

int vfs_shm_range(int id, unsigned long physical, unsigned long length)
{
    if ((unsigned)id >= SHM_COUNT) return 0;
    const struct shared_file *m = &ipc->shared[id];
    unsigned long span = (m->length + SHM_PAGE - 1) & ~(unsigned long)(SHM_PAGE - 1);
    if (!m->maps || !length || length > span) return 0;
    unsigned long base = shm_address(id);
    return physical >= base && physical - base <= span - length;
}

#ifdef NATIVE_DESKTOP
#ifdef NATIVE_DIAGNOSTICS
unsigned vfs_shm_category(int id)
{
    if ((unsigned)id >= SHM_COUNT) return 2;
    const struct shared_file *m = &ipc->shared[id];
    if (m->home_node) return m->writer ? 8 : 9;
    if (vfs_is_segment(id)) return 10;
    return m->open ? 11 : 12;
}
#endif
static unsigned home_mapped;
static void segment_detach(unsigned slot);
#endif
void vfs_shm_ref(int id)
{
    if ((unsigned)id >= SHM_COUNT) return;
    struct shared_file *m = &ipc->shared[id];
#ifdef NATIVE_DESKTOP
    if (m->home_node && !m->maps) ++home_mapped;
#endif
    ++m->maps;
}

void vfs_shm_put(int id)
{
    if ((unsigned)id >= SHM_COUNT || !ipc->shared[id].maps) return;
    struct shared_file *m = &ipc->shared[id];
    --m->maps;
#ifdef NATIVE_DESKTOP
    if (m->home_node && !m->maps) --home_mapped;
    segment_detach(id);
#endif
}

#ifdef NATIVE_DESKTOP
/* Every pinned shared page belongs to exactly one contiguous extent,
   even after the last descriptor and pathname have gone. Do not retain
   a table index across an extent move or reuse without revalidating it. */
int vfs_shm_page_owner(unsigned long frame)
{
    static unsigned hint;
    if (frame % SHM_PAGE) return -1;
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        unsigned id = (hint + i) % SHM_COUNT;
        const struct shared_file *m = &ipc->shared[id];
        if (m->maps && frame - shm_address(id) < m->length) {
            hint = id;
            return (int)id;
        }
    }
    return -1;
}

/* Like the shared inode sequence plus file offset in Linux v6.12
 * kernel/futex/core.c:get_futex_key, keep the key stable across physical
 * moves. The top bit belongs to private keys. The object initializer
 * resets sequence on reuse. A live shared mapping pins the object. */
unsigned long vfs_shm_key(int id, unsigned long physical)
{
    static unsigned long next_sequence;
    enum { OFFSET_BITS = VFS_SHM_OFFSET_BITS };
    _Static_assert(SHM_MAX <= (1u << OFFSET_BITS), "shared futex offset bits");
    struct shared_file *m = &ipc->shared[id];
    if (!m->sequence) {
        next_sequence = (next_sequence % ((1UL << (63 - OFFSET_BITS)) - 1)) + 1;
        m->sequence = next_sequence;
    }
    return (m->sequence << OFFSET_BITS) | (physical - shm_address(id));
}

/* Linux v6.12 include/uapi/linux/memfd.h and mm/memfd.c. */
enum { MFD_NOEXEC_SEAL = 8, MFD_EXEC = 16, F_SEAL_EXEC = 32 };

static int memfd_noexec(const struct file *f)
{
    return f && f->kind == SHM_NODE && (ipc->shared[f->shm].seals & F_SEAL_EXEC);
}

int vfs_memfd_noexec(int fd)
{
    return memfd_noexec(get(fd));
}

/* Only a descriptor can designate an executable object. No filesystem
 * pathname or printable /proc alias is resolved here. F_SEAL_WRITE, unlike
 * F_SEAL_FUTURE_WRITE, cannot coexist with an older writable mapping. */
int vfs_exec_memfd(int fd, const unsigned char **image, unsigned long *bytes)
{
    if (process_uid() != DESKTOP_UID) return -EPERM;
    struct file *f = get(fd);
    if (!f) return -EBADF;
    if (f->kind != SHM_NODE || !current.fd[fd].cloexec || (f->flags & 3) == 1 ||
        memfd_noexec(f) || !runtime_has_nx()) return -EACCES;
    const struct shared_file *m = &ipc->shared[f->shm];
    enum { REQUIRED = 1 | 2 | 4 | 8 }; /* seal, shrink, grow, write */
    if ((m->seals & REQUIRED) != REQUIRED) return -EACCES;
    *image = (const unsigned char *)shm_address(f->shm);
    *bytes = m->length;
    return (int)f->shm;
}
#endif

static int memfd_create(unsigned long name, unsigned flags)
{
    unsigned seals = (flags & 2) ? 0u : 1u; /* MFD_ALLOW_SEALING or F_SEAL_SEAL */
#ifdef NATIVE_DESKTOP
    /* MFD_EXEC explicitly selects our existing executable inode default,
     * including the normal sealing policy. It never grants executable
     * shared mappings or removes the independent execveat checks. */
    if (flags & ~(3u | MFD_NOEXEC_SEAL | MFD_EXEC)) return -EINVAL;
    if ((flags & MFD_EXEC) && (flags & MFD_NOEXEC_SEAL)) return -EINVAL;
    if (flags & MFD_NOEXEC_SEAL) {
        if (!runtime_has_nx()) return -EINVAL;
        /* MFD_NOEXEC_SEAL implies MFD_ALLOW_SEALING. */
        seals = F_SEAL_EXEC;
    }
#else
    if (flags & ~3u) return -EINVAL;
#endif
    if (!user_str(name, 250)) return -EFAULT;
    int fd = free_fd(0);
    struct file *f = free_file();
    if (fd < 0 || !f) return -EMFILE;
    for (unsigned id = 0; id < SHM_COUNT; ++id) {
        struct shared_file *m = &ipc->shared[id];
        if (m->open || m->maps) continue;
        *m = (struct shared_file){ .open = 1, .seals = seals };
        *f = (struct file){ .kind = SHM_NODE, .refs = 1, .flags = 2, .shm = id };
        /* Keep the original two-digit names and extend them past 99. */
        char *digits = f->path + 7;
        strcpy(f->path, "memfd:[");
        if (id >= 100) *digits++ = '0' + id / 100;
        *digits++ = '0' + id / 10 % 10;
        *digits++ = '0' + id % 10;
        strcpy(digits, "]");
        current.fd[fd] = (struct descriptor){ f, flags & 1 };
        return fd;
    }
    return -ENOSPC;
}

/* Firefox opens /proc/self/fd/N read-only to give another process a
   restricted handle. Unlike dup this starts at offset zero, with its own
   status flags. Reopening must never turn a reader back into a writer. */
static int reopen_memfd(const struct file *source, int fd, struct file *f, unsigned flags)
{
    if ((flags & (CREATE | EXCL)) == (CREATE | EXCL)) return -EEXIST;
    if (flags & DIRECTORY) return -ENOTDIR;
    if (flags & (3 | TRUNC | 010000000u) || (source->flags & 3) == 1)
        return -EACCES; /* O_PATH and write opens are not supported here. */
    *f = (struct file){ .kind = SHM_NODE, .refs = 1, .shm = source->shm,
                        .flags = flags & ~(CREATE | EXCL | CLOEXEC) };
    strcpy(f->path, source->path);
    ++ipc->shared[f->shm].open;
    current.fd[fd] = (struct descriptor){f, !!(flags & CLOEXEC)};
    return fd;
}

/* One contiguous extent per memfd. Allocate only the pages needed for
 * this buffer, leaving the rest for other windows and small keymaps. */
static unsigned shm_pages(size_t n)
{
    return (n + SHM_PAGE - 1) / SHM_PAGE;
}

#ifdef NATIVE_DESKTOP
/* The same object may be mapped many times. Count its physical pages once,
   including a final partial page and any live mappings past close(). */
unsigned long vfs_shm_used_bytes(void)
{
    unsigned long pages = 0;
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        const struct shared_file *m = &ipc->shared[i];
        if (m->open || m->maps) pages += shm_pages(m->length);
    }
    return pages * SHM_PAGE;
}
#endif

/* Return zero for a fit or a later candidate. Step over adjacent extents
   in one pass. Object IDs are not necessarily in physical order, so the
   caller must recheck a moved candidate against earlier entries. */
static unsigned shm_conflict(const struct shared_file *m, unsigned first, unsigned pages)
{
    if (first > SHM_PAGES - pages) return SHM_PAGES;
    unsigned next = first;
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        const struct shared_file *other = &ipc->shared[i];
        if (other == m || (!other->open && !other->maps) || !other->length) continue;
        unsigned end = other->first + shm_pages(other->length);
        if (other->first < next + pages && next < end) {
            next = end;
            if (next > SHM_PAGES - pages) return SHM_PAGES;
        }
    }
    return next == first ? 0 : next;
}

/* Executable snapshots and shared IPC objects have independent limits. */
static int shm_resize_bounded(struct file *f, size_t length, size_t limit)
{
    if (!f) return -EBADF;
    if (f->kind != SHM_NODE || !(f->flags & 3) || (long)length < 0) return -EINVAL;
    if (length > limit || length > SHM_BYTES) return -EFBIG;
    struct shared_file *m = &ipc->shared[f->shm];
#ifdef NATIVE_DESKTOP
    if (m->xauth_owner && length > SHM_PAGE) return -EFBIG;
#endif
    if (m->length == length) return 0;
    if (m->seals & (length < m->length ? 2 : 4)) return -EPERM;
    if (length < m->length) {
        /* No SIGBUS support. Never detach a page which is still mapped. */
        if (m->maps) return -EBUSY;
        memset((void *)(shm_address(f->shm) + length), 0, m->length - length);
    } else {
        unsigned pages = shm_pages(length);
        unsigned first = m->first;
        if (shm_conflict(m, first, pages)) {
            /* The small kernel has no movable mapping tables. */
#ifndef NATIVE_DESKTOP
            if (m->maps) return -EBUSY;
#endif
            first = 0;
            for (;;) {
                unsigned next = shm_conflict(m, first, pages);
                if (!next) break;
                if (next > SHM_PAGES - pages) return -ENOSPC;
                first = next;
            }
            unsigned long from = shm_address(f->shm);
            unsigned long to = SHM_BASE + (unsigned long)first * SHM_PAGE;
#ifdef NATIVE_DESKTOP
            if (m->maps) {
                TRY(runtime_move_shared(f->shm, m->maps, from, to, m->length));
            } else
#endif
            if (m->length) memmove((void *)to, (void *)from, m->length);
            m->first = first;
        }
        /* A guest PTE exposes the complete final page, even past EOF. */
        memset((void *)(shm_address(f->shm) + m->length), 0, pages * SHM_PAGE - m->length);
    }
    m->length = length;
    return 0;
}

static int shm_resize(struct file *f, size_t length)
{
    return shm_resize_bounded(f, length, SHM_MAX);
}

#ifdef NATIVE_DESKTOP
/* The caller pins the object immediately with vfs_shm_ref. Until then
 * this is a borrowed slot, like the Home loader's temporary snapshot.
 * There is no descriptor, name or scheduling point before the pin. */
int vfs_shm_anonymous(unsigned long length, unsigned long *physical)
{
    for (unsigned id = 0; id < SHM_COUNT; ++id) {
        struct shared_file *m = &ipc->shared[id];
        if (m->maps || m->open) continue;
        *m = (struct shared_file){0};
        struct file temp = { .kind = SHM_NODE, .flags = 2, .shm = id };
        TRY(shm_resize(&temp, length));
        *physical = shm_address(id);
        return (int)id;
    }
    return -ENOSPC;
}

/* One coherent read-only extent per Home inode. Different bind aliases
 * and hard links share the same pages. Userspace cannot modify the cache.
 * Keep unlink/replacement and shrinking busy while referenced, just like
 * other path-backed handles for which there is no detached file or SIGBUS. */
static int home_mapping(int ino)
{
    if (!home_mapped || ino <= 0) return -1;
    for (unsigned i = 0; i < SHM_COUNT; ++i)
        if (ipc->shared[i].maps && ipc->shared[i].home_node == ino) return (int)i;
    return -1;
}

static int home_map_busy(const char *path)
{
    return home_mapped && home_mapping(home_ino(path)) >= 0;
}

static int m_home_fd_write(const struct file *f);
static void release_file(struct file *f);

/* The kernel does not have a general page cache. Home mappings share the
 * same movable RAM object by inode. Reflect fresh writes in that object,
 * and never expose bytes that an alias dirtied beyond the old EOF. */
static int home_grown(const char *path)
{
    if (!home_mapped) return 0;
    int id = home_mapping(home_ino(path));
    if (id < 0) return 0;
    struct shared_file *m = &ipc->shared[id];
    size_t bytes;
    TRY(home_stat(path, &bytes));
    if (bytes > m->length) bytes = m->length;
    if (bytes > m->home_valid) {
        size_t delta = bytes - m->home_valid;
        if (home_read(path, m->home_valid, (void *)(shm_address(id) + m->home_valid),
                      delta) != (long)delta) return -EIO;
        m->home_valid = bytes;
    }
    return 0;
}

static int home_resize_file(const char *path, size_t length)
{
    if (home_map_busy(path)) {
        size_t bytes;
        TRY(home_stat(path, &bytes));
        if (length < bytes) return -EBUSY;
    }
    TRY(home_truncate(path, length));
    return home_grown(path);
}

static int home_refresh(const char *path, size_t offset, size_t length)
{
    if (!home_mapped) return 0;
    int id = home_mapping(home_ino(path));
    if (id < 0) return 0;
    TRY(home_grown(path));
    if (offset >= ipc->shared[id].length) return 0;
    size_t left = ipc->shared[id].length - offset;
    if (length > left) length = left;
    /* The original write buffer can itself alias this mapping. Read the
       committed interval from the disk cache, not the user pointer. */
    return home_read(path, offset, (void *)(shm_address(id) + offset), length) ==
           (long)length ? 0 : -EIO;
}

/* Read dirtied pages directly, including for private copies and the
 * release-digest check. An unsynced mapping must never let a loader
 * validate one image and copy different bytes. */
static int open_home_view(const char *path, struct home_view *view)
{
    int ino = home_ino(path);
    if (ino < 0) return ino;
    if (!ino) return -EIO;
    int id = home_mapping(ino);
    view->inode = ino;
    view->writer = id >= 0 && ipc->shared[id].home_writers ? id : -1;
    view->key = 0;
    return 0;
}

long vfs_read_view(const struct home_view *view, size_t off, void *target, size_t len)
{
    int id = view->writer;
    if (id < 0 || off >= ipc->shared[id].home_valid)
        return home_pinned_read(view->inode, off, target, len);
    size_t n = ipc->shared[id].home_valid - off;
    if (n > len) n = len;
    memmove(target, (const void *)(shm_address(id) + off), n);
    if (n == len) return (long)n;
    long rest = home_pinned_read(view->inode, off + n, (unsigned char *)target + n, len - n);
    return rest < 0 ? (long)n : (long)n + rest;
}

static long home_read_view(const char *path, size_t off, void *target, size_t len)
{
    if (!home_mapped) return home_read(path, off, target, len);
    struct home_view view;
    TRY(open_home_view(path, &view));
    return vfs_read_view(&view, off, target, len);
}

/* Called after all page-table allocations. An object-wide writer never
 * grants permission to an alias. Validate every new mapping independently
 * against the exact writable bind and its originating file description. */
int vfs_home_writer(int id, int fd)
{
    struct file *f = get(fd);
    if (!vfs_is_home(fd) || (f->flags & 3) != 2) return -EACCES;
    TRY(m_home_fd_write(f));
    struct shared_file *m = &ipc->shared[id];
    if (!m->home_node || home_ino(f->path) != m->home_node ||
        home_nlink(m->home_node) != 1) return -EACCES;
    if (m->writer && (m->writer->mnt_serial != f->mnt_serial ||
                      m->writer->mnt_id != f->mnt_id)) return -EBUSY;
    /* Reserve the backing blocks before allowing the first store.
       No allocation past EOF and no deferred ENOSPC for sparse files. */
    TRY(home_allocate(f->path, 0, m->home_valid));
    if (!m->writer) {
        ++f->refs;
        m->writer = f;
    }
    ++m->home_writers;
    return 0;
}

void vfs_home_writer_ref(int id)
{
    struct shared_file *m = &ipc->shared[id];
    if (m->writer) ++m->home_writers;
}

static int home_writer_on(unsigned serial, unsigned mount)
{
    if (!home_mapped) return 0;
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        const struct file *f = ipc->shared[i].writer;
        if (f && f->mnt_serial == serial && f->mnt_id == mount) return 1;
    }
    return 0;
}

int vfs_home_flush(int id)
{
    if (id < 0) return 0;
    const struct shared_file *m = &ipc->shared[id];
    if (!m->writer) return 0;
    const char *path = m->writer->path;
    size_t length;
    if (home_ino(path) != m->home_node || home_nlink(m->home_node) != 1 ||
        home_stat(path, &length) || length < m->home_valid) return -EIO;
    /* One CPU, no switches during a syscall. Multiple aliases can have
       independent PTE dirty bits, so compare against the backing store. */
    static unsigned char page[SHM_PAGE];
    const unsigned char *data = (const void *)shm_address(id);
    for (size_t pos = 0; pos < m->home_valid; pos += SHM_PAGE) {
        size_t n = m->home_valid - pos;
        if (n > SHM_PAGE) n = SHM_PAGE;
        if (home_read(path, pos, page, n) != (long)n) return -EIO;
        if (!memcmp(data + pos, page, n)) continue;
        long wrote = home_write(path, pos, data + pos, n);
        if (wrote < 0) return (int)wrote;
        if (wrote != (long)n) return -EIO;
    }
    return 0;
}

int vfs_home_sync(void)
{
    int result = 0;
    if (home_mapped)
        for (unsigned i = 0; i < SHM_COUNT; ++i) {
            int rc = vfs_home_flush(i);
            if (rc && !result) result = rc;
        }
    return result;
}

void vfs_home_writer_put(int id, int flushed)
{
    struct shared_file *m = &ipc->shared[id];
    if (!m->writer || --m->home_writers) return;
    /* exec and exit have no caller to return a writeback error to.
       Explicit msync, fsync and munmap report errors before detaching. */
    if (!flushed) (void)vfs_home_flush(id);
    struct file *f = m->writer;
    m->writer = NULL;
    release_file(f);
}

/* Extend the cache using the mapping's pinned inode, not an fd which
   can have since been closed, reused, or hidden by a different mount.
   A backing move updates all aliases before returning (runtime_move_shared). */
static int home_cache_extend(unsigned id, size_t start, size_t span, size_t file_bytes)
{
    struct shared_file *m = &ipc->shared[id];
    if (start >= span) return 0;
    if (m->length < span) {
        struct file temp = { .kind = SHM_NODE, .flags = 2, .shm = id };
        TRY(shm_resize(&temp, span));
    }
    size_t end = file_bytes < span ? file_bytes : span;
    if (end < start || home_pinned_read(m->home_node, start,
        (void *)(shm_address(id) + start), end - start) != (long)(end - start)) {
        m->length = start; /* do not publish a partially filled extension */
        return -EIO;
    }
    m->home_valid = end;
    return 0;
}

int vfs_home_remap(int id, unsigned long physical, unsigned long length, int writable)
{
    if ((unsigned)id >= SHM_COUNT) return -EFAULT;
    struct shared_file *m = &ipc->shared[id];
    if (!m->home_node) return 0;
    size_t base = shm_address(id);
    if (!m->maps || physical < base || physical - base >= m->length ||
        length > SHM_MAX - (physical - base)) return -EFAULT;
    size_t span = (physical - base + length + SHM_PAGE - 1) & ~(size_t)(SHM_PAGE - 1);
    long size = home_pinned_size(m->home_node);
    if (size < 0) return (int)size;
    /* The final partial page is mapped; crossing into another page
       beyond EOF would need SIGBUS support. Never extend the file here. */
    if (!size || span > ((size_t)size + SHM_PAGE - 1) / SHM_PAGE * SHM_PAGE) return -EFAULT;
    if (writable) {
        if (!m->writer || home_ino(m->writer->path) != m->home_node) return -EACCES;
        size_t reserve = span < (size_t)size ? span : (size_t)size;
        TRY(home_allocate(m->writer->path, 0, reserve));
    }
    int rc = home_cache_extend(id, m->length, span, (size_t)size);
    return rc == -ENOSPC ? -12 : rc; /* ENOMEM */
}

int vfs_shm_home(int fd, size_t needed, unsigned long *physical, unsigned long *bytes)
{
    if (!vfs_is_home(fd)) return -EBADF;
    const char *path = get(fd)->path;
    int ino = home_ino(path);
    if (ino <= 0) return -ENOENT;
    size_t length;
    TRY(home_stat(path, &length));
    if (!length || !needed || needed > SHM_MAX ||
        needed > ((length + SHM_PAGE - 1) & ~(size_t)(SHM_PAGE - 1))) return -EINVAL;
    size_t span = (needed + SHM_PAGE - 1) & ~(size_t)(SHM_PAGE - 1);
    int id = home_mapping(ino);
    size_t start = id < 0 ? 0 : ipc->shared[id].length;
    if (id < 0) {
        id = vfs_shm_anonymous(span, physical);
        if (id < 0) return id;
        ipc->shared[id].home_node = ino;
        ipc->shared[id].seals = 8; /* F_SEAL_WRITE */
    }
    TRY(home_cache_extend(id, start, span, length));
    *physical = shm_address(id);
    *bytes = ipc->shared[id].length;
    return id;
}

#include "sha256.h"
_Static_assert(HOME_SNAPSHOT_MAX <= SHM_BYTES, "Home executable snapshot fits the IPC pool");
/* The UID 1000 session can execute only a release-pinned ELF binary from
 * its own home directory. No setuid bits, fallback scripts or mutable
 * executable mapping. Copy and hash the exact bytes that launch will use. */
int vfs_installed32(const char *path)
{
    if (process_uid() != DESKTOP_UID || !runtime_has_nx() ||
        !beneath(path, profile_home()) || !desktop_tree(path)) return 0;
    int id = home_ino(path);
    return id > 0 && !home_is_link(id) && (home_mode(id) & 06100u) == 0100u;
}

/* Defined after the mount walker. A tool needs both the exact visible
   read-only /usr/bin role and its own verified release digest. */
static const char *runtime_tool(const char *path);

static int home_image(const char *path, const unsigned char **image, unsigned long *bytes,
                      unsigned interpreter_class)
{
    if (!vfs_installed32(path) || home_stat(path, bytes)) return -EACCES;
    if (!*bytes || *bytes > HOME_SNAPSHOT_MAX ||
        (interpreter_class && *bytes > (2UL << 20))) return -ENOEXEC;
    for (unsigned id = 0; id < SHM_COUNT; ++id) {
        struct shared_file *m = &ipc->shared[id];
        if (m->open || m->maps) continue;
        *m = (struct shared_file){0};
        struct file temp = { .kind = SHM_NODE, .flags = 2, .shm = id };
        TRY(shm_resize_bounded(&temp, *bytes, HOME_SNAPSHOT_MAX));
        unsigned char *copy = (void *)shm_address(id);
        if (home_read_view(path, 0, copy, *bytes) != (long)*bytes) return -EIO;
        /* The amd64 Steam Web Helper exceeds 16 MiB. This private extent
         * has no fd or user PTE. Retain the existing i386/script bounds
         * and require the same digest and loader checks at every size. */
        if (*bytes > (16UL << 20) && memcmp(copy, "\177ELF\002\001", 6)) return -ENOEXEC;
        SHA256_HASH hash;
        Sha256Calculate(copy, *bytes, &hash);
        unsigned kind;
        if (*bytes >= 20 && !memcmp(copy, "\177ELF", 4) &&
            (copy[4] == 1 || copy[4] == 2) && copy[5] == 1)
            kind = copy[4];
        else if (*bytes >= 2 && *bytes <= 65536 && copy[0] == '#' && copy[1] == '!')
            kind = 0;
        else return -EACCES;
        if (interpreter_class) {
            if (kind != interpreter_class || !pkg_approved_interpreter(kind, hash.bytes))
                return -EACCES;
        } else if (runtime_tool(path)) {
            if (kind != 2 || !pkg_approved_tool(runtime_tool(path), hash.bytes))
                return -EACCES;
        } else if (!pkg_approved_elf(kind, hash.bytes)) return -EACCES;
        /* No descriptor exposes this slot. Caller immediately pins it
           before the first operation that can allocate another object. */
        m->seals = 15;
        *image = copy;
        return id;
    }
    return -ENOSPC;
}

/* An env shebang is normalized only after its declared interpreter
 * and its final shell have both passed matching, name-specific pins. */
int vfs_runtime_shell(const char *path, const char *requested)
{
    const char *tool = runtime_tool(path);
    if (!tool) return 0;
    int match = (EQ(requested, "/usr/bin/env") && EQ(tool, "env")) ||
                ((EQ(requested, "/bin/bash") || EQ(requested, "/usr/bin/bash")) && EQ(tool, "bash")) ||
                ((EQ(requested, "/bin/sh") || EQ(requested, "/usr/bin/sh")) && EQ(tool, "dash"));
    const unsigned char *image;
    unsigned long bytes;
    return match && home_image(path, &image, &bytes, 0) >= 0;
}

int vfs_snapshot32(const char *path, const unsigned char **image, unsigned long *bytes)
{
    return home_image(path, image, bytes, 0);
}
#endif

static int shm_allocate(struct file *f, unsigned mode, long offset, long length)
{
    if (!f) return -EBADF;
    if (f->kind != SHM_NODE || mode) return -EOPNOTSUPP;
    if (!(f->flags & 3)) return -EBADF;
    if (offset < 0 || length <= 0) return -EINVAL;
    if (offset > SHM_MAX || length > SHM_MAX - offset) return -EFBIG;
    size_t end = offset + length;
    if (end <= ipc->shared[f->shm].length) return 0;
    return shm_resize(f, end);
}

static long shm_io(struct file *f, char *buf, size_t count, int writing)
{
    struct shared_file *m = &ipc->shared[f->shm];
    size_t pos = writing && (f->flags & APPEND) ? m->length : f->pos;
    if (writing) {
        if (!vfs_shm_new_writer(f->shm)) return -EPERM;
        if (pos >= SHM_MAX) return -EFBIG;
        if (count > SHM_MAX - pos) count = SHM_MAX - pos;
        if (pos + count > m->length) TRY(shm_resize(f, pos + count));
        /* Growth may have moved the extent into a different gap. */
        memmove((char *)shm_address(f->shm) + pos, buf, count);
#ifdef NATIVE_DESKTOP
        /* Xauthority is one small record, published with a single write. */
        if (m->xauth_owner && count) m->seals |= 2 | 4 | 8; /* shrink, grow, write */
#endif
    } else {
        if (pos >= m->length) return 0;
        if (count > m->length - pos) count = m->length - pos;
        memmove(buf, (char *)shm_address(f->shm) + pos, count);
    }
    f->pos = pos + count;
    return count;
}

static int shm_control(struct file *f, int cmd, unsigned bits)
{
    if (f->kind != SHM_NODE) return -EINVAL;
    struct shared_file *m = &ipc->shared[f->shm];
    if (cmd == 1034) return m->seals; /* F_GET_SEALS */
    if (!(f->flags & 3) || (m->seals & 1)) return -EPERM;
    /* F_SEAL_FUTURE_WRITE (16) restricts new writers immediately.
     * F_SEAL_WRITE additionally requires all existing mappings to be gone. */
#ifdef NATIVE_DESKTOP
    if (bits & ~(31u | F_SEAL_EXEC)) return -EINVAL;
    /* Only the immutable non-executable mode is supported. A late seal
       on an executable inode would require Linux's other implied seals. */
    if ((bits & F_SEAL_EXEC) && !(m->seals & F_SEAL_EXEC)) return -EOPNOTSUPP;
#else
    if (bits & ~31u) return -EINVAL;
#endif
    if ((bits & 8) && !(m->seals & 8) && m->maps) return -EBUSY;
    m->seals |= bits;
    return 0;
}

/* Ring position and length are committed only after all copies finish.
 * This handles both a wraparound and iovecs shorter than the wrap. */
static void queue_copy(struct channel *q, char *buf, size_t n, size_t offset, int writing)
{
    size_t pos = (q->head + offset) % PIPE_SIZE;
    size_t first = PIPE_SIZE - pos;
    if (first > n) first = n;
    if (writing) {
        memcpy(q->data + pos, buf, first);
        memcpy(q->data, buf + first, n - first);
    } else {
        memcpy(buf, q->data + pos, first);
        memcpy(buf + first, q->data, n - first);
    }
}

static void queue_vectors(struct channel *q, const struct vector *iov, size_t iovlen,
                          size_t total, int writing)
{
    size_t done = 0;
    for (size_t i = 0; i < iovlen && done < total; ++i) {
        size_t n = iov[i].len;
        if (!n) continue;
        if (n > total - done) n = total - done;
        queue_copy(q, (char *)iov[i].base, n, done + (writing ? q->length : 0), writing);
        done += n;
    }
}

static void queue_consume(struct channel *q, size_t n)
{
    q->head = (q->head + n) % PIPE_SIZE;
    q->length -= n;
}

static int vectors_copy(unsigned long addr, size_t count, int writing, size_t *bytes)
{
    if (count > IOV_MAX) return -EINVAL;
    size_t n = count * sizeof(struct vector);
    if (n && !user_ok(addr, n)) return -EFAULT;
    if (n) memcpy(ipc->vectors, (const void *)addr, n);
    *bytes = 0;
    for (size_t i = 0; i < count; ++i) {
        struct vector v = ipc->vectors[i];
        if (v.len && !(writing ? user_ok : user_writable)(v.base, v.len)) return -EFAULT;
        if (v.len > (SIZE_MAX >> 1) - *bytes) return -EINVAL;
        *bytes += v.len;
    }
    return 0;
}

static struct binding *bound_name(const char *p)
{
    if (*p != '/') return NULL;
    for (unsigned i = 0; i < NSOCK; ++i)
        if (!ipc->bindings[i].abstract_len && EQ(ipc->bindings[i].path, p)) return &ipc->bindings[i];
    return NULL;
}

/* Linux pathname sockets leave a directory entry until unlink. A new
 * listener may reuse an unlinked name without disturbing the old peers. */
static const char *socket_entry;
static void list_sockets(const char *dir, void (*emit)(const char *, int))
{
    size_t n = strlen(dir);
    for (unsigned i = 0; i < NSOCK; ++i) {
        const char *path = ipc->bindings[i].path;
        if (ipc->bindings[i].uid != process_ipc_owner()) continue;
        if (!*path || strncmp(path, dir, n)) continue;
        if (n > 1 && path[n] != '/') continue;
        const char *name = path + n + (n > 1);
        if (*name && !strchr(name, '/')) {
            socket_entry = path;
            emit(name, 0);
            socket_entry = NULL;
        }
    }
}

static struct endpoint *new_endpoint(void)
{
    for (unsigned i = 0; i < NSOCK; ++i) {
        struct endpoint *s = &ipc->endpoints[i];
        if (s->state == UNUSED) {
            memset(s, 0, sizeof *s);
            s->state = FRESH;
            s->netns = process_netns();
            s->type = SOCK_STREAM;
            return s;
        }
    }
    return NULL;
}

static void clear_rx(struct endpoint *s)
{
    for (unsigned b = 0; b < s->batches; ++b) release_rights(&s->rights[b]);
    s->batches = 0;
    s->rx.head = s->rx.length = 0;
}

static void queue_close(struct endpoint *s)
{
    if (s->state == UNUSED || s->state == CLOSING) return;
    s->state = CLOSING;
    ipc->closing[ipc->nclosing++] = s;
}

static void close_endpoint(struct endpoint *s)
{
    /* Dropping the last queued reference in clear_rx can finalize another
     * socket. Nested finalizers only enqueue. Keep the consumed prefix until
     * all releases finish, so nclosing stays nonzero throughout this drain.
     * No endpoint is allocated and no other task runs during the drain. */
    unsigned queued = ipc->nclosing;
    queue_close(s);
    if (queued) return;
    for (unsigned n = 0; n < ipc->nclosing; ++n) {
        s = ipc->closing[n];
        while (s->waiting) queue_close(s->pending[--s->waiting]);
        for (unsigned i = 0; i < NSOCK; ++i)
            if (ipc->bindings[i].owner == s) {
                struct binding *b = &ipc->bindings[i];
                if (b->abstract_len) memset(b, 0, sizeof *b);
                else b->owner = NULL;
            }
        if (s->peer) s->peer->peer = NULL;
        clear_rx(s);
        s->state = UNUSED;
    }
    ipc->nclosing = 0;
}

static int install_socket(struct endpoint *s, unsigned flags)
{
    int fd = free_fd(0);
    struct file *f = free_file();
    if (fd < 0 || !f) return -EMFILE;
    *f = (struct file){ .kind = SOCKET_NODE, .refs = 1, .socket = s,
                        .flags = 2 | (flags & NONBLOCK) };
    unsigned index = s - ipc->endpoints;
    _Static_assert(NSOCK <= 1000, "socket decimal names");
    strcpy(f->path, "socket:[");
    char *digits = f->path + 8;
    if (index >= 100) *digits++ = '0' + index / 100;
    *digits++ = '0' + index / 10 % 10;
    *digits++ = '0' + index % 10;
    strcpy(digits, "]");
    current.fd[fd] = (struct descriptor){ f, !!(flags & CLOEXEC) };
    return fd;
}

static void link_endpoints(struct endpoint *a, struct endpoint *b, int peer_pid)
{
    a->state = b->state = CONNECTED;
    a->peer = b;
    b->peer = a;
    a->peer_pid = peer_pid;
    b->peer_pid = process_id();
    /* socketpair or a same-identity pathname connection. Capture the
       credentials even if the peer later exits or its PID is reused. */
    a->peer_uid = b->peer_uid = process_uid();
    a->peer_name = b->name;
    b->peer_name = a->name;
}

static int create_socket(int pair, int family, unsigned type, int protocol, unsigned long dst)
{
    if (family != 1) return -EAFNOSUPPORT; /* AF_UNIX */
    unsigned kind = type & ~(NONBLOCK | CLOEXEC);
    if (kind != SOCK_STREAM &&
        (!pair || (kind != SOCK_DGRAM && kind != SOCK_SEQPACKET))) return -EOPNOTSUPP;
    if (protocol && protocol != 1) return -EPROTONOSUPPORT;
    int fd[2];
    if (pair && !user_writable(dst, sizeof fd)) return -EFAULT;
    struct endpoint *s = new_endpoint();
    if (!s) return -ENOSPC;
    fd[0] = install_socket(s, type);
    if (fd[0] < 0) { close_endpoint(s); return fd[0]; }
    if (!pair) return fd[0];
    struct endpoint *t = new_endpoint();
    fd[1] = t ? install_socket(t, type) : -ENOSPC;
    if (fd[1] < 0) {
        if (t) close_endpoint(t);
        drop(fd[0]);
        return fd[1];
    }
    s->type = t->type = kind;
    link_endpoints(s, t, process_id());
    memcpy((void *)dst, fd, sizeof fd);
    return 0;
}

/* unix_validate_addr adapted from Linux v6.8 net/unix/af_unix.c
 * (Alan Cox and contributors, GPL-2.0-or-later). Our caller checks the
 * length before copying from the guest. The address never goes through
 * string functions for abstract binds, including embedded/trailing NULs. */
static int unix_validate_addr(const struct sockaddr_un *sunaddr, unsigned addr_len)
{
    if (addr_len <= __builtin_offsetof(struct sockaddr_un, sun_path) ||
        addr_len > sizeof(*sunaddr))
        return -EINVAL;
    if (sunaddr->sun_family != 1) return -EINVAL; /* AF_UNIX */
    return 0;
}

static int socket_path(unsigned long addr, unsigned len, struct unix_key *key,
                       char backing[PATH], int binding)
{
    struct sockaddr_un un = {0};
    if (len > sizeof un || len <= sizeof un.sun_family) return -EINVAL;
    if (!user_ok(addr, len)) return -EFAULT;
    memcpy(&un, (const void *)addr, len);
    TRY(unix_validate_addr(&un, len));
    if (!un.sun_path[0]) {
        backing[0] = 0;
        key->len = len - sizeof un.sun_family;
        memcpy(key->path, un.sun_path, key->len);
        return 0;
    }
    /* Ignore unspecified padding after a pathname's first NUL. */
    size_t n = 0;
    while (n < sizeof un.sun_path && un.sun_path[n]) ++n;
    if (n == sizeof un.sun_path) return -ENAMETOOLONG;
    TRY(resolve_socket(un.sun_path, backing, binding));
#ifdef NATIVE_DESKTOP
    /* A reserved Xauthority name cannot double as an AF_UNIX endpoint. */
    TRY(xauth_path(backing));
    if (*backing != '/') return -EACCES;
#endif
    key->len = n + 1;
    memcpy(key->path, un.sun_path, n + 1);
    return 0;
}

static struct binding *socket_binding(const struct unix_key *key, const char *backing,
                                      unsigned netns)
{
    if (*key->path) return bound_name(backing);
    for (unsigned i = 0; i < NSOCK; ++i) {
        struct binding *b = &ipc->bindings[i];
        if (b->abstract_len == key->len && b->owner && b->owner->netns == netns &&
            b->uid == process_ipc_owner() &&
            !memcmp(b->path, key->path, key->len)) return b;
    }
    return NULL;
}

static int socket_bind(struct endpoint *s, unsigned long addr, unsigned len)
{
    if (s->state != FRESH || s->name.len) return -EINVAL;
    struct unix_key key = {0};
    char path[PATH];
    TRY(socket_path(addr, len, &key, path, 1));
    if (*path) {
        if (special(path) || EQ(path, "/run/runit.reboot") || EQ(path, "/etc/runit/reboot"))
            return -EACCES;
        size_t size;
        int kind = inspect(path, &size);
        if (kind >= 0) return -EADDRINUSE;
        if (kind != -ENOENT) return kind;
    } else if (socket_binding(&key, path, s->netns)) return -EADDRINUSE;
    for (unsigned i = 0; i < NSOCK; ++i) {
        struct binding *b = &ipc->bindings[i];
        if (b->path[0] || b->abstract_len) continue;
        if (*path) strcpy(b->path, path);
        else {
            memcpy(b->path, key.path, key.len);
            b->abstract_len = key.len;
        }
        s->name = key;
        b->owner = s;
        b->uid = process_ipc_owner();
#ifdef NATIVE_DESKTOP
        if (*path) notify_created(path, 0);
#endif
        return 0;
    }
    return -ENOSPC;
}

static int socket_listen(struct endpoint *s, unsigned backlog)
{
    if (s->state == CONNECTED || !s->name.len) return -EINVAL;
    s->state = LISTENER;
    s->listener_pid = process_id();
    s->backlog = backlog > BACKLOG ? BACKLOG : (backlog ? backlog : 1);
    return 0;
}

static int socket_connect(struct file *f, unsigned long addr, unsigned len)
{
    struct endpoint *s = f->socket;
    if (s->state != FRESH) return -EISCONN;
    struct unix_key key = {0};
    char backing[PATH];
    TRY(socket_path(addr, len, &key, backing, 0));
    struct binding *b = socket_binding(&key, backing, s->netns);
    if (!b) return *key.path ? -ENOENT : -ECONNREFUSED;
    /* Sharing an AF_UNIX connection also permits SCM_RIGHTS. */
    if (b->uid != process_ipc_owner()) return -EACCES;
    struct endpoint *listener = b->owner;
    if (!listener || listener->state != LISTENER) return -ECONNREFUSED;
    if (listener->waiting >= listener->backlog) return would_block(f, 0);
    struct endpoint *accepted = new_endpoint();
    if (!accepted) return -ENOSPC;
    accepted->netns = listener->netns;
    accepted->passcred = listener->passcred;
    accepted->name = listener->name;
    link_endpoints(s, accepted, listener->listener_pid);
    listener->pending[listener->waiting++] = accepted;
    ++listener->wakes.input;
    ++s->wakes.output;
    return 0;
}

static unsigned address_out(const struct unix_key *name, unsigned long dst, unsigned capacity)
{
    struct sockaddr_un un = { .sun_family = 1 };
    memcpy(un.sun_path, name->path, name->len);
    unsigned n = sizeof un.sun_family + name->len;
    if (capacity) memcpy((void *)dst, &un, capacity < n ? capacity : n);
    return n;
}

static int socket_name(const struct unix_key *name, unsigned long dst, unsigned long length)
{
    unsigned cap;
    if (!user_writable(length, sizeof cap)) return -EFAULT;
    memcpy(&cap, (const void *)length, sizeof cap);
    if (cap > sizeof(struct sockaddr_un)) cap = sizeof(struct sockaddr_un);
    if (cap && !user_writable(dst, cap)) return -EFAULT;
    cap = address_out(name, dst, cap);
    memcpy((void *)length, &cap, sizeof cap);
    return 0;
}

static int socket_accept(struct file *f, unsigned long addr, unsigned long len, unsigned flags)
{
    if (flags & ~(CLOEXEC | NONBLOCK)) return -EINVAL;
    struct endpoint *s = f->socket;
    if (s->state != LISTENER) return -EINVAL;
    if (!s->waiting) return would_block(f, 0);
    struct endpoint *t = s->pending[0];
    if (addr) TRY(socket_name(&t->peer_name, addr, len));
    int fd = install_socket(t, flags);
    if (fd < 0) return fd;
    --s->waiting;
    memmove(s->pending, s->pending + 1, s->waiting * sizeof s->pending[0]);
    return fd;
}

static int socket_eof(const struct endpoint *s)
{
    return s->no_read || (s->type != SOCK_DGRAM && (!s->peer || s->peer->no_write));
}

/* FIONREAD sees only the next record. A zero-byte record is still readable. */
static size_t socket_bytes(const struct endpoint *s)
{
    if (s->type == SOCK_STREAM) return s->rx.length;
    return s->batches ? s->rights[0].packet_length : 0;
}

static int socket_has_data(const struct endpoint *s)
{
    return s->type == SOCK_STREAM ? s->rx.length != 0 : s->batches != 0;
}

static int socket_readable(const struct endpoint *s)
{
    if (s->state == LISTENER) return s->waiting != 0;
    return s->state == CONNECTED && (socket_has_data(s) || socket_eof(s));
}

static short socket_poll(const struct endpoint *s, short events)
{
    short result = socket_readable(s) ? events & (IN | RDNORM) : 0;
    if (s->state == LISTENER) return result;
    if (s->state == FRESH) return HUP | (events & (OUT | WRNORM));
    if (socket_eof(s)) result |= events & RDHUP;
    if ((!s->peer && s->type != SOCK_DGRAM) || (s->no_read && s->no_write)) result |= HUP;
    if (s->no_write || !s->peer || s->peer->no_read ||
        (s->peer->rx.length < PIPE_SIZE && s->peer->batches < MAX_BATCH))
        result |= events & (OUT | WRNORM);
    return result;
}

static int socket_shutdown(struct endpoint *s, unsigned how)
{
    if (how > 2) return -EINVAL;
    if (s->state != CONNECTED) return -ENOTCONN;
    if (how != 1 && !s->no_read) {
        s->no_read = 1;
        clear_rx(s);
        ++s->wakes.input;
        if (s->peer) ++s->peer->wakes.output;
    }
    if (how != 0 && !s->no_write) {
        s->no_write = 1;
        if (s->peer) ++s->peer->wakes.input;
    }
    return 0;
}

static int socket_option(struct endpoint *s, int level, int opt, unsigned long val,
                         unsigned long length, int set)
{
    if (level != 1) return -ENOPROTOOPT;
    if (set) {
        if (opt != 7 && opt != 8 && opt != 12 && opt != 16) return -ENOPROTOOPT;
        unsigned request;
        if (length < sizeof request) return -EINVAL;
        if (!user_ok(val, sizeof request)) return -EFAULT;
        memcpy(&request, (const void *)val, sizeof request);
        if (opt == 12) { /* SO_PRIORITY. Local sockets never enter the NIC queue. */
            if (request > 6 && process_uid()) return -EPERM;
            s->priority = (int)request;
            return 0;
        }
        if (opt == 16) { /* SO_PASSCRED */
            s->passcred = !!request;
            return 0;
        }
        return request <= PIPE_SIZE ? 0 : -ENOSPC;
    }
    int out[3] = {0};
    unsigned bytes = sizeof(int), cap;
    switch (opt) {
    case 3: out[0] = s->type; break; /* SO_TYPE */
    case 4: case 38: break; /* SO_ERROR, SO_PROTOCOL */
    case 7: case 8: out[0] = PIPE_SIZE; break;
    case 12: out[0] = s->priority; break;
    case 16: out[0] = s->passcred; break; /* SO_PASSCRED */
    case 17: /* SO_PEERCRED */
        if (s->state != CONNECTED) return -ENOTCONN;
        out[0] = process_local_pid(s->peer_pid);
        out[1] = process_map_id(s->peer_uid, 0);
        out[2] = process_map_id(s->peer_uid, 1);
        bytes = sizeof out;
        break;
    case 30: out[0] = s->state == LISTENER; break;
    case 39: out[0] = 1; break; /* SO_DOMAIN */
    default: return -ENOPROTOOPT;
    }
    if (!user_writable(length, sizeof cap)) return -EFAULT;
    memcpy(&cap, (const void *)length, sizeof cap);
    if (cap < bytes) bytes = cap;
    if (bytes && !user_writable(val, bytes)) return -EFAULT;
    if (bytes) memcpy((void *)val, out, bytes);
    memcpy((void *)length, &bytes, sizeof bytes);
    return 0;
}

static size_t control_size(int compat)
{
    return compat ? sizeof(struct control32) : sizeof(struct control_header);
}

static size_t control_space(size_t length, int compat)
{
    size_t mask = compat ? 3 : 7;
    return (length + mask) & ~mask;
}

/* Parse control data before acquiring references. Linux accepts CMSG_LEN
 * without the final CMSG_SPACE padding, as used by libwayland-client. */
static int collect_rights(const struct message_io *io, struct rights *r)
{
    const struct message *m = &io->hdr;
    size_t header = control_size(io->compat);
    size_t left = m->controllen;
    if (left > 4096) return -EMSGSIZE;
    if (!left) return 0;
    if (!user_ok(m->control, left)) return -EFAULT;
    const char *p = (const char *)m->control;
    while (left) {
        struct control_header h;
        if (left < header) return -EINVAL;
        if (io->compat) {
            struct control32 c;
            memcpy(&c, p, sizeof c);
            h = (struct control_header){c.length, c.level, c.type};
        } else memcpy(&h, p, sizeof h);
        if (h.length < header || h.length > left) return -EINVAL;
        if (h.level != 1) return -EOPNOTSUPP;
        size_t bytes = h.length - header;
        if (h.type == 2) { /* SCM_CREDENTIALS. Only the current identity is valid. */
            int creds[3];
            if (bytes != sizeof creds) return -EINVAL;
            memcpy(creds, p + header, bytes);
            if (creds[0] != process_local_pid(process_id()) || !process_id_matches(creds[1], 0) ||
                !process_id_matches(creds[2], 1)) return -EPERM;
        } else if (h.type == 1) { /* SCM_RIGHTS */
            if (bytes % sizeof(int)) return -EINVAL;
            /* Linux v6.12 net/core/scm.c:scm_fp_copy (Alexey Kuznetsov,
               GPL-2.0-or-later) bounds the sum across all SCM_RIGHTS headers.
               Delay pinning until every header and descriptor is valid. */
            if (bytes / sizeof(int) > MAX_RIGHTS - r->count)
                return MAX_RIGHTS == SCM_MAX_FD ? -EINVAL : -EMSGSIZE;
            for (size_t i = 0; i < bytes; i += sizeof(int)) {
                int fd;
                memcpy(&fd, p + header + i, sizeof fd);
                struct file *f = get(fd);
                if (!f) return -EBADF;
#ifdef NATIVE_DESKTOP
                if (f->kind == SHM_NODE && ipc->shared[f->shm].xauth_owner) return -EACCES;
#endif
                if (f->kind == EPOLL_NODE ||
                    (f->kind == SOCKET_NODE && f->socket->state != CONNECTED))
                    return -EOPNOTSUPP;
                r->index[r->count++] = (uint16_t)(f - files);
            }
        } else return -EOPNOTSUPP;
        size_t space = control_space(h.length, io->compat);
        if (space >= left) break;
        left -= space;
        p += space;
    }
    return 0;
}

/* Only queued file references retain connected sockets. Peer pointers do
 * not. Mark at insertion to bound the worklist even for repeated rights. */
static void queue_sockets(const struct rights *r, unsigned *count)
{
    for (unsigned i = 0; i < r->count; ++i) {
        const struct file *f = right_file(r, i);
        if (f->kind != SOCKET_NODE) continue;
        const struct endpoint *s = f->socket;
        unsigned index = s - ipc->endpoints;
        if (ipc->seen[index]) continue;
        ipc->seen[index] = 1;
        ipc->walk[(*count)++] = s;
    }
}

static int reaches_socket(const struct rights *r, const struct endpoint *target)
{
    unsigned count = 0;
    memset(ipc->seen, 0, sizeof ipc->seen);
    queue_sockets(r, &count);
    for (unsigned i = 0; i < count; ++i) {
        const struct endpoint *s = ipc->walk[i];
        if (s == target) return 1;
        for (unsigned j = 0; j < s->batches; ++j)
            queue_sockets(&s->rights[j], &count);
    }
    return 0;
}

/* Both ABIs use int payloads. Only cmsg_len and alignment differ. The
 * caller checked room for a complete header before installing any fd. */
static size_t put_control(char *dst, size_t capacity, int compat, int type,
                          const void *payload, size_t bytes)
{
    size_t header = control_size(compat);
    if (capacity < header) return 0;
    size_t length = header + bytes;
    if (length > capacity) length = capacity;
    size_t used = control_space(length, compat);
    if (used > capacity) used = capacity;
    memset(dst, 0, used);
    if (compat) {
        struct control32 h = {(uint32_t)length, 1, type};
        memcpy(dst, &h, sizeof h);
    } else {
        struct control_header h = {length, 1, type};
        memcpy(dst, &h, sizeof h);
    }
    memcpy(dst + header, payload, length - header);
    return used;
}

/* Return as many descriptors as fit, flag truncation, and never leak
 * undelivered references. Peeking installs fresh fds but keeps the batch. */
static size_t deliver_control(struct endpoint *s, struct message_io *io, unsigned flags)
{
    struct message *m = &io->hdr;
    const struct rights *r = s->rights;
    size_t header = control_size(io->compat);
    size_t space = m->controllen, prefix = 0;
    char *dst = (char *)m->control;
    if (s->passcred) {
        int creds[3] = {process_local_pid(r->sender), process_map_id(r->sender_uid, 0),
                        process_map_id(r->sender_uid, 1)};
        if (space < header + sizeof creds) m->flags |= MSG_CTRUNC;
        if (space < header) return 0;
        prefix = put_control(dst, space, io->compat, 2, creds, sizeof creds);
        dst += prefix;
        space -= prefix;
    }
    int ids[MAX_RIGHTS];
    unsigned count = 0;
    while (count < r->count && header + (count + 1) * sizeof(int) <= space) {
        /* No earlier slot can become free during this syscall. */
        int fd = free_fd(count ? ids[count - 1] + 1 : 0);
        if (fd < 0) break;
        struct file *file = right_file(r, count);
#ifdef NATIVE_DESKTOP
        /* A console process cannot lend a device to a restricted client
           through a same-UID socket, even via a nested queued endpoint. */
        if (process_uid() && !process_console_user() &&
            (file->kind == FB_NODE || file->kind == INPUT_NODE || file->kind == TTY_NODE))
            break;
#endif
        ++file->refs;
        current.fd[fd] = (struct descriptor){ file, !!(flags & MSG_CMSG_CLOEXEC) };
        ids[count++] = fd;
    }
    if (count < r->count) m->flags |= MSG_CTRUNC;
    if (!count) return prefix;
    return prefix + put_control(dst, space, io->compat, 1, ids, count * sizeof(int));
}

static void consume_socket(struct endpoint *s, size_t n, int delivered)
{
    int full = s->rx.length == PIPE_SIZE || s->batches == MAX_BATCH;
    if (delivered) {
        struct rights *r = s->rights;
        release_rights(r);
        /* A short stream read consumes descriptors just once. The sender
           still applies to every remaining byte up to the next boundary. */
        if (s->type != SOCK_STREAM || n == s->rx.length ||
            (s->batches > 1 && n == r[1].skip)) {
            --s->batches;
            memmove(r, r + 1, s->batches * sizeof *r);
        } else r->count = 0;
    }
    if (s->type == SOCK_STREAM)
        for (unsigned i = 0; i < s->batches; ++i)
            if (s->rights[i].skip) s->rights[i].skip -= n;
    queue_consume(&s->rx, n);
    if (full && s->peer && s->rx.length < PIPE_SIZE && s->batches < MAX_BATCH)
        ++s->peer->wakes.output;
}

/* Shared path for read[v], write[v], recv[from|msg] and send[to|msg].
 * A stream may be partial but cannot cross an ancillary boundary. A record
 * must fit in full on send and is consumed as a unit even on a short read. */
static long stream_io(struct file *f, const struct vector *iov, size_t iovlen, size_t total,
                      int writing, unsigned flags, struct message_io *io)
{
    struct message *m = io ? &io->hdr : NULL;
    struct endpoint *s = f->socket;
    if (s->state != CONNECTED) return -ENOTCONN;
    /* Linux tolerates MSG_CMSG_CLOEXEC on sendmsg (e.g. Firefox's Wayland
     * proxy). Only the receiving call controls the new descriptor flags. */
    unsigned allowed = MSG_DONTWAIT | MSG_NOSIGNAL | MSG_CMSG_CLOEXEC |
                       (writing ? MSG_MORE : MSG_PEEK | MSG_WAITALL);
    int packet = s->type != SOCK_STREAM;
    if (packet) allowed |= writing ? MSG_EOR : MSG_TRUNC;
    if (flags & ~allowed) return -EOPNOTSUPP;
    if (!packet && !total) {
        if (m && !writing) m->controllen = 0;
        return 0;
    }
    struct rights outgoing = {0};
    struct endpoint *dest = writing ? s->peer : s;
    int deliver = 0;
    size_t consumed = 0;
    if (writing) {
        if (!dest && s->type == SOCK_DGRAM) return -ECONNREFUSED;
        if (!dest || s->no_write || dest->no_read) return -EPIPE;
        if (packet && total > PIPE_SIZE) return -EMSGSIZE;
        struct pending_send *pending = m ? &ipc->pending[process_slot()] : NULL;
        if (pending && pending->saved) outgoing = pending->batch;
        else if (m) TRY(collect_rights(io, &outgoing));
        size_t room = PIPE_SIZE - dest->rx.length;
        if ((packet ? total > room : !room) || dest->batches == MAX_BATCH) {
            int rc = would_block(f, flags);
            /* Only retain references on the first blocking return. Never
             * pin on EAGAIN or look up fd numbers again after a retry. */
            if (rc == VFS_RETRY && pending && !pending->saved) {
                retain_rights(&outgoing);
                pending->batch = outgoing;
                pending->saved = 1;
            }
            return rc;
        }
        if (outgoing.count && reaches_socket(&outgoing, dest)) return -ELOOP;
        if (total > room) total = room;
    } else {
        if (!socket_has_data(s)) {
            if (!socket_eof(s)) return would_block(f, flags);
            if (m) m->controllen = 0;
            return 0;
        }
        if (packet) {
            consumed = socket_bytes(s);
            if (total < consumed && m) m->flags |= MSG_TRUNC;
            if (total > consumed) total = consumed;
            deliver = 1;
        } else {
            if (total > s->rx.length) total = s->rx.length;
            deliver = s->batches && !s->rights[0].skip;
            if (s->batches > (unsigned)deliver && total > s->rights[deliver].skip)
                total = s->rights[deliver].skip;
            consumed = total;
        }
    }

    struct channel *q = &dest->rx;
    queue_vectors(q, iov, iovlen, total, writing);
    if (writing) {
        outgoing.sender = process_id();
        outgoing.sender_uid = process_uid();
        if (packet || outgoing.count || !dest->batches ||
            dest->rights[dest->batches - 1].sender != outgoing.sender ||
            dest->rights[dest->batches - 1].sender_uid != outgoing.sender_uid) {
            if (packet) outgoing.packet_length = total;
            else outgoing.skip = q->length;
            /* The queue owns its own references. The scheduler releases
             * any temporary pins once this syscall completes. */
            retain_rights(&outgoing);
            dest->rights[dest->batches++] = outgoing;
        }
        q->length += total;
        ++dest->wakes.input; /* includes a zero-length packet */
    } else {
        if (m) m->controllen = deliver ? deliver_control(s, io, flags) : 0;
#if defined(NATIVE_DESKTOP) && defined(NATIVE_DIAGNOSTICS)
        /* Record the length and translated sender of fixed-size startup
           packets, never their payload or a descriptor number. */
        if (packet && s->type == SOCK_SEQPACKET && s->passcred && m &&
            !(flags & MSG_PEEK) && consumed >= 10 && consumed <= 12 && process_mntns()) {
            extern void process_vm_packet(unsigned, int, unsigned);
            unsigned bad = (!!(m->flags & (MSG_TRUNC | MSG_CTRUNC))) |
                           (!!s->rights[0].count << 1) | ((!m->controllen) << 2);
            process_vm_packet((unsigned)consumed, process_local_pid(s->rights[0].sender), bad);
        }
#endif
        if (!(flags & MSG_PEEK)) consume_socket(s, consumed, deliver);
        if (flags & MSG_TRUNC) return consumed;
    }
    return total;
}

#ifdef NATIVE_DESKTOP
static int message_vectors32(const struct message *m, int writing, size_t *bytes)
{
    if (m->iovlen > IOV_MAX) return -EMSGSIZE;
    size_t n = m->iovlen * sizeof(struct vector32);
    if (n && !user_ok(m->iov, n)) return -EFAULT;
    *bytes = 0;
    for (size_t i = 0; i < m->iovlen; ++i) {
        struct vector32 v;
        memcpy(&v, (const void *)(m->iov + i * sizeof v), sizeof v);
        if (v.len > 0x7ffff000u - *bytes) return -EINVAL;
        if (v.len && !(writing ? user_ok : user_writable)(v.base, v.len)) return -EFAULT;
        ipc->vectors[i] = (struct vector){v.base, v.len};
        *bytes += v.len;
    }
    return 0;
}
#endif

/* Validate all output ranges and snapshot the iovecs before stream_io
 * can consume bytes, install rights or write over overlapping user data. */
#ifdef NATIVE_DESKTOP
static long ip_receive_error(struct file *, struct message_io *);
static long ip_vectors(struct file *, const struct vector *, size_t, size_t, int, unsigned, struct message *);
#endif
static long message_transfer(struct file *f, struct message_io *io, unsigned flags,
                             int writing)
{
    struct message *m = &io->hdr;
    if (writing && f->kind == SOCKET_NODE && m->name && m->namelen) return -EISCONN;
    if (!writing) {
        if (m->controllen && !user_writable(m->control, m->controllen)) return -EFAULT;
        if (m->namelen > sizeof(struct sockaddr_un)) m->namelen = sizeof(struct sockaddr_un);
        if (m->name && m->namelen && !user_writable(m->name, m->namelen)) return -EFAULT;
        m->flags = flags & MSG_CMSG_CLOEXEC;
    }
    size_t total;
#ifdef NATIVE_DESKTOP
    if (io->compat) TRY(message_vectors32(m, writing, &total));
    else
#endif
        TRY(vectors_copy(m->iov, m->iovlen, writing, &total));
#ifdef NATIVE_DESKTOP
    if (f->kind == INET_NODE && !writing && (flags & 0x2000)) /* MSG_ERRQUEUE */
        return ip_receive_error(f, io);
    if (f->kind == INET_NODE)
        return ip_vectors(f, ipc->vectors, m->iovlen, total, writing, flags, m);
#endif
    long rc = stream_io(f, ipc->vectors, m->iovlen, total, writing, flags, io);
    if (rc >= 0 && !writing) {
        /* Unbound AF_UNIX packet pairs have no sender pathname. */
        m->namelen = m->name && f->socket->type == SOCK_STREAM ?
            address_out(&f->socket->peer_name, m->name, m->namelen) : 0;
    }
    return rc;
}

static long socket_message(struct file *f, unsigned long addr, unsigned flags, int writing)
{
    struct message_io io = {0};
    if (!user_ok(addr, sizeof io.hdr) || (!writing && !user_writable(addr, sizeof io.hdr)))
        return -EFAULT;
    memcpy(&io.hdr, (const void *)addr, sizeof io.hdr);
    long rc = message_transfer(f, &io, flags, writing);
    if (rc >= 0 && !writing) memcpy((void *)addr, &io.hdr, sizeof io.hdr);
    return rc;
}

#ifdef NATIVE_DESKTOP
long vfs_compat_msg(int fd, unsigned long addr, unsigned flags, int writing)
{
    struct file *f = get(fd);
    if (!f) return -EBADF;
    if (f->kind != SOCKET_NODE && f->kind != INET_NODE) return -ENOTSOCK;
    struct message32 u;
    if (addr > UINT32_MAX - (sizeof u - 1) || !user_ok(addr, sizeof u) ||
        (!writing && !user_writable(addr, sizeof u))) return -EFAULT;
    memcpy(&u, (const void *)addr, sizeof u);
    struct message_io io = {
        .compat = 1,
        .hdr = { .name = u.name, .namelen = u.namelen, .iov = u.iov, .iovlen = u.iovlen,
                 .control = u.control, .controllen = u.controllen }
    };
    long rc = message_transfer(f, &io, flags, writing);
    if (rc >= 0 && !writing) {
        /* All metadata stayed in the kernel. Return only Linux's output
         * fields, never 64-bit addresses, padding or an internal ABI tag. */
        u.namelen = io.hdr.namelen;
        u.controllen = io.hdr.controllen;
        u.flags = io.hdr.flags;
        memcpy((void *)(addr + offsetof(struct message32, namelen)), &u.namelen, sizeof u.namelen);
        memcpy((void *)(addr + offsetof(struct message32, controllen)), &u.controllen,
               sizeof u.controllen);
        memcpy((void *)(addr + offsetof(struct message32, flags)), &u.flags, sizeof u.flags);
    }
    return rc;
}
#endif

static long socket_call(long nr, int fd, unsigned long b, unsigned long c, unsigned long d,
                        unsigned long e, unsigned long h)
{
    if (nr == 41 || nr == 53) return create_socket(nr == 53, fd, b, c, d);
    struct file *f = get(fd);
    if (!f) return -EBADF;
    if (f->kind != SOCKET_NODE) return -ENOTSOCK;
    struct endpoint *s = f->socket;
    switch (nr) {
    case 42: return socket_connect(f, b, c);
    case 43: case 288: return socket_accept(f, b, c, nr == 288 ? d : 0);
    case 44: case 45: { /* sendto / recvfrom */
        int writing = nr == 44;
        if (writing && e && h) return -EISCONN;
        if (c && !(writing ? user_ok : user_writable)(b, c)) return -EFAULT;
        struct vector v = { b, c };
        if (writing || !e) return stream_io(f, &v, 1, c, writing, d, NULL);
        unsigned len;
        if (!user_writable(h, sizeof len)) return -EFAULT;
        memcpy(&len, (const void *)h, sizeof len);
        if (len > sizeof(struct sockaddr_un)) len = sizeof(struct sockaddr_un);
        if (len && !user_writable(e, len)) return -EFAULT;
        long rc = stream_io(f, &v, 1, c, 0, d, NULL);
        if (rc >= 0) {
            len = s->type == SOCK_STREAM ? address_out(&s->peer_name, e, len) : 0;
            memcpy((void *)h, &len, sizeof len);
        }
        return rc;
    }
    case 46: case 47: return socket_message(f, b, c, nr == 46);
    case 48: return socket_shutdown(s, b);
    case 49: return socket_bind(s, b, c);
    case 50: return socket_listen(s, b);
    case 51: return socket_name(&s->name, b, c);
    case 52: return s->state != CONNECTED ? -ENOTCONN : socket_name(&s->peer_name, b, c);
    case 54: case 55: return socket_option(s, b, c, d, e, nr == 54);
    default: return -ENOSYS;
    }
}

/* Semantics follow Linux v6.8 fs/eventpoll.c (ep_poll_callback, ep_modify,
 * ep_send_events), fs/eventfd.c and fs/pipe.c. The kernel is serialized.
 * Producers record wakeups in O(1). Only poll/wait scans a requested set.
 * A watch is identified by (open description, original descriptor number).
 * Watches neither pin open descriptions nor permit nesting. */
static short file_poll(struct file *f, short events);

static struct ep_wakes ep_wakes_for(struct file *f)
{
    if (f->kind == SOCKET_NODE) return f->socket->wakes;
#ifdef NATIVE_DESKTOP
    if (f->kind == INET_NODE) {
        struct ep_wakes w = ipc->file_wakes[f - files];
        w.input += inet_generation(f->inet.id, 0);
        w.output += inet_generation(f->inet.id, 1);
        return w;
    }
#endif
    if (f->kind == PIPE_NODE) return ipc->pipe_wakes[f->pipe - ipc->pipes];
    return ipc->file_wakes[f - files];
}

/* Non-IPC input can arrive on a later timer or network tick. Remember a
 * successful drain or a would-block result before the next epoll scan.
 * An ordinary partial read, peek or permanently readable EOF is not an edge. */
static long ep_after_io(struct file *f, long result, int writing)
{
    if (!ipc->subscribers[f - files]) return result;
    if (result < 0 && result != -EAGAIN && result != VFS_RETRY) return result;
    short bit = writing ? OUT : IN;
    if (!(file_poll(f, bit) & bit)) {
        struct ep_wakes *wakes = &ipc->file_wakes[f - files];
        if (writing) ++wakes->output;
        else ++wakes->input;
    }
    return result;
}

static uint64_t ep_bit(const struct pollset *set)
{
    return UINT64_C(1) << (set - ipc->sets);
}

/* Store a dense prefix. Browser workers typically watch only a handful of
 * fds. Preserve the next ready position when a watch disappears. */
static void remove_watch(struct pollset *set, unsigned slot)
{
    --set->count;
    if (slot < set->count)
        memmove(&set->watch[slot], &set->watch[slot + 1],
                (set->count - slot) * sizeof *set->watch);
    if (set->cursor > slot) --set->cursor;
    if (set->cursor >= set->count) set->cursor = 0;
}

static void unwatch(struct file *f)
{
    if (f->kind == EPOLL_NODE) {
        struct pollset *set = f->set;
        uint64_t keep = ~ep_bit(set);
        for (unsigned i = 0; i < set->count; ++i)
            ipc->subscribers[set->watch[i].file - files] &= keep;
        return;
    }
    uint64_t mask = ipc->subscribers[f - files];
    ipc->subscribers[f - files] = 0;
    while (mask) {
        struct pollset *set = &ipc->sets[__builtin_ctzll(mask)];
        mask &= mask - 1;
        for (unsigned j = set->count; j; --j)
            if (set->watch[j - 1].file == f) remove_watch(set, j - 1);
    }
}

static int epoll_open(int flags)
{
    if (flags & ~CLOEXEC) return -EINVAL;
    int fd = free_fd(0);
    struct file *f = free_file();
    if (fd < 0 || !f) return -EMFILE;
    for (unsigned i = 0; i < NSETS; ++i) {
        struct pollset *set = &ipc->sets[i];
        if (set->used) continue;
        set->count = set->cursor = 0;
        set->used = 1;
        *f = (struct file){ .kind = EPOLL_NODE, .refs = 1, .flags = 2, .set = set };
        strcpy(f->path, "anon_inode:[eventpoll]");
        current.fd[fd] = (struct descriptor){ f, !!flags };
        return fd;
    }
    return -ENOSPC;
}

static int epoll_control(int epfd, int op, int fd, unsigned long addr)
{
    struct file *e = get(epfd), *f = get(fd);
    if (!e || !f) return -EBADF;
    if (e->kind != EPOLL_NODE || e == f || op < 1 || op > 3) return -EINVAL;
    if (f->kind == EPOLL_NODE) return -EOPNOTSUPP;
    if (f->kind != SOCKET_NODE && f->kind != INET_NODE && f->kind != PIPE_NODE && f->kind != TTY_NODE &&
        f->kind != INPUT_NODE && f->kind != EVENT_NODE && f->kind != SIGNAL_NODE &&
        f->kind != INOTIFY_NODE) return -EPERM;
    struct poll_event event = {0};
    if (op != 2) {
        if (!user_ok(addr, sizeof event)) return -EFAULT;
        memcpy(&event, (const void *)addr, sizeof event);
        if (event.events & ~(IN | OUT | ERR | HUP | RDNORM | WRNORM | RDHUP | 2u |
                             WATCH_ONESHOT | WATCH_EDGE))
            return -EOPNOTSUPP;
    }
    struct pollset *set = e->set;
    for (unsigned i = 0; i < set->count; ++i) {
        struct watch *w = &set->watch[i];
        if (w->file != f || w->fd != fd) continue;
        if (op == 1) return -EEXIST;
        if (op == 2) {
            remove_watch(set, i);
            /* A duplicated fd may still name the same open description. */
            for (unsigned j = 0; j < set->count; ++j)
                if (set->watch[j].file == f) return 0;
            ipc->subscribers[f - files] &= ~ep_bit(set);
        } else {
            /* MOD rearms even when the file is continuously ready. */
            *w = (struct watch){ .file = f, .fd = fd, .event = event };
        }
        return 0;
    }
    if (op != 1) return -ENOENT;
    if (set->count == NWATCH) return -ENOSPC;
    set->watch[set->count++] = (struct watch){ .file = f, .fd = fd, .event = event };
    ipc->subscribers[f - files] |= ep_bit(set);
    return 0;
}

static int epoll_scan(struct pollset *set, unsigned long dst, int limit)
{
    unsigned index = set->cursor;
    int count = 0;
    for (unsigned i = 0; i < set->count; ++i) {
        struct watch *w = &set->watch[index];
        if (++index == set->count) index = 0;
        if (w->delivered == WATCH_DISARMED) continue;
        struct poll_event out = w->event;
        uint16_t ready = (uint16_t)file_poll(w->file, (short)out.events);
        unsigned flags = w->event.events;
        struct ep_wakes now = {0};
        if (flags & WATCH_EDGE) {
            /* Withdrawn readiness is no longer latched. New arrivals can
               also wake a queue which was never observed to be empty. */
            w->delivered &= ready;
            if (!ready) continue;
            now = ep_wakes_for(w->file);
            if (!(ready & ~w->delivered) &&
                !((ready & (IN | RDNORM | HUP)) && now.input != w->seen.input) &&
                !((ready & (OUT | WRNORM | ERR)) && now.output != w->seen.output))
                continue;
        }
        if (!ready) continue;
        if (!limit) return 1; /* poll(epfd) never consumes or disarms */
        out.events = ready;
        memcpy((void *)dst, &out, sizeof out);
        if (flags & WATCH_ONESHOT) w->delivered = WATCH_DISARMED;
        else if (flags & WATCH_EDGE) {
            w->delivered = ready;
            w->seen = now;
        }
        dst += sizeof out;
        set->cursor = index;
        if (++count == limit) break;
    }
    return count;
}

#ifdef NATIVE_DESKTOP
/* The scheduler can check a sleeping epoll instance without installing
 * another process's page tables or copying anything to a user pointer.
 * All open descriptions are stable during this single-CPU kernel call.
 * A signal descriptor depends on the waiting thread, and console and
 * device polling may have side effects. Leave those on the full path. */
static int independent_poll(struct file *f)
{
    switch (f->kind) {
    case SOCKET_NODE: case INET_NODE: case PIPE_NODE:
    case EVENT_NODE: case INOTIFY_NODE:
        return 1;
    default: return 0;
    }
}

/* Only a pinned, still-blocking file with a context-independent empty
 * read queue can sleep. Readiness is distinct from poll here: a named
 * FIFO with no writer can return EOF without ever reporting POLLHUP. */
int vfs_read_idle(unsigned leader, int fd, unsigned long token)
{
    if (!token || leader >= VFS_SLOTS || (unsigned)fd >= NFD) return 0;
    struct file *f = contexts[leader].fd[fd].file;
    if (!f || f->token != token || (f->flags & (NONBLOCK | PATH_ONLY))) return 0;
    switch (f->kind) {
    case PIPE_NODE: return f->pipe->writers && !f->pipe->length;
    case EVENT_NODE: return !f->counter;
    case INOTIFY_NODE: return !table->notify[f->device].pending;
    case SOCKET_NODE:
        return f->socket->state == CONNECTED && !socket_readable(f->socket);
    default: return 0;
    }
}

int vfs_poll_idle(unsigned leader, int fd, short events)
{
    if (fd < 0) return 1;
    if (leader >= VFS_SLOTS || fd >= NFD) return 0;
    struct file *f = contexts[leader].fd[fd].file;
    return f && independent_poll(f) && !file_poll(f, events);
}

int vfs_epoll_idle(unsigned leader, int fd, unsigned long token)
{
    if (leader >= VFS_SLOTS || (unsigned)fd >= NFD || !token) return 0;
    struct file *f = contexts[leader].fd[fd].file;
    if (!f || f->kind != EPOLL_NODE || f->token != token) return 0;
    struct pollset *set = f->set;
    for (unsigned i = 0; i < set->count; ++i) {
        struct watch *w = &set->watch[i];
        if (w->delivered == WATCH_DISARMED) continue;
        if (!independent_poll(w->file)) return 0;
    }
    /* limit=0 preserves edge/oneshot notifications for the real wait. */
    return epoll_scan(set, 0, 0) == 0;
}
#endif

int vfs_epoll(int fd, unsigned long dst, int maxevents)
{
    struct file *f = get(fd);
    if (!f) return -EBADF;
    if (f->kind != EPOLL_NODE || maxevents <= 0 ||
        (unsigned)maxevents > 0x7fffffffu / sizeof(struct poll_event)) return -EINVAL;
    if (maxevents > NWATCH) maxevents = NWATCH;
    if (!user_writable(dst, maxevents * sizeof(struct poll_event))) return -EFAULT;
    return epoll_scan(f->set, dst, maxevents);
}
