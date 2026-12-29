/* SPDX-License-Identifier: GPL-2.0-only */
/* Linux x86-64 file ABI for ext2, read-only package images and devices. */
#include "vfs.h"
#include "arch.h"
#include "display.h"
#include "fbdev.h"
#include "framebuffer.h"
#include "fb_draw.h"
#include "fb3d.h"
#include "svga.h"
#include "fs.h"
#ifdef NATIVE_DESKTOP
#include "home.h"
#include "net.h"
#endif
#include "input.h"
#include "kernel.h"
#include "packages.h"
#include "string.h"
#include <stddef.h>
#include <stdint.h>

#include "runtime.h"

enum {
    EPERM = 1, ENOENT = 2, EIO = 5, ENOEXEC = 8, EBADF = 9, EAGAIN = 11, EACCES = 13, EFAULT = 14, EBUSY = 16, EEXIST = 17,
    ENODEV = 19, ENOTDIR = 20, EISDIR = 21, EINVAL = 22, EMFILE = 24, ENOTTY = 25,
    EFBIG = 27, ENOSPC = 28, ESPIPE = 29, EROFS = 30, EPIPE = 32, ERANGE = 34, ENAMETOOLONG = 36,
    ENOSYS = 38, ELOOP = 40, EOPNOTSUPP = 95
};
enum {
#ifdef NATIVE_DESKTOP
    NOPEN = 1024,
#else
    NOPEN = 96,
#endif
    NFD = VFS_FD_LIMIT, PATH = 512, CWD = -100, EMPTY_PATH = 0x1000,
    CREATE = 0100, EXCL = 0200, TRUNC = 01000, APPEND = 02000,
    NONBLOCK = 04000, PACKET_PIPE = 040000, DIRECTORY = 0200000, NOFOLLOW = 0400000, CLOEXEC = 02000000,
    PATH_ONLY = 010000000
};
enum kind {
    FILE_NODE, DIR_NODE, TTY_NODE, NULL_NODE, URANDOM_NODE, COMMAND, LINK_NODE, PIPE_NODE,
    PACKAGE_NODE, FB_NODE, INPUT_NODE, SHM_NODE, SOCKET_NODE, EPOLL_NODE, EVENT_NODE, PROC_NODE, INET_NODE,
    RENDER_NODE, SIGNAL_NODE, NS_NODE, INOTIFY_NODE,
#ifdef NATIVE_DESKTOP
    SYSFS_NODE, SOCKET_PATH_NODE,
#endif
};
enum { IN = 1, OUT = 4, ERR = 8, HUP = 16, NVAL = 32, RDNORM = 64, WRNORM = 256,
       RDHUP = 0x2000 };
#ifdef NATIVE_DESKTOP
enum { NPIPE = 64, PIPE_SIZE = 65536 };
#else
enum { NPIPE = 16, PIPE_SIZE = 65536 };
#endif
/* Like Linux fs/pipe.c, each write allocates page-sized buffers. Keep
 * the payload contiguous in the existing channel ring. Boundaries need
 * only 16 lengths, the offset into the first page, and one mode bit
 * per page. Stream sockets do not use these records. */
enum { PIPE_CHUNK = 4096, PIPE_SLOTS = PIPE_SIZE / PIPE_CHUNK, PACKET_END = 0x8000 };
struct pipe_chunks {
    uint16_t size[PIPE_SLOTS], offset;
    unsigned char head, used, limit;
};
struct channel {
    unsigned readers, writers;
    size_t head, length;
    char data[PIPE_SIZE];
};

#define TRY(expr) do { int rc_ = (expr); if (rc_ < 0) return rc_; } while (0)
#define EQ(s,t) (strcmp((s),(t)) == 0)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static int status(int fs_result)
{
    static const int errors[] = {0, EIO, EIO, EIO, ENOENT, ENOTDIR, EEXIST,
                                 ENOSPC, EOPNOTSUPP, ENAMETOOLONG, EISDIR};
    return fs_result < 0 && fs_result >= -10 ? -errors[-fs_result] : fs_result;
}

/* Duplicates and inherited descriptors share offsets and status flags.
 * Close-on-exec and the working directory belong to the calling process. */
struct file {
    unsigned refs, flags, lock;
#ifdef NATIVE_DESKTOP
    unsigned fifo_epoch, mnt_id, mnt_serial, home_root;
    unsigned removed_ino, removed_mode, removed_uid; /* held Home directory */
    uint64_t userns_serial; /* namespace observed at proc open */
#endif
    uint64_t proc_tag;
    unsigned long token;
    enum kind kind;
    union { unsigned shm, inet_ino; int semaphore; };
    union {
        uint64_t counter, signal_mask;
        size_t pos;
        struct channel *pipe;
        struct endpoint *socket;
        struct pollset *set;
        int device;
#ifdef NATIVE_DESKTOP
        struct { int id, type; } inet;
#endif
    };
    char path[PATH];
};
struct descriptor { struct file *file; int cloexec; };
struct context {
    struct descriptor fd[NFD];
    char cwd[PATH];
    uint64_t cwd_tag;
    unsigned detached_cwd;
#ifdef NATIVE_DESKTOP
    unsigned home_cwd, home_root;
    uint64_t xauth; /* X11 authority inode inherited by fork */
    uint64_t empty_root; /* generation of the proc fdinfo owner */
    /* A proc exe link names a mount, not just its backing string. */
    unsigned exe_serial, exe_mount, next_exe_mount;
    /* Private cwd backing when a mount gives it a different name. Kept in
       the shared fs context across exec and copied by vfs_fork. */
    char cwd_alias[PATH];
#endif
};
static uint64_t generation[VFS_SLOTS], next_generation;
#ifdef NATIVE_DESKTOP
/* Half-open byte ranges, keyed by home inode and owning process.
   A change can split one range into up to three. Stage it before commit. */
enum { NLOCK = 384 };
struct record_lock {
    unsigned long first, end;
    int ino, pid, type;
};
struct fifo {
    uint64_t ino;
    unsigned mode, readers, writers;
    int ipc_uid;
    char path[PATH];
};
struct guest_link { char path[PATH], target[PATH]; uint32_t ino; int ipc_uid; };
struct fifo_wait { struct file *file; int cloexec; unsigned epoch; };
static void fifo_cancel(unsigned slot);
/* Per-open inotify state shares the existing supervisor-only file pool.
 * One extra record is reserved for reporting queue overflow. */
enum { IN_GROUPS = 24, IN_MARKS = 64, IN_QUEUE = 128 };
struct in_header { int32_t wd; uint32_t mask, cookie, len; };
struct in_record { struct in_header header; char name[256]; };
struct in_mark { char path[PATH]; int wd, dir; unsigned mask; };
struct in_group {
    unsigned next, count, pending, head, overflow, bytes;
    int uid;
    struct in_mark marks[IN_MARKS];
    struct in_record queue[IN_QUEUE + 1];
};
static void notify_created(const char *path, int directory);
static int xauth_path(char *path);
static void xauth_exit(void);
struct posix_key { char name[256]; int uid; unsigned mode; uint64_t ino; };
struct desktop_files {
    struct posix_key names[512];
    struct context tasks[VFS_SLOTS];
    struct file open[NOPEN];
    struct fifo fifos[NPIPE];
    struct guest_link links[64];
    struct fifo_wait fifo_waits[VFS_SLOTS];
    unsigned nlocks;
    struct record_lock locks[NLOCK], staged[NLOCK + 2];
    uint32_t watching, move_cookie;
    struct in_group notify[IN_GROUPS];
};
_Static_assert(VFS_FILES_START < VFS_HOME_START &&
               sizeof(struct desktop_files) <= VFS_HOME_START - VFS_FILES_START,
               "desktop file tables must precede shared memory");
static struct desktop_files *const table = (void *)VFS_FILES_START;
#define contexts (table->tasks)
static struct file *const files = ((struct desktop_files *)VFS_FILES_START)->open;
#else
static struct context contexts[VFS_SLOTS];
static struct file files[NOPEN];
#endif
static unsigned active_slot;
#define current (contexts[active_slot])
/* Missing optional data disk: the boot archive remains a complete namespace.
   An actual I/O failure after a successful mount must still propagate EIO. */
static int archive_only;

static struct file *get(int fd)
{
    return (unsigned)fd < NFD ? current.fd[fd].file : NULL;
}

/* A thread sleeping on a descriptor must never repeat an I/O operation
 * on a replacement file after a sibling does close/open or dup2. Tokens
 * identify open descriptions, so ordinary dup does not invalidate one. */
unsigned long vfs_fd_token(int fd)
{
    struct file *f = get(fd);
    if (!f) return 0;
    if (!f->token) f->token = ++next_generation;
    return f->token;
}

#ifdef NATIVE_DESKTOP
static int beneath(const char *p, const char *prefix)
{
    size_t n = strlen(prefix);
    return !strncmp(p, prefix, n) && (!p[n] || p[n] == '/');
}

/* Linux v6.12 drivers/base/cpu.c, cpu_attrs and show_cpus_attr (GPL-2.0).
 * A cpulist names logical CPUs known to this kernel. Usherb starts only
 * CPU 0 and has no AP startup or hotplug, matching sched_getaffinity,
 * getcpu and /proc/cpuinfo. CPUID topology is not the online CPU set.
 * Only resolved backing names reach this table, never mount aliases. */
enum { SYSFS_DEV = 11 };
static const char cpu_list[] = "0\n";
static const struct sysfs_entry {
    const char *path, *value;
} sysfs_base[] = {
    { "/sys", NULL },
    { "/sys/devices", NULL },
    { "/sys/devices/system", NULL },
    { "/sys/devices/system/cpu", NULL },
    { "/sys/devices/system/cpu/online", cpu_list },
    { "/sys/devices/system/cpu/possible", cpu_list },
    { "/sys/devices/system/cpu/present", cpu_list },
    { "/sys/bus", NULL },
    { "/sys/bus/pci", NULL },
    { "/sys/bus/pci/devices", NULL }
};
#include "pci_sysfs.inc"

static int sysfs_tree(const char *p) { return beneath(p, "/sys"); }

static const struct sysfs_entry *sysfs_find(const char *p)
{
    if (!sysfs_count) sysfs_initialize();
    for (unsigned i = 0; i < sysfs_count; ++i)
        if (EQ(p, sysfs_entries[i].path)) return &sysfs_entries[i];
    return NULL;
}

static int sysfs_kind(const char *p)
{
    const struct sysfs_entry *entry = sysfs_find(p);
    return !entry ? -ENOENT : entry->value ? SYSFS_NODE : DIR_NODE;
}

static long sysfs_read(struct file *f, char *buf, size_t count)
{
    if (f->flags & PATH_ONLY) return -EBADF;
    const struct sysfs_entry *entry = sysfs_find(f->path);
    if (!entry || !entry->value) return -ENOENT;
    size_t bytes = strlen(entry->value);
    if (!count || f->pos >= bytes) return 0;
    if (count > bytes - f->pos) count = bytes - f->pos;
    memcpy(buf, entry->value + f->pos, count);
    f->pos += count;
    return count;
}

static const char *sysfs_child(const char *p, const struct sysfs_entry *entry)
{
    size_t n = strlen(p);
    if (strncmp(entry->path, p, n) || entry->path[n] != '/') return NULL;
    const char *name = entry->path + n + 1;
    return strchr(name, '/') ? NULL : name;
}

/* As in home_list(), enumeration and its callback are synchronous. */
static unsigned sysfs_listing;
static int sysfs_list(const char *p, void (*emit)(const char *, int))
{
    int kind = sysfs_kind(p);
    if (kind != DIR_NODE) return kind < 0 ? kind : -ENOTDIR;
    for (unsigned i = 1; i < sysfs_count; ++i) {
        const struct sysfs_entry *e = &sysfs_entries[i];
        const char *name = sysfs_child(p, e);
        if (!name) continue;
        sysfs_listing = i + 1;
        emit(name, !e->value);
    }
    sysfs_listing = 0;
    return 0;
}

/* Ownership is fixed by the mount layout. Never grant writes on the ext2
 * fallback disk, even if a matching directory happens to exist there. */
static int desktop_tree(const char *p)
{
    return (beneath(p, profile_home()) && !home_session_dir(profile_home(), 0)) ||
           (beneath(p, profile_tmp()) && !home_session_dir(profile_tmp(), 0));
}

static int desktop_visible(const char *p)
{
    if (!process_uid()) return 1;
    if (desktop_tree(p)) return home_path(p);
    if (EQ(p, "/home") || EQ(p, "/tmp")) return 1;
    if (process_private_tmp() && (EQ(p, "/run") || EQ(p, "/run/user"))) return 1;
    return !beneath(p, "/home") && !beneath(p, "/tmp") && !beneath(p, "/root") &&
           !beneath(p, "/run") && !beneath(p, "/var") && !beneath(p, "/boot") &&
           !beneath(p, "/etc/shadow") && !beneath(p, "/etc/gshadow");
}

static int removed_dir(const struct file *f)
{
    return f && f->kind == DIR_NODE && f->removed_ino;
}

/* SCM_RIGHTS may transport a private open description to another tree.
   Its backing path must never become a writable dirfd or proc alias there. */
static int foreign_home_fd(const struct file *f)
{
    return f && f->mnt_serial && f->mnt_serial != process_mnt_serial() &&
           (home_path(f->path) || removed_dir(f));
}

static int may_change(const char *p)
{
    if (process_mntns()) return 0; /* opt in per operation via m_home_change */
    if (sysfs_tree(p)) return 0;
    if (!process_uid()) return 1;
    return home_path(p) && desktop_tree(p) && !EQ(p, profile_home()) &&
           !EQ(p, profile_tmp()) && !EQ(p, profile_run());
}
#else
static int may_change(const char *p) { (void)p; return 1; }
#endif

static int resolve_socket(const char *arg, char *out, int binding);
#include "ipc.inc"
#ifdef NATIVE_DESKTOP
#include "signalfd.inc"
#include "inotify.inc"
static char *proc_number(char *, unsigned);
#include "inet_vfs.inc"
#include "pty.inc"
#include "fifo.inc"
#include "guest_links.inc"
#endif
#ifdef NATIVE_DESKTOP
static long m_report(struct file *, char *, size_t, int);
static int empty_walk(int at, const char *path, char *out, int how);
static int m_walk(int, const char *, char *, int);
static int m_walk_view(int, const char *, char *, int, unsigned *);
static int m_ram(const char *);
static int m_inspect(const char *, size_t *);
#endif
#include "proc.inc"

static int file_readable(struct file *f)
{
    if (!f) return -EBADF;
    if (f->flags & PATH_ONLY) return -EBADF;
    if ((f->flags & 3) == 1) return 0;
#ifdef NATIVE_DESKTOP
    if (f->kind == INOTIFY_NODE) return table->notify[f->device].pending != 0;
    if (f->kind == SIGNAL_NODE) return runtime_signalfd(f->signal_mask, NULL);
    if (f->kind == INET_NODE) return ip_poll(f, IN) != 0;
    if (pt_fd(f)) return pt_readable(f);
#endif
    if (f->kind == INPUT_NODE) return input_ready(f->device);
    if (f->kind == SOCKET_NODE) return socket_readable(f->socket);
    if (f->kind == EVENT_NODE) return f->counter != 0;
    if (f->kind == EPOLL_NODE) return epoll_scan(f->set, 0, 0);
    if (f->kind == PIPE_NODE)
        return f->pipe->length != 0 || !f->pipe->writers; /* data or EOF */
    return f->kind == TTY_NODE ? tty_ready() : 1;
}

int vfs_readable(int fd) { return file_readable(get(fd)); }

static short file_poll(struct file *f, short events)
{
    if (!f || (f->flags & PATH_ONLY)) return NVAL;
    /* Adapted from Linux v6.8 fs/pipe.c, pipe_poll (GPL-2.0-only).
       An empty pipe with no writers signals HUP, not readable data. */
    if (f->kind == PIPE_NODE) {
        struct channel *q = f->pipe;
        short ready = 0;
        if ((f->flags & 3) != 1) {
            if (q->length) ready |= events & (IN | RDNORM);
            int hung = !q->writers;
#ifdef NATIVE_DESKTOP
            if (hung && fifo_meta(q)->ino && f->fifo_epoch == fifo_meta(q)->writers) hung = 0;
#endif
            if (hung) ready |= HUP;
        }
        if (f->flags & 3) {
            const struct pipe_chunks *chunks = &ipc->chunks[q - ipc->pipes];
            if (chunks->used < chunks->limit)
                ready |= events & (OUT | WRNORM);
            if (!q->readers) ready |= ERR;
        }
        return ready;
    }
#ifdef NATIVE_DESKTOP
    if (f->kind == SIGNAL_NODE || f->kind == INOTIFY_NODE)
        return file_readable(f) ? events & (IN | RDNORM) : 0;
    if (f->kind == INET_NODE) return ip_poll(f, events);
    if (pt_fd(f)) return pt_poll(f, events);
#endif
    if (f->kind == SOCKET_NODE) return socket_poll(f->socket, events);
    short result = 0;
    if (events & (IN | RDNORM)) {
        int ready = file_readable(f);
        if (ready < 0) return ERR;
        if (ready) result |= events & (IN | RDNORM);
    }
    if (f->kind == EVENT_NODE && f->counter == UINT64_MAX - 1) return result;
    if ((f->flags & 3) && f->kind != EPOLL_NODE)
        result |= events & (OUT | WRNORM);
    return result;
}

short vfs_poll(int fd, short events) { return file_poll(get(fd), events); }

int vfs_framebuffer(int fd)
{
    struct file *f = get(fd);
    return f && f->kind == FB_NODE ? (int)(f->flags & 3) + 1 : 0;
}

static void release_file(struct file *f)
{
    if (!f || --f->refs) return;
    f->proc_tag = 0;
    f->token = 0;
    f->lock = 0;
    unwatch(f);
#ifdef NATIVE_DESKTOP
    if (removed_dir(f)) {
        home_put_dir(f->removed_ino);
        f->removed_ino = 0;
        return;
    }
    if (f->kind == INOTIFY_NODE) notify_close(f);
    if (f->kind == FILE_NODE || f->kind == DIR_NODE || f->kind == PACKAGE_NODE)
        notify_event(f->path, (f->flags & 3) ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE,
                     f->kind == DIR_NODE, 0);
    if (f->kind == INET_NODE) inet_close(f->inet.id);
    if (pt_fd(f)) pt_close(f);
#endif
    if (f->kind == EPOLL_NODE) f->set->used = 0;
    if (f->kind == SOCKET_NODE) close_endpoint(f->socket);
    if (f->kind == SHM_NODE) --ipc->shared[f->shm].open;
    if (f->kind == FB_NODE) display_release();
    if (f->kind == INPUT_NODE) input_close(f->device);
    if (f->kind == PIPE_NODE) {
        if ((f->flags & 3) != 1 && !--f->pipe->readers)
            ++ipc->pipe_wakes[f->pipe - ipc->pipes].output;
        if ((f->flags & 3) && !--f->pipe->writers)
            ++ipc->pipe_wakes[f->pipe - ipc->pipes].input;
#ifdef NATIVE_DESKTOP
        fifo_idle(f->pipe);
#else
        if (!f->pipe->readers && !f->pipe->writers) queue_discard(f->pipe);
#endif
    }
}

#ifdef NATIVE_DESKTOP
static void close_record_locks(struct file *file);
#endif

static void drop(int fd)
{
    struct file *f = get(fd);
#ifdef NATIVE_DESKTOP
    /* POSIX process locks go away on ANY close of this inode, including
       dup2 replacement and close-on-exec, independently of BSD flock. */
    if (f && table->nlocks) close_record_locks(f);
#endif
    release_file(f);
    current.fd[fd] = (struct descriptor){0};
}

void vfs_thread(unsigned slot)
{
    if (slot >= VFS_SLOTS || slot == active_slot) return;
    generation[slot] = ++next_generation;
    proc_inherit(slot);
}

void vfs_fork(unsigned slot)
{
    if (slot >= VFS_SLOTS || slot == active_slot) return;
    vfs_thread(slot);
    contexts[slot] = current;
    for (int i = 0; i < NFD; ++i)
        if (get(i)) ++get(i)->refs;
}

void vfs_switch(unsigned leader_slot)
{
    if (leader_slot < VFS_SLOTS) active_slot = leader_slot;
}

void vfs_exec(void)
{
#ifdef NATIVE_DESKTOP
    process_userns_exec();
    current.exe_serial = process_mnt_serial();
    current.exe_mount = current.next_exe_mount;
    current.next_exe_mount = 0;
#endif
    thread_names[active_slot] = (struct task_name){0};
    for (int i = 0; i < NFD; ++i)
        if (current.fd[i].cloexec) drop(i);
}

#ifdef NATIVE_DESKTOP
#include "sysv.inc"
#endif

void vfs_close_all(void)
{
#ifdef NATIVE_DESKTOP
    sem_exit();
    xauth_exit();
    current.cwd[0] = current.cwd_alias[0] = 0;
    current.exe_serial = current.exe_mount = current.next_exe_mount = 0;
#endif
    for (int i = 0; i < NFD; ++i) drop(i);
}

static int free_fd(int start)
{
    if ((unsigned)start >= NFD) return -EINVAL;
    while (start < NFD && get(start)) ++start;
    return start == NFD ? -EMFILE : start;
}

static struct file *free_file(void)
{
    for (unsigned i = 0; i < NOPEN; ++i)
        if (!files[i].refs) return &files[i];
    return NULL;
}

#ifdef NATIVE_DESKTOP
/* A queued program is data, never an executable kernel mapping. Keep
   a separate read-only file description so the writer cannot move the
   receiver's cursor. The queue holds at most one immutable payload. */
static struct file *play_payload;

int vfs_play_image(int fd, const unsigned char **bytes, unsigned long *size)
{
    struct file *f = get(fd);
    if (!f || f->kind != SHM_NODE || !memfd_noexec(f) ||
        strncmp(f->path, "memfd:[", 7) || !runtime_has_nx()) return -EACCES;
    const struct shared_file *object = &ipc->shared[f->shm];
    if (object->xauth_owner || (object->seals & 15u) != 15u) return -EACCES;
    if (object->length < 256 || object->length > USHERB_PLAY_MAX) return -EINVAL;
    *bytes = (const unsigned char *)shm_address(f->shm);
    *size = object->length;
    return 0;
}

int vfs_play_pin(int fd)
{
    if (play_payload) return -EBUSY;
    struct file *source = get(fd), *copy = free_file();
    if (!copy) return -EMFILE;
    *copy = (struct file){ .kind = SHM_NODE, .refs = 1, .shm = source->shm };
    strcpy(copy->path, source->path);
    ++ipc->shared[copy->shm].open;
    play_payload = copy;
    return 0;
}

void vfs_play_drop(void)
{
    release_file(play_payload);
    play_payload = NULL;
}

void vfs_play_claim(void)
{
    /* Called only on success of the trusted two-descriptor handoff.
       vfs_enter_desktop has closed everything beyond descriptor 4. */
    current.fd[USHERB_PLAY_PAYLOAD] = (struct descriptor){ play_payload, 1 };
    play_payload = NULL;
}

int vfs_enter_desktop(int surface, int input, int console, int domain, unsigned app,
                      int transfer_fd)
{
    /* A runtime transfer inherits a single designated blocking endpoint,
       never the seat's stdin/out, an open directory, or the opposite end.
       transfer_fd == 0 is a cache check with no channel. */
    struct file *transfer = NULL;
    if (transfer_fd >= 0) {
        if (console || surface != -1 || input != -1 ||
            (domain == DOMAIN_STEAM ? (app || !transfer_fd) :
             (domain != DOMAIN_GAME || !app))) return -EACCES;
        if (transfer_fd) {
            transfer = get(transfer_fd);
            if (transfer_fd < 3 || !transfer || transfer->kind != PIPE_NODE ||
                fifo_meta(transfer->pipe)->ino || !current.fd[transfer_fd].cloexec ||
                transfer->flags != (unsigned)(domain == DOMAIN_STEAM)) return -EACCES;
        }
    }
    /* Only the launcher may opt into the YDE handoff. No device, named
       FIFO, regular file or inherited stdio crosses this uid transition.
       Never accept a resizable or executable shared surface. */
    struct file *frame = NULL, *events = NULL;
    if (surface != -1 || input != -1) {
        frame = get(surface);
        events = get(input);
        if (!frame || frame->kind != SHM_NODE || (frame->flags & 3) != 2 ||
            !events || events->kind != PIPE_NODE || (events->flags & 3) ||
            !(events->flags & NONBLOCK) || fifo_meta(events->pipe)->ino)
            return -EACCES;
        const struct shared_file *object = &ipc->shared[frame->shm];
        if ((object->length != USHERB_WINDOW_BYTES && object->length != USHERB_XWINDOW_BYTES) ||
            (object->seals & 7) != 7 || !memfd_noexec(frame)) return -EACCES;
    }
    const char *home = domain == DOMAIN_GAME ? GAME_HOME :
                       domain == DOMAIN_STEAM ? STEAM_HOME : DESKTOP_HOME;
    const char *tmp = domain == DOMAIN_GAME ? GAME_TMP :
                      domain == DOMAIN_STEAM ? STEAM_TMP : DESKTOP_TMP;
    const char *visible_home = home, *run = GAME_RUN_STORE;
    char game[40], scratch[40], session[64];
    if (app) {
        if (domain != DOMAIN_GAME || (surface == -1 && transfer_fd < 0)) return -EACCES;
        /* Create and validate the backing trees before changing domain.
           Processes continue to see the standard HOME, TMPDIR and run dir. */
        TRY(home_game_path(game, sizeof game, home, app));
        TRY(home_game_path(scratch, sizeof scratch, tmp, app));
        TRY(home_game_path(session, sizeof session, run, app));
        home = game;
        tmp = scratch;
        run = session;
    }
    if (!home_path(home)) return -ENODEV;
    /* Check both before creating either. A pre-existing unmarked path
       belongs to the administrator, including on an older volume. */
    const char *roots[] = {home, tmp};
    for (unsigned i = 0; i < COUNT(roots); ++i) {
        if (bound_name(roots[i])) return -EEXIST;
        int rc = home_session_dir(roots[i], 0);
        if (rc != -ENOENT && rc < 0) return rc;
    }
    for (unsigned i = 0; i < COUNT(roots); ++i)
        TRY(home_session_dir(roots[i], 1));
    if (domain == DOMAIN_GAME) TRY(home_session_dir(run, 1));
    if (domain == DOMAIN_GAME && !frame && transfer_fd < 0) {
        /* Start the Wine tool in a separate filesystem and IPC domain.
           Do not carry cookies, D-Bus, the client's cwd, devices or a
           redirected Home file. Preserve only directional anonymous pipes
           for console games. Unknown stdio becomes /dev/null. */
        struct file *stdio[3] = {0}, *sink = NULL;
        for (int i = 0; i < 3; ++i) {
            struct file *f = get(i);
            int pipe = f && f->kind == PIPE_NODE && !fifo_meta(f->pipe)->ino &&
                       (f->flags & 3) == (unsigned)(i != 0);
            int log = f && i && f->kind == TTY_NODE && !pt_fd(f) && (f->flags & 3) == 1;
            if (f && !current.fd[i].cloexec && (pipe || log || f->kind == NULL_NODE))
                stdio[i] = f;
            else if (!sink && !(sink = free_file())) return -EMFILE;
        }
        if (sink) {
            *sink = (struct file){ .kind = NULL_NODE, .flags = 2 };
            strcpy(sink->path, "/dev/null");
        }
        for (int i = 0; i < 3; ++i) {
            if (!stdio[i]) stdio[i] = sink;
            ++stdio[i]->refs;
        }
        vfs_close_all();
        for (int i = 0; i < 3; ++i)
            current.fd[i] = (struct descriptor){ stdio[i], 0 };
        strcpy(current.cwd, visible_home);
        current.cwd_tag = 0;
        return 0;
    }
    /* Reserve both descriptions before changing inherited descriptors.
       An inherited tty, pipe or redirected file must never be reused. */
    struct file *in = free_file();
    if (!in) return -EMFILE;
    *in = (struct file){ .kind = console ? TTY_NODE : NULL_NODE, .refs = 1 };
    struct file *out = free_file();
    if (!out) { in->refs = 0; return -EMFILE; }
    *out = (struct file){ .kind = TTY_NODE, .flags = 1, .refs = 2 };
    strcpy(in->path, console ? "/dev/console" : "/dev/null");
    strcpy(out->path, "/dev/console");
    if (frame) { ++frame->refs; ++events->refs; }
    struct file *output = out;
    if (transfer) {
        ++transfer->refs;
        if (domain == DOMAIN_GAME) {
            in->refs = 0;
            in = transfer;
        } else {
            --out->refs;
            output = transfer;
        }
    }
    vfs_close_all();
    if (frame) {
        current.fd[3] = (struct descriptor){ frame, 0 };
        current.fd[4] = (struct descriptor){ events, 0 };
    }
    current.fd[0] = (struct descriptor){ in, 0 };
    current.fd[1] = (struct descriptor){ output, 0 };
    current.fd[2] = (struct descriptor){ out, 0 };
    strcpy(current.cwd, visible_home);
    current.cwd_tag = 0;
    return 0;
}
#endif

static struct channel *pipe_target(const char *p)
{
#ifdef NATIVE_DESKTOP
    if (*p == '/') return fifo_find(p);
#endif
    /* Only link_target and fd-based stat can supply a non-absolute name. */
    if (strncmp(p, "pipe:[", 6) || p[6] < '0' || p[6] > '9' ||
        p[7] < '0' || p[7] > '9' || p[8] != ']' || p[9]) return NULL;
    unsigned n = (p[6] - '0') * 10 + p[7] - '0';
    return n < NPIPE ? &ipc->pipes[n] : NULL;
}

static int pipe_end(struct channel *q, unsigned flags)
{
    int fd = free_fd(0);
    struct file *f = free_file();
    if (fd < 0 || !f) return -EMFILE;
    f->kind = PIPE_NODE;
    f->pipe = q;
    f->refs = 1;
    f->flags = flags & (NONBLOCK | PACKET_PIPE | 3);
    if ((flags & 3) != 1) ++q->readers;
    if (flags & 3) ++q->writers;
    unsigned index = q - ipc->pipes;
    strcpy(f->path, "pipe:[00]");
    f->path[6] += index / 10;
    f->path[7] += index % 10;
    current.fd[fd] = (struct descriptor){f, !!(flags & CLOEXEC)};
    return fd;
}

static int make_pipe(unsigned long addr, unsigned flags)
{
    int pair[2];
    if (flags & ~(CLOEXEC | NONBLOCK | PACKET_PIPE | EXCL)) return -EINVAL;
    if (flags & EXCL) return -65; /* O_NOTIFICATION_PIPE, no watch queue (ENOPKG) */
    if (!user_writable(addr, sizeof pair)) return -EFAULT;
    for (unsigned i = 0; i < NPIPE; ++i) {
        struct channel *q = &ipc->pipes[i];
#ifdef NATIVE_DESKTOP
        if (table->fifos[i].ino) continue;
#endif
        if (q->readers || q->writers) continue;
        q->head = q->length = 0;
        ipc->chunks[i] = (struct pipe_chunks){ .limit = PIPE_SLOTS };
        pair[0] = pipe_end(q, flags & ~PACKET_PIPE);
        if (pair[0] < 0) return pair[0];
        pair[1] = pipe_end(q, flags | 1);
        if (pair[1] < 0) {
            drop(pair[0]);
            return pair[1];
        }
        memcpy((void *)addr, pair, sizeof pair);
        return 0;
    }
    return -EMFILE;
}

static long pipe_io(struct file *f, const struct vector *iov, size_t iovlen,
                    size_t count, int writing)
{
    if (!count) return 0;
    struct channel *q = f->pipe;
    if (writing) {
        if (!q->readers) return -EPIPE;
        struct pipe_chunks *c = &ipc->chunks[q - ipc->pipes];
        /* A partial page can be appended only to a mergeable stream
         * buffer. O_DIRECT selects the mode of newly allocated buffers,
         * including after F_SETFL on a duplicated write descriptor. */
        size_t done = 0, part = count % PIPE_CHUNK;
        if (part && c->used) {
            uint16_t *last = &c->size[(c->head + c->used - 1) % PIPE_SLOTS];
            unsigned occupied = *last + (c->used == 1 ? c->offset : 0);
            if (occupied + part <= PIPE_CHUNK) {
                *last += part;
                done = part;
            }
        }
        while (done < count && c->used < c->limit) {
            size_t n = count - done;
            if (n > PIPE_CHUNK) n = PIPE_CHUNK;
            c->size[(c->head + c->used) % PIPE_SLOTS] =
                n | ((f->flags & PACKET_PIPE) ? PACKET_END : 0);
            ++c->used;
            done += n;
        }
        /* A writev of at most PIPE_BUF bytes was merged or fits a
         * single page, otherwise it made no progress. */
        if (!done) return would_block(f, 0);
        count = done;
        queue_vectors(q, iov, iovlen, count, 1);
        q->length += count;
        ++ipc->pipe_wakes[q - ipc->pipes].input;
    } else {
        if (!q->length) return q->writers ? would_block(f, 0) : 0;
        struct pipe_chunks *c = &ipc->chunks[q - ipc->pipes];
        int full = c->used == c->limit;
        size_t copied = 0, discarded = 0;
        while (copied < count && c->used) {
            unsigned n = c->size[c->head];
            int packet = n & PACKET_END;
            n &= ~PACKET_END;
            size_t take = count - copied;
            if (take > n) take = n;
            copied += take;
            if (!packet && take < n) {
                c->offset += take;
                c->size[c->head] -= take;
                break;
            }
            c->offset = 0;
            c->head = (c->head + 1) % PIPE_SLOTS;
            --c->used;
            if (packet) {
                /* A short read consumes the remainder of this packet,
                 * never the beginning of the next one. */
                discarded = n - take;
                break;
            }
        }
        count = copied;
        queue_vectors(q, iov, iovlen, count, 0);
        if (full && c->used < c->limit) ++ipc->pipe_wakes[q - ipc->pipes].output;
        queue_consume(q, count + discarded);
    }
    return count;
}

static int duplicate(int src, int dst, int cloexec)
{
    struct file *file = get(src);
    if (!file || (unsigned)dst >= NFD) return -EBADF;
    if (src == dst) return dst;
    drop(dst);
    ++file->refs;
    current.fd[dst] = (struct descriptor){file, !!cloexec};
    return dst;
}

static int control(int fd, int cmd, int arg)
{
    struct file *f = get(fd);
    if (!f) return -EBADF;
    switch (cmd) {
    case 0: case 1030: { /* F_DUPFD, F_DUPFD_CLOEXEC */
        int n = free_fd(arg);
        return n < 0 ? n : duplicate(fd, n, cmd == 1030);
    }
    case 1: return current.fd[fd].cloexec;
    case 2: current.fd[fd].cloexec = arg & 1; return 0;
    case 1033: case 1034: return shm_control(f, cmd, arg);
    case 1031: case 1032: { /* Linux fs/pipe.c: F_SETPIPE_SZ, F_GETPIPE_SZ */
        if (f->kind != PIPE_NODE || (f->flags & PATH_ONLY)) return -EBADF;
        unsigned index = f->pipe - ipc->pipes;
        struct pipe_chunks *c = &ipc->chunks[index];
        if (cmd == 1032) return c->limit * PIPE_CHUNK;
        unsigned bytes = (unsigned)arg;
        if (bytes > (1U << 31)) return -EINVAL;
        if (bytes > PIPE_SIZE) return -EPERM;
        unsigned slots = 1;
        while (slots * PIPE_CHUNK < bytes) slots *= 2;
        if (slots < c->used) return -EBUSY;
        /* The physical rings stay fixed. Only the admission limit
         * changes, so queued packets survive a wrap or resize intact. */
        if (c->used == c->limit && slots > c->limit) ++ipc->pipe_wakes[index].output;
        c->limit = slots;
        return slots * PIPE_CHUNK;
    }
    case 3: return f->flags;
    case 4:
        if (f->flags & PATH_ONLY) return -EBADF;
        unsigned mask = APPEND | NONBLOCK;
        if (f->kind == PIPE_NODE) mask |= PACKET_PIPE;
        f->flags = (f->flags & ~mask) | (arg & mask);
        return 0;
    default: return -EINVAL;
    }
}

static const char *const commands[] = {
    "bash", "sh", "ls", "uname", "cat", "mkdir", "touch", "rm", "write",
    "clear", "reboot", "halt", "pkg", "apt", "pacman", "net", "netstatus", "fbtest"
};

static int bin(const char *p) { return EQ(p, "/bin") || EQ(p, "/usr/bin"); }
static int framebuffer(const char *p) { return EQ(p, "/dev/fb0"); }
static int render_device(const char *p) { return EQ(p, USHERB_3D_DEVICE); }
static int urandom(const char *p) { return EQ(p, "/dev/urandom"); }
/* realpath(3) expands /proc/self before resolving fd/N. Numeric fd
 * paths may refer only to this caller's live thread group. In particular,
 * never look up someone else's number in the current descriptor table. */
static const char *fd_tail(const char *p)
{
    if (!strncmp(p, "/dev/fd/", 8)) return p + 8;
    if (!strncmp(p, "/proc/self/fd/", 14)) return p + 14;
#ifdef NATIVE_DESKTOP
    struct proc_view v;
    if (!strncmp(p, "/proc/", 6) && p[6] >= '1' && p[6] <= '9' &&
        proc_lookup(p, &v) && !v.task && proc_own_process(&v) && !strncmp(v.leaf, "/fd/", 4))
        return v.leaf + 4;
#endif
    return NULL;
}

static int fd_dir(const char *p)
{
    if (EQ(p, "/dev/fd") || EQ(p, "/proc/self/fd")) return 1;
#ifdef NATIVE_DESKTOP
    struct proc_view v;
    return !strncmp(p, "/proc/", 6) && p[6] >= '1' && p[6] <= '9' &&
           proc_lookup(p, &v) && !v.task && proc_own_process(&v) && EQ(v.leaf, "/fd");
#else
    return 0;
#endif
}

/* Reserve the entire input directory. A missing event device must never
 * turn into an ordinary file on the optional data disk. */
#define INPUT_DIR "/dev/input"
static const char *const input_paths[] = { INPUT_DIR "/event0", INPUT_DIR "/event1" };

static int input_child(const char *p)
{
    return !strncmp(p, INPUT_DIR "/", sizeof INPUT_DIR);
}

static int input_device(const char *p)
{
    for (unsigned i = 0; i < COUNT(input_paths); ++i)
        if (EQ(p, input_paths[i])) return (int)i;
    return -1;
}

/* One physical console, with the usual Linux device aliases. */
static const struct { const char *path; unsigned rdev; } terminals[] = {
    {"/dev/tty", 0x500}, {"/dev/console", 0x501}, {"/dev/tty0", 0x400}
};

static unsigned tty_device(const char *path)
{
#ifdef NATIVE_DESKTOP
    unsigned device = pt_device(path);
    if (device) return device;
#endif
    for (unsigned i = 0; i < COUNT(terminals); ++i)
        if (EQ(path, terminals[i].path)) return terminals[i].rdev;
    return 0;
}

static int command(const char *p)
{
    if (!strncmp(p, "/usr/", 5)) p += 4;
    if (strncmp(p, "/bin/", 5)) return 0;
    for (unsigned i = 0; i < COUNT(commands); ++i)
        if (EQ(p + 5, commands[i])) return 1;
    return 0;
}

static struct file *fd_target(const char *p)
{
    unsigned fd = 0;
    if (EQ(p, "/dev/stdin")) fd = 0;
    else if (EQ(p, "/dev/stdout")) fd = 1;
    else if (EQ(p, "/dev/stderr")) fd = 2;
    else {
        p = fd_tail(p);
        if (!p || !*p) return NULL;
        while (*p) {
            if (*p < '0' || *p > '9') return NULL;
            fd = fd * 10 + (*p++ - '0');
            if (fd >= NFD) return NULL;
        }
    }
    struct file *f = get(fd);
#ifdef NATIVE_DESKTOP
    if (foreign_home_fd(f)) return NULL;
#endif
    return f && !proc_stale(f) ? f : NULL;
}

static const char *link_target(const char *p)
{
    struct proc_view v;
    if (proc_lookup(p, &v)) {
        if (EQ(v.leaf, "/exe")) return v.path;
        if (EQ(v.leaf, "/cwd")) return proc_cwd(&v);
#ifdef NATIVE_DESKTOP
        if (proc_root_link(&v)) return "/";
        const struct file *ip = peer_socket_link(&v);
        if (ip) return ip->path;
#endif
    }
    struct file *f = fd_target(p);
    return f ? f->path : NULL;
}

/* These paths are part of the kernel's namespace even without a data disk.
 * Packages can add siblings, but never override built-ins or device/proc nodes. */
static int base_dir(const char *p)
{
#ifdef NATIVE_DESKTOP
    if (sysfs_tree(p)) return sysfs_kind(p) == DIR_NODE;
    if (EQ(p, PTS_DIR) || EQ(p, "/dev/shm")) return 1;
    if (process_private_tmp() && EQ(p, "/run/user")) return 1;
#endif
    return proc_dir(p) || fd_dir(p) || EQ(p, INPUT_DIR) || EQ(p, "/dev") || EQ(p, "/proc") ||
           (archive_only && EQ(p, "/tmp")) ||
           EQ(p, "/usr") || EQ(p, "/run") || bin(p) || EQ(p, "/");
}

static int special(const char *p)
{
#ifdef NATIVE_DESKTOP
    if (sysfs_tree(p)) return 1;
#endif
    return EQ(p, "/dev") || !strncmp(p, "/dev/", 5) || proc_tree(p);
}

static int virtual_dir(const char *p)
{
    return base_dir(p) || (!special(p) && !command(p) && pkg_is_dir(p));
}

static int package_file(const char *p, unsigned long *size)
{
    if (*p != '/' || special(p) || base_dir(p) || command(p)) return 0;
    return pkg_stat(p, size);
}

static int is_directory(const char *p)
{
#ifdef NATIVE_DESKTOP
    if (m_ram(p)) {
        size_t bytes;
        int kind = m_inspect(p, &bytes);
        return kind < 0 ? kind : kind == DIR_NODE ? 0 : -ENOTDIR;
    }
#endif
    const char *target = link_target(p);
    if (target) p = target;
    if (*p != '/' || bound_name(p)) return -ENOTDIR;
#ifdef NATIVE_DESKTOP
    if (!desktop_visible(p)) return -EACCES;
    if (sysfs_tree(p)) {
        int kind = sysfs_kind(p);
        return kind < 0 ? kind : kind == DIR_NODE ? 0 : -ENOTDIR;
    }
    if (!strncmp(p, "/dev/shm/", 9)) {
        size_t bytes;
        int kind = inspect(p, &bytes);
        return kind < 0 ? kind : -ENOTDIR;
    }
    if (fifo_find(p)) return -ENOTDIR;
    if (home_path(p)) {
        unsigned long bytes;
        int rc = home_stat(p, &bytes);
        return rc < 0 ? rc : rc ? 0 : -ENOTDIR;
    }
#endif
    if (virtual_dir(p)) return 0;
    if (proc_tree(p)) return proc_kind(p) < 0 ? -ENOENT : -ENOTDIR;
#ifdef NATIVE_DESKTOP
    if (pt_child(p)) return pt_device(p) ? -ENOTDIR : -ENOENT;
#endif
    if (input_child(p)) return input_device(p) >= 0 ? -ENOTDIR : -ENOENT;
    size_t unused;
    if (tty_device(p) || framebuffer(p) || render_device(p) || urandom(p) || command(p) || package_file(p, &unused))
        return -ENOTDIR;
    return archive_only ? -ENOENT : status(fs_is_dir(p));
}

const char *vfs_cwd(void) { return current.cwd; }

/* A directory-entry mutation must not follow the leaf, even when the
 * supplied name ends in a slash. A normal lstat("symlink/") follows it. */
enum { RES_MKDIR = 1, RES_ENTRY = 2, RES_NOFOLLOW = 4 };

static int resolve(int at, const char *p, char *out, int how)
{
#ifdef NATIVE_DESKTOP
    if (current.empty_root) return empty_walk(at, p, out, how);
    if (process_mntns()) return m_walk(at, p, out, how);
#endif
    const char *base = current.cwd;
    if (*p == '/') base = "/";
    else if (at != CWD) {
        struct file *f = get(at);
        if (!f) return -EBADF;
        if (f->kind != DIR_NODE) return -ENOTDIR;
        if (proc_stale(f)) return -ENOENT;
#ifdef NATIVE_DESKTOP
        if (removed_dir(f)) return -ENOENT;
        if (foreign_home_fd(f)) return -EACCES;
#endif
        base = f->path;
    } else if (current.cwd_tag != proc_tag(current.cwd)) return -ENOENT;
    strcpy(out, base);
    size_t used = strlen(out);
#ifdef NATIVE_DESKTOP
    char scratch[PATH];
    unsigned followed = 0, jumps = 0;
#endif
    while (*p) {
        if (*p == '/') { ++p; continue; }
        const char *start = p;
        while (*p && *p != '/') ++p;
        size_t n = p - start;
#ifdef NATIVE_DESKTOP
        if ((followed || jumps) && (how & RES_ENTRY) && *start == '.' &&
            (n == 1 || (n == 2 && start[1] == '.'))) {
            const char *q = p;
            while (*q == '/') ++q;
            if (!*q) return -EINVAL;
        }
#endif
        if (n == 1 && *start == '.') continue;
#ifdef NATIVE_DESKTOP
        /* Some Linux tools (notably xkbcomp) hardcode /tmp instead of
           honouring TMPDIR. Keep their entire namespace in the marked
           user directory. Preserve the current profile's explicit name. */
        if (process_private_tmp() && EQ(out, "/tmp") &&
            !(n == 5 && !memcmp(start, profile_tmp() + 5, 5)) &&
            !(n == 2 && !memcmp(start, "..", 2))) {
            strcpy(out, profile_tmp());
            used = strlen(profile_tmp());
        }
#endif
        if (n == 2 && !memcmp(start, "..", 2)) {
#ifdef NATIVE_DESKTOP
            if (followed && (EQ(out, profile_home()) || EQ(out, profile_tmp()))) return -EACCES;
#endif
            while (used > 1 && out[used - 1] != '/') --used;
            if (used > 1) --used;
        } else {
            if (n > 255 || used + (used > 1) + n >= PATH) return -ENAMETOOLONG;
            if (used > 1) out[used++] = '/';
            memcpy(out + used, start, n);
            used += n;
        }
        out[used] = 0;
#ifdef NATIVE_DESKTOP
        /* A session-specific XDG directory, kept separate from /tmp.
           No host /run entries or sibling users are exposed. */
        if (process_private_tmp() && EQ(out, DESKTOP_RUN)) {
            if (home_session_dir(profile_run(), 0)) return -EACCES;
            strcpy(out, profile_run());
            used = strlen(profile_run());
        }
        /* A proc root is a jump to the process root, including when
           followed by more components. Resolve the remainder normally:
           home-link confinement, private /tmp and device policy still
           apply. Never reinterpret a user-controlled string as a mount. */
        if (n == 4 && !memcmp(start, "root", 4)) {
            struct proc_view v;
            if (proc_lookup(out, &v) && proc_root_link(&v)) {
                const char *q = p;
                while (*q == '/') ++q;
                if (!*q && (how & RES_ENTRY)) return *p ? -ENOTDIR : 0;
                if (!*p && (how & RES_NOFOLLOW)) return 0;
                if (++jumps + followed > MAXSYMLINKS) return -ELOOP;
                used = 1;
                out[1] = 0;
                continue;
            }
        }
        /* Linux v6.12 fs/proc/fd.c:proc_fd_link and fs/namei.c:nd_jump_link
         * (GPL-2.0). An intermediate fd link jumps to the open directory.
         * Checking only is_directory() would leave "/proc/self/fd/N" in
         * out, so the next component would incorrectly be a proc lookup.
         * Keep final links for readlink, lstat and O_NOFOLLOW. Private
         * mount trees use m_walk above and never enter this path. */
        if (*p && *start >= '0' && *start <= '9' && fd_tail(out)) {
            const struct file *dir = fd_target(out);
            if (!dir) return -ENOENT;
            if (dir->kind != DIR_NODE) return -ENOTDIR;
            if (removed_dir(dir)) return -ENOENT;
            if (dir->mnt_serial || dir->path[0] != '/') return -EACCES;
            const char *q = p;
            while (*q == '/') ++q;
            if (!*q && (how & RES_ENTRY)) return (how & RES_MKDIR) ? -EEXIST : -ENOTDIR;
            if (++jumps + followed > MAXSYMLINKS) return -ELOOP;
            TRY(is_directory(dir->path));
            strcpy(out, dir->path);
            used = strlen(out);
            continue;
        }
        struct guest_link *link = guest_link_find(out);
        if (link) {
            if (!link->ino) return -EIO;
            if (process_uid() != DESKTOP_UID || !desktop_tree(out)) return -EACCES;
            const char *q = p;
            while (*q == '/') ++q;
            if (!*q && (how & RES_ENTRY)) return *p ? -ENOTDIR : 0;
            if (!*p && (how & RES_NOFOLLOW)) return 0;
            if (++followed + jumps > MAXSYMLINKS) return -ELOOP;
            TRY(guest_link_expand(link, scratch, &p, out, &used));
            continue;
        }
#endif
        if (*p) {
            const char *next = p;
            while (*next == '/') ++next;
            /* mkdir may create a missing leaf even with a trailing slash. */
            int rc = is_directory(out);
            if (rc < 0 && !((how & RES_MKDIR) && !*next && rc == -ENOENT)) return rc;
        }
    }
#ifdef NATIVE_DESKTOP
    if (process_private_tmp() && EQ(out, "/tmp")) strcpy(out, profile_tmp());
    if (!desktop_visible(out)) return -EACCES;
#endif
    return 0;
}



static int user_path_view(int at, unsigned long addr, int flags, char *path, int how,
                          unsigned *direct)
{
    if (direct) *direct = 0;
    if (!addr && !(flags & EMPTY_PATH)) return -EFAULT;
    if (addr && !user_str(addr, PATH)) return -EFAULT;
    const char *p = addr ? (const char *)addr : "";
    if (flags & 0x100) how |= RES_NOFOLLOW; /* AT_SYMLINK_NOFOLLOW */
#ifdef NATIVE_DESKTOP
    if (*p) {
        if (direct && process_mntns()) TRY(m_walk_view(at, p, path, how, direct));
        else TRY(resolve(at, p, path, how));
        return xauth_path(path);
    }
#else
    if (*p) return resolve(at, p, path, how);
#endif
    if (!(flags & EMPTY_PATH)) return -ENOENT;
#ifdef NATIVE_DESKTOP
    /* Private cwd stores a logical name. Resolve it through the mount tree
       even for AT_EMPTY_PATH so that a RAM /sys cannot reveal the real one. */
    if (at == CWD && current.empty_root) return empty_walk(CWD, ".", path, how);
    if (at == CWD && process_mntns()) return m_walk(CWD, ".", path, how);
#endif
    if (at != CWD && !get(at)) return -EBADF;
    if (at == CWD ? current.cwd_tag != proc_tag(current.cwd) : proc_stale(get(at)))
        return -ENOENT;
#ifdef NATIVE_DESKTOP
    if (at != CWD && foreign_home_fd(get(at))) return -EACCES;
#endif
    strcpy(path, at == CWD ? current.cwd : get(at)->path);
    return 0;
}

#ifdef NATIVE_DESKTOP
static int user_path(int at, unsigned long addr, int flags, char *path, int how)
{
    return user_path_view(at, addr, flags, path, how, NULL);
}
#endif

/* Internal names used by fstat and /proc/self/fd links. Reopened
   aliases of the same memfd keep the object's unique name and seals. */
static const struct file *internal_file(const char *path)
{
    for (unsigned i = 0; i < NOPEN; ++i)
        if (files[i].refs && EQ(files[i].path, path)) return &files[i];
    return NULL;
}

#ifdef NATIVE_DESKTOP
#include "devshm.inc"

static unsigned ns_handle_inode(const char *p)
{
    if (*p == '/') return proc_ns_inode(p);
    const struct file *f = internal_file(p);
    return f && f->kind == NS_NODE ? f->userns_serial : 0;
}
#endif

/* Synthetic commands are visible to PATH lookup but have no file payload. */
static int inspect(const char *path, size_t *size)
{
    *size = 0;
#ifdef NATIVE_DESKTOP
    if (m_ram(path)) return m_inspect(path, size);
    if (sysfs_tree(path)) {
        int kind = sysfs_kind(path);
        if (kind == SYSFS_NODE) *size = 4096; /* sysfs text attribute page */
        return kind;
    }
    if (posix_child(path)) {
        int id = posix_lookup(path);
        if (id < 0) return id;
        *size = ipc->shared[id].length;
        return SHM_NODE;
    }
#endif
    /* Debian's runit looks for an executable transient marker. Keep it
       out of ext2 so a previous boot cannot force another reboot. */
    if (EQ(path, "/run/runit.reboot") || EQ(path, "/etc/runit/reboot"))
        return process_wants_reboot() ? COMMAND : -ENOENT;
#ifdef NATIVE_DESKTOP
    if (!desktop_visible(path)) return -EACCES;
    struct guest_link *link = guest_link_find(path);
    if (link) {
        if (!link->ino) return -EIO;
        if (process_uid() != DESKTOP_UID || !desktop_tree(path)) return -EACCES;
        *size = strlen(link->target);
        return LINK_NODE;
    }
#endif
    if (pipe_target(path)) return PIPE_NODE;
    if (*path != '/') {
        const struct file *f = internal_file(path);
        if (!f) return -ENOENT;
#ifdef NATIVE_DESKTOP
        if (removed_dir(f)) return -ENOENT; /* never reopen via a proc link */
#endif
        if (f->kind == SHM_NODE) *size = ipc->shared[f->shm].length;
        return f->kind;
    }
    if (bound_name(path)) return SOCKET_NODE;
    if (tty_device(path)) return TTY_NODE;
#ifdef NATIVE_DESKTOP
    if (pt_child(path)) return -ENOENT;
#endif
    if (input_child(path)) return input_device(path) >= 0 ? INPUT_NODE : -ENOENT;
    if (EQ(path, "/dev/null")) return NULL_NODE;
    if (urandom(path)) return URANDOM_NODE;
    /* Reserve the device name even without a display: O_CREAT must never
     * fall through to the data disk. Merely looking up fb0 does not switch modes. */
    if (framebuffer(path)) return display_ready() ? FB_NODE : -ENODEV;
    if (render_device(path)) return display_vmware() ? RENDER_NODE : -ENODEV;
    if (command(path)) return COMMAND;
#ifdef NATIVE_DESKTOP
    if (home_path(path)) {
        int rc = home_stat(path, size);
        return rc < 0 ? rc : rc ? DIR_NODE : FILE_NODE;
    }
#endif
#ifdef NATIVE_DESKTOP
    if (EQ(path, "/etc/resolv.conf")) {
        resolver_text(size);
        return PACKAGE_NODE;
    }
#endif
    if (package_file(path, size)) return PACKAGE_NODE;
    *size = 0;
    if (virtual_dir(path)) return DIR_NODE;
    if (proc_tree(path)) return proc_kind(path);
    if (archive_only) return -ENOENT;
    char buf[FS_MAX_FILE + 1];
    int rc = status(fs_read(path, buf));
    if (rc == -EISDIR) return DIR_NODE;
    if (rc < 0) return rc;
    *size = strlen(buf);
    return FILE_NODE;
}

#ifdef NATIVE_DESKTOP
/* A bound socket name is a VFS object, distinct from a live endpoint.
   Permit metadata-only access to the caller's own desktop names. */
static int socket_path_allowed(const char *p)
{
    struct binding *b = bound_name(p);
    return b && b->uid == process_ipc_owner() && desktop_tree(p);
}
#include "mounts.inc"
#include "empty_root.inc"
#endif

/* A pathname socket needs search permission through the same tree as
   openat, but connecting is not program execution (including on noexec). */
static int resolve_socket(const char *arg, char *out, int binding)
{
#ifdef NATIVE_DESKTOP
    if (process_mntns()) {
        unsigned direct;
        TRY(m_walk_view(CWD, arg, out, binding ? RES_ENTRY : 0, &direct));
        if (m_ram(out)) return -EACCES;
        return binding ? m_bind_access(direct, out, 0) : 0;
    }
#endif
    TRY(resolve(CWD, arg, out, binding ? RES_ENTRY : 0));
    return binding && !may_change(out) ? -EACCES : 0;
}

int vfs_resolve(const char *arg, char *out)
{
    TRY(resolve(CWD, arg, out, 0));
#ifdef NATIVE_DESKTOP
    if (process_mntns() && (m_ram(out) || (m_last->flags & M_NOEXEC))) return -EACCES;
#endif
    return 0;
}

#ifdef NATIVE_DESKTOP
/* pv_runtime_create_copy() builds a new sysroot with hard links in
   tmp-XXXXXX/usr on each run. Its volatile backing path is not a trust
   anchor. Check the visible mount, resolved name and exact source, then
   have home_image check the matching tool-specific SHA-256 pin. */
static const char *runtime_tool(const char *path)
{
    if (!process_mntns() || !m_home_root() || !m_last ||
        !(m_last->flags & M_RO) || (m_last->flags & M_NOEXEC) ||
        !EQ(m_last->dst, "/usr") ||
        (strncmp(m_logical, "/usr/bin/", 9) && !EQ(m_logical, "/usr/libexec/lsof")) ||
        m_match(m_logical, 0) != m_last) return NULL;
    char expected[PATH];
    if (m_replace(expected, m_logical, m_last->dst, m_last->src) ||
        !EQ(expected, path) || !beneath(path, profile_home())) return NULL;
    if (EQ(m_logical, "/usr/libexec/lsof")) return "lsof";
    const char *tool = m_logical + 9;
    if (EQ(tool, "sh")) return "dash";
    if (EQ(tool, "dash") || EQ(tool, "bash") || EQ(tool, "env") ||
        EQ(tool, "dirname") || EQ(tool, "readlink") || EQ(tool, "lsof") ||
        EQ(tool, "steam-runtime-launch-client")) return tool;
    return NULL;
}

/* Set *slot to a private runtime linker snapshot, or -1 for
 * the ordinary unchanged package path. Errors never fall back to a
 * different filesystem. A loader pin cannot authorize direct execve. */
int vfs_interp_snapshot(const char *requested, unsigned elf_class, int *slot,
                        const unsigned char **image, unsigned long *bytes)
{
    char path[PATH];
    if (vfs_resolve(requested, path)) return -ENOENT;
    *slot = -1;
    if (EQ(path, requested)) return 0;
    if (!process_mntns() || !(m_last->flags & M_RO) ||
        (elf_class != 1 && elf_class != 2) ||
        !EQ(requested, elf_class == 1 ? "/lib/ld-linux.so.2" : "/lib64/ld-linux-x86-64.so.2"))
        return -EACCES;
    int id = home_image(path, image, bytes, elf_class);
    if (id < 0) return id;
    *slot = id;
    return 0;
}
#endif

static int open_file(const char *p, unsigned flags, unsigned mode, unsigned direct)
{
#ifndef NATIVE_DESKTOP
    (void)mode;
    (void)direct;
#else
    struct fifo_wait *wait = &table->fifo_waits[process_slot()];
    if (wait->file) return fifo_resume(wait);
#endif
    int fd = free_fd(0);
    if (fd < 0) return fd;
    struct file *f = free_file();
    if (!f) return -EMFILE;
#ifdef NATIVE_DESKTOP
    if (process_mntns()) {
        if ((m_last->flags & M_RO) && (flags & (3 | TRUNC | CREATE))) return -EROFS;
        if (m_ram(p)) return m_open(p, flags, mode, fd, f);
    }
    if (posix_child(p)) return posix_open(p, flags, mode, fd, f);
#endif
    const char *target = link_target(p);
    if ((flags & NOFOLLOW) && (target || EQ(p, "/proc/self") || EQ(p, "/proc/thread-self")))
        return -ELOOP;
    /* A proc descriptor link grants access to that particular open object.
       Never reconstruct a memfd from the printable "memfd:[NN]" name. */
    if (target && *target != '/') {
        struct file *source = fd_target(p);
#ifdef NATIVE_DESKTOP
        if (!source) return -EACCES; /* peer sockets are metadata only */
        if (removed_dir(source)) return -ENOENT;
#endif
        if (source && source->kind == SHM_NODE)
            return reopen_memfd(source, fd, f, flags);
    }
    if (target) p = target;
    size_t size;
    int type = inspect(p, &size);
#ifdef NATIVE_DESKTOP
    if (sysfs_tree(p) && (flags & (3 | TRUNC | CREATE))) return -EROFS;
    if (type == SOCKET_NODE && (flags & PATH_ONLY)) {
        if (!socket_path_allowed(p)) return -EACCES;
        if (flags & DIRECTORY) return -ENOTDIR;
        /* No f->socket, no endpoint reference. Standard fd setup below
           preserves the owning mount identity for /proc/self/fd/N. */
        type = SOCKET_PATH_NODE;
        flags &= PATH_ONLY | NOFOLLOW | CLOEXEC;
    }
    if (type == LINK_NODE) {
        /* Linux open(2): O_PATH|O_NOFOLLOW obtains a handle to the
           symlink, without looking up or opening its target. Restrict
           this to persistent Home links whose names are pinned while
           the file description is live. */
        if ((flags & (PATH_ONLY | NOFOLLOW)) != (PATH_ONLY | NOFOLLOW) ||
            guest_link_find(p) != &disk_link)
            return (flags & CREATE) && (flags & EXCL) ? -EEXIST : -ELOOP;
        if (flags & DIRECTORY) return -ENOTDIR;
        flags &= PATH_ONLY | NOFOLLOW | CLOEXEC;
    }
    if (process_uid() || process_mntns()) {
        if (!process_console_user() && (type == FB_NODE || type == INPUT_NODE ||
            (type == TTY_NODE && !pt_access(p))))
            return -EACCES;
        if (type == FILE_NODE && !desktop_tree(p) && !EQ(p, "/etc/os-release") &&
            !EQ(p, "/etc/passwd") && !EQ(p, "/etc/group") && !EQ(p, "/etc/hosts") &&
            !EQ(p, "/etc/machine-id") && !EQ(p, "/etc/resolv.conf")) return -EACCES;
        if (process_mntns() && home_path(p) && (flags & (3 | TRUNC | CREATE)) &&
            type >= 0 && type != FILE_NODE && type != DIR_NODE) {
            if (type != PIPE_NODE || !fifo_find(p)) return -EACCES;
            TRY(m_bind_access(direct, p, 0));
        }
        if ((type == -ENOENT && (flags & CREATE)) ||
            (type == FILE_NODE && (flags & (3 | TRUNC)))) {
            if (process_mntns() && (flags & PATH_ONLY)) return -EACCES;
            TRY(m_home_change(direct, p, 0));
        }
    }
#endif
    if (type == -ENOENT && (flags & CREATE) && !(flags & DIRECTORY)) {
        if (input_child(p) || proc_tree(p)) return -EROFS;
#ifdef NATIVE_DESKTOP
        if (pt_child(p)) return -EROFS;
#endif
#ifdef NATIVE_DESKTOP
        if (home_path(p)) {
            TRY(home_create(p, 0, mode & ~runtime_umask()));
            notify_created(p, 0);
        } else
#endif
        TRY(status(fs_touch(p)));
        /* A new inode is empty. Do not truncate it again or flush a second
           metadata transaction while opening a new redirected file. */
        flags &= ~TRUNC;
        type = FILE_NODE;
    } else if (type < 0) return type;
    else if ((flags & CREATE) && (flags & EXCL)) return -EEXIST;
    if ((flags & DIRECTORY) && type != DIR_NODE) return -ENOTDIR;
    if (type == DIR_NODE && (flags & 3)) return -EISDIR;
    if (type == PIPE_NODE) {
        struct channel *q = pipe_target(p);
        if (!q) return -ENOENT;
#ifdef NATIVE_DESKTOP
        if (fifo_meta(q)->ino) return fifo_open(q, flags, direct, m_home_root());
#endif
        return pipe_end(q, flags);
    }
    if (type == URANDOM_NODE && (flags & (3 | TRUNC))) return -EACCES;
#ifdef NATIVE_DESKTOP
    if (type == NS_NODE) {
        if (flags & NOFOLLOW) return -ELOOP;
        if (flags & (3 | TRUNC)) return -EROFS;
        unsigned ino = ns_handle_inode(p);
        if (!ino) return -ENOENT;
        *f = (struct file){ .kind = NS_NODE, .refs = 1, .userns_serial = ino };
        proc_ns_name(f->path, ino, p);
        current.fd[fd] = (struct descriptor){f, !!(flags & CLOEXEC)};
        return fd;
    }
    if (type == TTY_NODE) {
        unsigned device = pt_device(p);
        if (device == 0x502) return pt_open(1, 0, flags);
        if (device) return pt_open(0, device - 0x8800u, flags);
        if (EQ(p, "/dev/tty")) {
            int pair = pt_session(runtime_sid());
            if (pair >= 0) return pt_open(0, pair, flags);
        }
    }
#endif
    if (type == COMMAND || type == SHM_NODE || type == SOCKET_NODE || type == INET_NODE ||
        type == EPOLL_NODE || type == EVENT_NODE || type == SIGNAL_NODE || type == INOTIFY_NODE)
        return -EACCES;
    if ((flags & (3 | TRUNC)) &&
        (type == PACKAGE_NODE || (type == PROC_NODE && !proc_can_write(p)))) return -EROFS;
    if (type == FILE_NODE && size && (flags & TRUNC) && (flags & 3)) {
#ifdef NATIVE_DESKTOP
        if (home_path(p)) TRY(notify_change(p, IN_MODIFY, home_resize_file(p, 0)));
        else
#endif
        TRY(status(fs_write(p, "")));
    }
    if (type == RENDER_NODE) {
        /* Only the desktop controls the lifetime and mode of the display.
           This fd holds no reference to scanout, even after dup or fork. */
        if ((flags & (3 | TRUNC)) != 2) return -EACCES;
        if (!display_active()) return -ENODEV;
    }
    if (type == FB_NODE) {
        /* One display reference per open description, shared by dup and fork. */
        if ((flags & 3) == 3) return -EINVAL;
        if (display_acquire() < 0) return -ENODEV;
    }
    if (type == INPUT_NODE) {
        /* Only the first open claims the stream. dup and fork share its
         * status flags and queue until drop releases the last reference. */
        if (flags & (3 | TRUNC)) return -EACCES;
        f->device = input_device(p);
        TRY(input_open(f->device));
    } else f->pos = 0;
    f->refs = 1;
    f->flags = flags & ~(CREATE | EXCL | TRUNC | CLOEXEC);
    f->kind = type;
    proc_open_name(f, p);
#ifdef NATIVE_DESKTOP
    f->removed_ino = 0;
    f->mnt_serial = process_mnt_serial();
    f->mnt_id = f->mnt_serial ? m_last->id : 0;
    f->home_root = 0;
    if (direct && f->mnt_id == direct && home_path(p) &&
        (type == FILE_NODE || type == DIR_NODE) && !m_home_change(direct, p, 1))
        f->home_root = m_home_root();
#endif
    current.fd[fd] = (struct descriptor){f, !!(flags & CLOEXEC)};
#ifdef NATIVE_DESKTOP
    if (type == FILE_NODE || type == DIR_NODE || type == PACKAGE_NODE)
        notify_event(f->path, IN_OPEN, type == DIR_NODE, 0);
#endif
    return fd;
}

int vfs_init(void)
{
    active_slot = 0;
    generation[0] = ++next_generation;
    memset(thread_names, 0, sizeof thread_names);
    memset(ipc, 0, sizeof *ipc);
#ifdef NATIVE_DESKTOP
    /* Neither the supervisor IPC pool nor this table is cleared by boot.S. */
    memset(table, 0, sizeof *table);
    memset(pts, 0, sizeof *pts);
#else
    memset(files, 0, sizeof files);
    memset(contexts, 0, sizeof contexts);
#endif
    strcpy(current.cwd, "/");
    /* A shell can still use its terminal when no data disk is mounted. */
    for (int i = 0; i < 3; ++i) TRY(open_file("/dev/tty", 2, 0, 0));
    int rc = fs_mount();
    archive_only = rc < 0;
    return rc;
}

#ifdef NATIVE_DESKTOP
/* Recheck the mount at mmap time, including descriptors held over a
   restrict-only remount. A detached or foreign mount cannot grant exec. */
int vfs_mount_noexec(int fd)
{
    struct file *f = get(fd);
    if (!f || !f->mnt_serial || (f->kind != FILE_NODE && f->kind != PACKAGE_NODE)) return 0;
    if (!process_mntns() || f->mnt_serial != process_mnt_serial()) return 1;
    struct m_entry *e = m_from_fd(f);
    return !e || (e->flags & M_NOEXEC);
}

int vfs_is_tmpfs(int fd)
{
    struct file *f = get(fd);
    return f && f->kind == FILE_NODE && m_ram(f->path);
}

#ifdef NATIVE_DIAGNOSTICS
/* Classify only known file-backed code. Never publish an address, file
   name, memory content or an instruction stream. */
unsigned vfs_diag_listener_port(int fd)
{
    const struct file *f = get(fd);
    unsigned char ip[4];
    unsigned port = 0;
    if (!f || f->kind != INET_NODE || inet_name(f->inet.id, 0, ip, &port)) return 0;
    return (ip[0] == 127 || !(ip[0] | ip[1] | ip[2] | ip[3])) ? port : 0;
}

unsigned vfs_diag_backing(int fd)
{
    const struct file *f = get(fd);
    if (!f) return 0;
    if (f->kind == SHM_NODE) return !strncmp(f->path, "pshm:[", 6) ? 1 : 2;
    if (vfs_is_tmpfs(fd)) return 3;
    if (f->kind == FILE_NODE && home_path(f->path)) return 4;
    return 5;
}

unsigned vfs_diag_ip_type(int fd)
{
    const struct file *f = get(fd);
    return f && f->kind == INET_NODE ? f->inet.type : 0;
}

unsigned vfs_diag_library(int fd)
{
    const struct file *f = get(fd);
    if (!f || (f->kind != FILE_NODE && f->kind != PACKAGE_NODE)) return 0;
    const char *base = f->path;
    for (const char *q = base; *q; ++q) if (*q == '/') base = q + 1;
    static const char *const names[] = {
        "libc.", "libc-", "ld-linux", "ld-2.", "libpthread", "libstdc++",
        "libgcc_s", "libX11", "libxcb", "libXrandr", "libGL", "libEGL",
        "libvulkan", "libSDL", "libpulse", "libaudio", "libpipewire", "libasound",
        "libdbus-", "libglib-", "steamui.so", "steamclient.so", "libtier0_s.", "libcef.so",
        "libvstdlib_s.", "libgtk", "crashhandler", "libavcodec", "libnss", "libfontconfig",
        "libfreetype", "libpango", "libcairo", "libgobject-", "libgio-", "libsystemd",
        "libcurl", "libm.", "libm-", "libdl.", "librt.", "libffi",
        "libudev", "libtcmalloc", "libopenal", "libXext", "libXrender", "libXfixes"
    };
    for (unsigned i = 0; i < sizeof names / sizeof *names; ++i)
        if (!strncmp(base, names[i], strlen(names[i]))) return i + 1;
    return 0;
}
#endif

int vfs_is_home(int fd)
{
    struct file *f = get(fd);
    return f && f->kind == FILE_NODE && !(f->flags & PATH_ONLY) && (f->flags & 3) != 1 && home_path(f->path);
}

/* A multi-megabyte ELF segment used to resolve the full Home pathname and
   search every shared object on each 4 KiB read. Keep the resolved inode
   and writer together for this mapping, never across syscalls. */
int vfs_home_view(int fd, int reuse, struct home_view *view)
{
    if (!vfs_is_home(fd)) return -EBADF;
    TRY(open_home_view(get(fd)->path, view));
    /* Writable aliases can change bytes without a syscall. */
    if (reuse && view->writer < 0) view->key = home_image_key(view->inode);
    return 0;
}
#endif

int vfs_is_package(int fd)
{
    struct file *f = get(fd);
    return f && f->kind == PACKAGE_NODE;
}

/* A private view copies bytes or pins full memfd pages via vfs_shm_get.
 * The latter keeps server changes visible to Wine until the first write.
 * Never lend a pointer to a write-only file or a non-file descriptor. */
const unsigned char *vfs_mapping(int fd, unsigned long *size)
{
    struct file *f = get(fd);
    if (!size) return NULL;
    *size = 0;
    if (!f || (f->flags & PATH_ONLY) || (f->flags & 3) == 1) return NULL;
    if (f->kind == SHM_NODE) {
        *size = ipc->shared[f->shm].length;
        return (const unsigned char *)shm_address(f->shm);
    }
#ifdef NATIVE_DESKTOP
    if (vfs_is_tmpfs(fd)) {
        struct m_node *n = m_find(f->path);
        if (!n || !m_from_fd(f) || n->dir || n->symlink) return NULL;
        *size = n->size;
        return m_bytes(n);
    }
    if (f->kind == PACKAGE_NODE && EQ(f->path, "/etc/resolv.conf")) return resolver_text(size);
#endif
    return f->kind == PACKAGE_NODE ? pkg_lookup(f->path, size) : NULL;
}

/* This console is monochrome. Discard SGR color controls even when
 * split across writes, without passing raw escapes to the host terminal. */
static void tty_print(char c)
{
    static unsigned esc;
    if (c == 27) { esc = 1; return; }
    if (esc == 1 && c == '[') { esc = 2; return; }
    if (esc >= 2 && esc < 48 && ((c >= '0' && c <= '9') || c == ';' || c == ':')) {
        ++esc;
        return;
    }
    int color = esc >= 2 && c == 'm';
    esc = 0;
    if (!color) console_putc(c);
}

/* The last mapped page can extend past the visible framebuffer. Never use
 * that padding as part of the device, including for positioned I/O. */
static long fb_transfer(struct file *f, unsigned char *buf, size_t count, int writing)
{
    volatile unsigned char *pixels = display_pixels();
    if (!pixels) return -ENODEV;
    size_t bytes = display_bytes();
    if (f->pos >= bytes) return writing ? -ENOSPC : 0;
    if (count > bytes - f->pos) count = bytes - f->pos;
    pixels += f->pos;
    if (writing) {
        for (size_t i = 0; i < count; ++i) pixels[i] = buf[i];
        display_written(f->pos, count);
    } else {
        for (size_t i = 0; i < count; ++i) buf[i] = pixels[i];
    }
    f->pos += count;
    return count;
}

/* NSS and other libraries open /dev/urandom directly. Use exactly the
   getrandom source and user-memory validation, including its hardware
   failure path. The syscall returns at most 256 bytes per invocation.
   Bound time spent in a single nonpreemptible device read. */
static long urandom_read(char *buf, size_t count)
{
    size_t done = 0;
    if (count > 65536) count = 65536;
    while (done < count) {
        long n = runtime_call(318, (unsigned long)(buf + done), count - done, 0, 0, 0, 0);
        if (n <= 0) {
            if (done) return done;
            if (n == -ENOSYS) return -ENODEV;
            return n ? n : -EIO;
        }
        done += n;
    }
    return done;
}

static long transfer(int fd, char *buf, size_t count, int writing)
{
    struct file *f = get(fd);
    if (!f || (f->flags & PATH_ONLY) || (f->flags & 3) == (writing ? 0u : 1u)) return -EBADF;
#ifdef NATIVE_DESKTOP
    if (m_ram(f->path)) return m_io(f, buf, count, writing);
    if (f->kind == SYSFS_NODE) return writing ? -EROFS : sysfs_read(f, buf, count);
    if (f->kind == INOTIFY_NODE) {
        struct vector v = {(unsigned long)buf, count};
        return writing ? -EBADF : notify_read(f, &v, 1, count);
    }
    if (f->kind == SIGNAL_NODE) {
        struct vector v = {(unsigned long)buf, count};
        return signal_io(f, &v, 1, count, writing);
    }
    if (f->kind == INET_NODE) {
        struct vector v = {(unsigned long)buf, count};
        return ip_vectors(f, &v, 1, count, writing, 0, NULL);
    }
#endif
    if (!count && !(writing && f->kind == SOCKET_NODE)) return 0;
    if (f->kind == RENDER_NODE || f->kind == NS_NODE) return -EINVAL;
    if (f->kind == FB_NODE) return fb_transfer(f, (unsigned char *)buf, count, writing);
#ifdef NATIVE_DESKTOP
    if (pt_fd(f)) return ep_after_io(f, pt_io(f, buf, count, writing), writing);
#endif
    if (f->kind == INPUT_NODE) {
        long n = ep_after_io(f, input_read(f->device, buf, count, 1), 0);
        return n == -EAGAIN ? would_block(f, 0) : n;
    }
    if (f->kind == EVENT_NODE) return event_io(f, buf, count, writing);
    if (f->kind == SHM_NODE) return shm_io(f, buf, count, writing);
    if (f->kind == PROC_NODE) return proc_io(f, buf, count, writing);
    if (f->kind == PIPE_NODE || f->kind == SOCKET_NODE) {
        struct vector v = { (unsigned long)buf, count };
        if (f->kind == PIPE_NODE) return pipe_io(f, &v, 1, count, writing);
        return stream_io(f, &v, 1, count, writing, 0, NULL);
    }
    if (f->kind == EPOLL_NODE) return -EINVAL;
    if (f->kind == DIR_NODE) return -EISDIR;
    if (f->kind == NULL_NODE) return writing ? (long)count : 0;
    if (f->kind == URANDOM_NODE) return writing ? -EBADF : urandom_read(buf, count);
    if (f->kind == TTY_NODE) {
        if (!writing) {
            if (!tty_ready()) return would_block(f, 0);
            return ep_after_io(f, tty_read(buf, count), 0);
        }
#ifdef NATIVE_DESKTOP
        if (process_uid() && !process_console_user()) {
            /* Diagnostic output only. Do not feed console escape state. */
            for (size_t i = 0; i < count; ++i) {
                unsigned char ch = buf[i];
                if (ch == '\n' || ch == '\t' || (ch >= 32 && ch != 127)) console_putc(ch);
            }
            return count;
        }
#endif
        if (count == 7 && !memcmp(buf, "\033[2J\033[H", 7)) {
            console_clear();
            return 7;
        }
        for (size_t i = 0; i < count; ++i) tty_print(buf[i]);
        return count;
    }

    if (f->kind == PACKAGE_NODE) {
        size_t length;
        const unsigned char *data = vfs_mapping(fd, &length);
        if (!data) return -EIO;
        if (writing) return -EROFS;
        if (f->pos >= length) return 0;
        if (count > length - f->pos) count = length - f->pos;
        memcpy(buf, data + f->pos, count);
        f->pos += count;
#ifdef NATIVE_DESKTOP
        if (count) notify_event(f->path, IN_ACCESS, 0, 0);
#endif
        return count;
    }

#ifdef NATIVE_DESKTOP
    if (f->kind == FILE_NODE && home_path(f->path)) {
        if (writing) TRY(m_home_fd_write(f));
        unsigned long pos = f->pos;
        if (writing && (f->flags & APPEND)) TRY(home_stat(f->path, &pos));
        long result = writing ? home_write(f->path, pos, buf, count) :
                                home_read_view(f->path, pos, buf, count);
        if (result > 0) {
            if (writing) TRY(home_refresh(f->path, pos, (size_t)result));
            f->pos = pos + result;
            notify_event(f->path, writing ? IN_MODIFY : IN_ACCESS, 0, 0);
        }
        return result;
    }
#endif
    if (writing && process_uid()) return -EACCES;
    char data[FS_MAX_FILE + 1];
    TRY(status(fs_read(f->path, data)));
    size_t len = strlen(data);
#ifdef NATIVE_DESKTOP
    /* NSS and launcher must agree. Project the immutable enrolled user's
       home in this one read buffer. Never edit the ext2 account file.
       The fixed-width substitution also preserves offset reads and stat. */
    _Static_assert(sizeof STEAM_HOME == sizeof DESKTOP_HOME &&
                   sizeof STEAM_TMP == sizeof DESKTOP_TMP, "profile path widths");
    _Static_assert(sizeof GAME_HOME == sizeof DESKTOP_HOME &&
                   sizeof GAME_TMP == sizeof DESKTOP_TMP, "game path widths");
    if (process_domain() && EQ(f->path, "/etc/passwd")) {
        const char prefix[] = ":x:1000:1000:Desktop:";
        const char field[] = ":x:1000:1000:Desktop:" DESKTOP_HOME ":";
        for (size_t i = 0; i + sizeof(field) - 1 <= len; ++i) {
            if (data[i] == ':' && !memcmp(data + i, field, sizeof(field) - 1)) {
                memcpy(data + i + sizeof(prefix) - 1, profile_home(), sizeof(DESKTOP_HOME) - 1);
                break;
            }
        }
    }
#endif
    if (writing) {
        size_t pos = (f->flags & APPEND) ? len : f->pos;
        if (pos > len) return -EOPNOTSUPP; /* no holes or embedded NULs */
        if (count > FS_MAX_FILE - pos) return -EFBIG;
        for (size_t i = 0; i < count; ++i)
            if (!buf[i]) return -EOPNOTSUPP;
        memcpy(data + pos, buf, count);
        if (pos + count > len) data[pos + count] = 0;
        TRY(status(fs_write(f->path, data)));
        f->pos = pos + count;
    } else {
        if (f->pos >= len) return 0;
        if (count > len - f->pos) count = len - f->pos;
        memcpy(buf, data + f->pos, count);
        f->pos += count;
    }
    return count;
}

void vfs_output(int fd, const char *text)
{
    (void)transfer(fd, (char *)text, strlen(text), 1);
}

static long transfer_vectors(int fd, struct file *f, size_t count, size_t bytes, int writing)
{
#ifdef NATIVE_DESKTOP
    if (writing && f->kind == PROC_NODE && f->userns_serial) {
        /* Validate a vectored ID map as a single transaction. */
        char text[4096];
        if (bytes >= sizeof text) return -EINVAL;
        size_t used = 0;
        for (size_t i = 0; i < count; ++i) {
            struct vector v = ipc->vectors[i];
            if (v.len) memcpy(text + used, (const void *)v.base, v.len);
            used += v.len;
        }
        return proc_io(f, text, bytes, 1);
    }
    if (f->kind == INOTIFY_NODE)
        return writing ? -EBADF : notify_read(f, ipc->vectors, count, bytes);
    if (f->kind == SIGNAL_NODE)
        return signal_io(f, ipc->vectors, count, bytes, writing);
    if (f->kind == INET_NODE)
        return ip_vectors(f, ipc->vectors, count, bytes, writing, 0, NULL);
#endif
    if (f->kind == SOCKET_NODE)
        return stream_io(f, ipc->vectors, count, bytes, writing, 0, NULL);
    if (f->kind == PIPE_NODE) return pipe_io(f, ipc->vectors, count, bytes, writing);
    if (f->kind == EVENT_NODE) return event_vectors(f, count, bytes, writing);
    long total = 0;
    for (size_t i = 0; i < count; ++i) {
        struct vector v = ipc->vectors[i];
        if (!v.len) continue;
        long n = transfer(fd, (char *)v.base, v.len, writing);
        if (n < 0) return total ? total : n;
        total += n;
        if ((size_t)n != v.len) break;
    }
    return total;
}

static long vectored(int fd, unsigned long p, size_t count, int writing)
{
    struct file *f = get(fd);
    if (!f || (f->flags & 3) == (writing ? 0u : 1u)) return -EBADF;
    size_t bytes;
    TRY(vectors_copy(p, count, writing, &bytes));
    return transfer_vectors(fd, f, count, bytes, writing);
}

static int unseekable(const struct file *f)
{
    return f->kind == INOTIFY_NODE || f->kind == NS_NODE ||
           f->kind == SIGNAL_NODE || f->kind == RENDER_NODE ||
           f->kind == TTY_NODE ||
           f->kind == PIPE_NODE || f->kind == INPUT_NODE ||
           f->kind == SOCKET_NODE || f->kind == INET_NODE || f->kind == EPOLL_NODE || f->kind == EVENT_NODE;
}

static long seek(int fd, long offset, int whence)
{
    struct file *f = get(fd);
    if (!f) return -EBADF;
    if (f->flags & PATH_ONLY) return -EBADF;
    if (f->kind == NULL_NODE || f->kind == URANDOM_NODE) return 0;
    if (unseekable(f)) return -ESPIPE;
    if (proc_stale(f)) return -ENOENT;
#ifdef NATIVE_DESKTOP
    if ((whence == 3 || whence == 4) && f->kind == FILE_NODE && home_path(f->path)) {
        long next = home_seek(f->path, offset, whence);
        if (next >= 0) f->pos = next;
        return next;
    }
#endif
    size_t base = 0;
    if (whence == 1) base = f->pos;
    else if (whence == 2) {
        if (f->kind == FB_NODE) base = display_bytes();
        else TRY(inspect(f->path, &base));
    }
    else if (whence) return -EINVAL;
    long next;
    if (__builtin_add_overflow((long)base, offset, &next) || next < 0)
        return -EINVAL;
    if (f->kind == FB_NODE && (size_t)next > display_bytes()) return -EINVAL;
    f->pos = next;
    return next;
}

/* Linux x86-64 stat, including timestamps and reserved words. */
struct linux_stat {
    unsigned long dev, ino, links;
    uint32_t mode, uid, gid, pad;
    unsigned long rdev, size, blksize, blocks, times[6], reserved[3];
};
_Static_assert(sizeof(struct linux_stat) == 144, "x86-64 stat");

static uint64_t file_id(const char *p)
{
    uint64_t id = 2;
    while (*p) id = id * 31 + (unsigned char)*p++;
    return id ? id : 1;
}

static int file_info(const char *p, struct linux_stat *out, int nofollow)
{
    const char *target = link_target(p);
    char self[32];
    if (nofollow && !target) target = proc_self_link(p, self);
    if (target && !nofollow) p = target;
    struct linux_stat s = { .dev = 1, .ino = file_id(p), .links = 1, .blksize = 1024 };
#ifdef NATIVE_DESKTOP
    if (!strncmp(p, "dir:[", 5) && !(target && nofollow)) {
        const struct file *held = internal_file(p);
        if (removed_dir(held)) {
            s.dev = 8;
            s.ino = held->removed_ino;
            s.links = 0;
            s.mode = 0040000 | held->removed_mode;
            s.uid = process_map_id(held->removed_uid, 0);
            s.gid = process_map_id(held->removed_uid, 1);
            s.blksize = home_block_size();
            home_times(s.ino, s.times);
            *out = s;
            return 0;
        }
    }
    if (sysfs_tree(p) && !(target && nofollow)) {
        const struct sysfs_entry *entry = sysfs_find(p);
        if (!entry) return -ENOENT;
        s.dev = SYSFS_DEV;
        s.ino = (entry - sysfs_entries) + 1;
        s.mode = entry->value ? 0100444 : 0040555;
        s.links = entry->value ? 1 : 2;
        if (!entry->value)
            for (unsigned i = 1; i < sysfs_count; ++i)
                if (!sysfs_entries[i].value && sysfs_child(p, &sysfs_entries[i])) ++s.links;
        s.size = entry->value ? 4096 : 0;
        s.blksize = 4096;
        s.uid = process_map_id(0, 0);
        s.gid = process_map_id(0, 1);
        *out = s;
        return 0;
    }
    if (m_ram(p) && !(target && nofollow)) {
        struct m_node *n = m_find(p);
        if (!n) return -ENOENT;
        s.mode = (n->symlink ? 0120000 : n->dir ? 0040000 : 0100000) | n->mode;
        s.dev = 10;
        s.size = n->size;
        s.blocks = (s.size + 511) / 512;
        s.uid = process_map_id(process_uid(), 0);
        s.gid = process_map_id(process_uid(), 1);
        *out = s;
        return 0;
    }
#endif
    int type;
    if (target && nofollow) {
        type = LINK_NODE;
        s.size = strlen(target);
    } else type = inspect(p, &s.size);
    if (type < 0) return type;
    if (type == FILE_NODE || (type == DIR_NODE && !proc_tree(p) && !fd_dir(p) && !EQ(p, INPUT_DIR))) {
#ifdef NATIVE_DESKTOP
        int ino = home_path(p) ? home_ino(p) : fs_ino(p);
        if (home_path(p)) s.dev = 8;
#else
        int ino = fs_ino(p);
#endif
        if (ino > 0) s.ino = (unsigned)ino;
        else if (type == DIR_NODE && virtual_dir(p))
            s.dev = base_dir(p) ? 3 : 4;
        else return status(ino);
    } else {
        /* Synthetic devices and commands have their own inode namespace. */
        s.dev = 3;
    }
    switch (type) {
    case DIR_NODE:
        s.mode = (EQ(p, INPUT_DIR) || proc_tree(p)) ? 0040555 : 0040755;
        s.links = 2; s.size = 1024; break;
    case PROC_NODE: s.mode = proc_can_write(p) ? 0100644 : 0100444; break;
#ifdef NATIVE_DESKTOP
    case NS_NODE:
        s.dev = 9;
        s.mode = 0100444;
        s.ino = ns_handle_inode(p);
        if (!s.ino) return -ENOENT;
        break;
#endif
    case INPUT_NODE:
        s.mode = 0020444;
        s.rdev = (13u << 8) | (64u + input_device(p)); /* Linux evdev */
        break;
    case TTY_NODE:
        s.mode = 0020666;
        s.rdev = tty_device(p);
#ifdef NATIVE_DESKTOP
        if (s.rdev >= 0x8800u && s.rdev < 0x8800u + PT_COUNT) {
            s.mode = 0020000 | pts->pairs[s.rdev - 0x8800u].mode;
            s.uid = s.gid = pts->pairs[s.rdev - 0x8800u].owner;
        }
#endif
        break;
    case NULL_NODE: s.mode = 0020666; s.rdev = 0x103; break;
    case URANDOM_NODE: s.mode = 0020444; s.rdev = 0x109; s.blksize = 4096; break;
    case FB_NODE: s.mode = 0020666; s.rdev = 29u << 8; s.blksize = 4096; break;
    case RENDER_NODE: s.mode = 0020666; s.rdev = (240u << 8) | 1; break;
    case PIPE_NODE:
        s.mode = 0010600; s.dev = 2; s.blksize = 4096;
#ifdef NATIVE_DESKTOP
        {
            struct channel *q = pipe_target(p);
            if (q && fifo_meta(q)->ino) {
                const struct fifo *fifo = fifo_meta(q);
                s.mode = 0010000 | fifo->mode;
                s.ino = fifo->ino;
                s.links = !!fifo->path[0];
            }
        }
#endif
        break;
    case SHM_NODE:
        s.mode = 0100777;
#ifdef NATIVE_DESKTOP
        if (memfd_noexec(internal_file(p))) s.mode &= ~0111u;
#endif
        s.dev = 5; s.links = 0; s.blksize = 4096; break;
    case INET_NODE: case SOCKET_NODE:
        s.mode = 0140777; s.dev = 6; s.blksize = 4096;
#ifdef NATIVE_DESKTOP
        if (type == INET_NODE) {
            const struct file *ip = internal_file(p);
            if (!ip || ip->kind != INET_NODE) return -ENOENT;
            s.ino = ip->inet_ino;
        }
#endif
        break;
    case INOTIFY_NODE: case SIGNAL_NODE: case EVENT_NODE: case EPOLL_NODE: s.mode = 0600; s.dev = 7; break;
    case COMMAND: s.mode = 0100755; break;
    case PACKAGE_NODE:
        s.dev = 4;
        s.mode = pkg_exec(p) ? 0100555 : 0100444;
        s.blksize = 4096;
        break;
    case LINK_NODE:
        s.mode = 0120777;
#ifdef NATIVE_DESKTOP
        {
            const struct guest_link *link = guest_link_find(p);
            if (link) {
                if (!link->ino) return -EIO;
                s.ino = link->ino;
                if (link == &disk_link) s.dev = 8;
            }
        }
#endif
        break;
    default: s.mode = 0100644; break;
    }
    s.blocks = (type == PACKAGE_NODE || type == SHM_NODE) ? (s.size + 511) / 512 : (s.size ? 2 : 0);
#ifdef NATIVE_DESKTOP
    struct proc_view view;
    if (s.dev == 4 && (type == PACKAGE_NODE || type == DIR_NODE)) {
        unsigned ino = pkg_native_ino(p);
        if (ino) s.ino = ino;
    }
    if (desktop_tree(p) && home_path(p)) s.uid = s.gid = DESKTOP_UID;
    else if (proc_lookup(p, &view)) {
        s.uid = s.gid = process_uid_at(view.leader);
        /* Chromium uses this directory's link count to check the
           thread count before changing namespaces or capabilities. */
        if (type == DIR_NODE && !view.task && EQ(view.leaf, "/task"))
            s.links = 2 + proc_threads(view.pid);
    }
    else if (*p != '/') s.uid = s.gid = process_uid();
    if (type == FILE_NODE && EQ(p, "/etc/shadow")) s.mode = 0100600;
    if (type == NS_NODE) s.uid = s.gid = 0;
    if (type == SHM_NODE) {
        struct posix_key *key = posix_key(p);
        if (key) {
            s.mode = 0100000 | key->mode;
            s.ino = key->ino;
            s.uid = s.gid = ipc_linux_uid(key->uid);
            s.links = !!key->name[0];
        }
    }
    if (EQ(p, PSHM) && type == DIR_NODE) {
        s.dev = 5;
        s.mode = 0041777;
    }
    s.uid = process_map_id(s.uid, 0);
    s.gid = process_map_id(s.gid, 1);
    if (s.dev == 8) {
        s.blksize = home_block_size();
        if (type == FILE_NODE) s.links = home_nlink(s.ino);
        if (type == FILE_NODE || type == LINK_NODE) s.blocks = home_sectors(s.ino);
        home_times(s.ino, s.times);
        s.mode = (s.mode & ~07777u) | home_mode(s.ino);
    }
#endif
    *out = s;
    return 0;
}

#ifdef NATIVE_DESKTOP
#include "stat32.inc"
#endif

static int attributes(const char *p, unsigned long dst, int nofollow)
{
    struct linux_stat s;
    if (!user_writable(dst, sizeof s)) return -EFAULT;
    TRY(file_info(p, &s, nofollow));
    memcpy((void *)dst, &s, sizeof s);
    return 0;
}

/* Linux statx for file and plugin discovery. Only advertise fields this
 * filesystem can report. M3 and newer Home volumes record timestamps. */
struct linux_statx {
    uint32_t mask, blksize;
    uint64_t attributes;
    uint32_t links, uid, gid;
    uint16_t mode, pad;
    uint64_t ino, size, blocks, attributes_mask, timestamps[8];
    uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
    uint64_t unused[14];
};
_Static_assert(sizeof(struct linux_statx) == 256 &&
               offsetof(struct linux_statx, ino) == 32 &&
               offsetof(struct linux_statx, dev_minor) == 140, "x86-64 statx");

static int stat_extended(const char *p, unsigned flags, unsigned mask, unsigned long dst)
{
    if ((flags & ~(EMPTY_PATH | 0x100u | 0x800u | 0x6000u)) ||
        (flags & 0x6000) == 0x6000 || (mask & 0x80000000u)) return -EINVAL;
    if (!user_writable(dst, sizeof(struct linux_statx))) return -EFAULT;
    struct linux_stat s;
    TRY(file_info(p, &s, flags & 0x100));
    struct linux_statx x = {
        .mask = 0x71f, .blksize = s.blksize, .links = s.links,
        .uid = s.uid, .gid = s.gid, .mode = s.mode,
        .ino = s.ino, .size = s.size, .blocks = s.blocks,
        .rdev_major = s.rdev >> 8, .rdev_minor = s.rdev & 255,
        .dev_major = s.dev >> 8, .dev_minor = s.dev & 255
    };
#ifdef NATIVE_DESKTOP
    if (s.dev == 8 && home_extended()) {
        x.mask |= 0xe0; /* STATX_ATIME | STATX_MTIME | STATX_CTIME */
        memcpy(x.timestamps, s.times, 16);
        memcpy(x.timestamps + 4, s.times + 4, 16);
        memcpy(x.timestamps + 6, s.times + 2, 16);
    }
#endif
    memcpy((void *)dst, &x, sizeof x);
    return 0;
}

int vfs_list(const char *p, void (*emit)(const char *, int))
{
#ifdef NATIVE_DESKTOP
    if (m_ram(p)) return m_list(p, emit);
    if (sysfs_tree(p)) return sysfs_list(p, emit);
    if (EQ(p, PSHM)) {
        for (unsigned i = 0; i < SHM_COUNT; ++i)
            if (table->names[i].name[0] && !ipc->shared[i].xauth_owner &&
                table->names[i].uid == process_ipc_owner())
                emit(table->names[i].name, 0);
        return 0;
    }
    if (!desktop_visible(p)) return -EACCES;
    if (process_private_tmp() && (EQ(p, "/run") || EQ(p, "/run/user"))) {
        emit(EQ(p, "/run") ? "user" : "1000", 1);
        return 0;
    }
    if (process_uid() && (EQ(p, "/tmp") || EQ(p, "/home"))) {
        emit(profile_home() + 6, 1);
        return 0;
    }

    if (EQ(p, PTS_DIR)) {
        emit("ptmx", 0);
        for (int i = 0; i < PT_COUNT; ++i) {
            char name[] = { '0' + i, 0 };
            if (pt_holds(i)) emit(name, 0);
        }
        return 0;
    }
    if (pt_child(p)) return pt_device(p) ? -ENOTDIR : -ENOENT;
#endif
    if (EQ(p, INPUT_DIR)) {
        for (unsigned i = 0; i < COUNT(input_paths); ++i)
            emit(input_paths[i] + sizeof INPUT_DIR, 0);
        return 0;
    }
    if (input_child(p)) return input_device(p) >= 0 ? -ENOTDIR : -ENOENT;
    if (proc_dir_entries(p, emit)) return 0;
    if (fd_dir(p)) {
        /* A caller may close each returned fd before the next getdents64.
           Count slots after "." and "..", including holes in the fd table. */
        for (int i = 0; i < NFD; ++i) if (get(i)) {
            char num[11];
            proc_number(num, i);
            proc_cookie = 2 + i;
            emit(num, 0);
        }
        proc_cookie = 0;
        return 0;
    }
    if (proc_tree(p)) return proc_kind(p) < 0 ? -ENOENT : -ENOTDIR;
#ifdef NATIVE_DESKTOP
    if (home_path(p)) {
        TRY(home_list(p, emit));
        fifo_list(p, emit);
        guest_link_list(p, emit);
        list_sockets(p, emit);
        return 0;
    }
#endif
    int rc = status(fs_list(p, emit));
    if (rc < 0) {
        if (!virtual_dir(p)) return rc;
        /* Root and /usr normally get these directories from the ext2 disk. */
        if (EQ(p, "/")) {
            emit("bin", 1); emit("dev", 1); emit("proc", 1); emit("usr", 1);
            if (archive_only) { emit("run", 1); emit("tmp", 1); }
        } else if (EQ(p, "/usr")) emit("bin", 1);
    }
#ifdef NATIVE_DESKTOP
    if (EQ(p, "/") && fs_ino("/sys") <= 0 && !pkg_is_dir("/sys")) {
        sysfs_listing = 1;
        emit("sys", 1);
        sysfs_listing = 0;
    }
#endif
    if (!special(p)) {
        pkg_list(p, emit);
        list_sockets(p, emit);
    }
    if (bin(p))
        for (unsigned i = 0; i < COUNT(commands); ++i) emit(commands[i], 0);
    if (EQ(p, "/dev")) {
#ifdef NATIVE_DESKTOP
        emit("shm", 1);
#endif
        for (unsigned i = 0; i < COUNT(terminals); ++i)
            emit(terminals[i].path + sizeof("/dev/") - 1, 0);
        emit("null", 0); emit("urandom", 0); emit("fd", 1); emit("input", 1);
#ifdef NATIVE_DESKTOP
        emit("ptmx", 0); emit("pts", 1);
#endif
        if (display_ready()) emit("fb0", 0);
        if (display_vmware()) emit("usherb3d", 0);
        emit("stdin", 0); emit("stdout", 0); emit("stderr", 0);
    }
    return 0;
}

/* fs_list has no context argument. Directory enumeration is synchronous. */
static struct {
    char *buf;
    size_t limit, used, index, skip;
    int full, in_dev, in_input;
#ifdef NATIVE_DESKTOP
    int in_pts;
#endif
    const char *proc_dir;
} listing;

static void emit_entry(const char *name, int is_dir)
{
    if (listing.full) return;
    if (proc_cookie) listing.index = proc_cookie;
    if (listing.index++ < listing.skip) return;
    size_t n = strlen(name) + 1;
    uint16_t span = (19 + n + 7) & ~7u;
    if (span > listing.limit - listing.used) { listing.full = 1; return; }
    char *p = listing.buf + listing.used;
    const char *device = NULL;
#ifdef NATIVE_DESKTOP
    char slave[] = PTS_DIR "/0";
    if (listing.in_dev && EQ(name, "ptmx")) device = "/dev/ptmx";
    if (listing.in_pts && EQ(name, "ptmx")) device = PTS_DIR "/ptmx";
    if (listing.in_pts && name[0] >= '0' && name[0] <= '9' && !name[1]) {
        slave[sizeof slave - 2] = name[0];
        device = slave;
    }
#endif
    if (listing.in_dev) {
        if (EQ(name, "fb0")) device = "/dev/fb0";
        if (EQ(name, "usherb3d")) device = USHERB_3D_DEVICE;
        if (EQ(name, "null")) device = "/dev/null";
        if (EQ(name, "urandom")) device = "/dev/urandom";
        for (unsigned i = 0; i < COUNT(terminals); ++i)
            if (EQ(name, terminals[i].path + sizeof("/dev/") - 1))
                device = terminals[i].path;
    } else if (listing.in_input) {
        for (unsigned i = 0; i < COUNT(input_paths); ++i)
            if (EQ(name, input_paths[i] + sizeof INPUT_DIR)) device = input_paths[i];
    }
    uint64_t ino = file_id(socket_entry ? socket_entry : (device ? device : name));
    if (listing.in_dev && EQ(name, "input")) ino = file_id(INPUT_DIR);
#ifdef NATIVE_DESKTOP
    if (listing.in_dev && EQ(name, "pts")) ino = file_id(PTS_DIR);
    if (listing_fifo) ino = listing_fifo->ino;
    if (listing_link) ino = listing_link->ino;
    unsigned native_ino = pkg_native_listing_ino();
    if (native_ino) ino = native_ino;
    if (home_listing_id()) ino = home_listing_id();
    if (sysfs_listing) ino = sysfs_listing;
#endif
    if (listing.proc_dir && name[0] != '.') {
        char full[64]; /* proc task entries and short /proc/self/fd or /dev/fd links */
        char *end = proc_text(full, listing.proc_dir);
        *end++ = '/';
        strcpy(end, name);
        ino = file_id(full);
    }
    memset(p, 0, span);
    memcpy(p, &ino, 8);
    memcpy(p + 8, &listing.index, 8);
    memcpy(p + 16, &span, 2);
    p[18] = device ? 2 : (is_dir ? 4 : 8); /* DT_CHR, DT_DIR, DT_REG */
    if (listing.proc_dir && name[0] != '.' &&
        (fd_dir(listing.proc_dir) || EQ(name, "self") || EQ(name, "thread-self") ||
         EQ(name, "exe") || EQ(name, "cwd") || EQ(name, "user") || EQ(name, "mnt") || EQ(name, "root")))
        p[18] = 10; /* DT_LNK */
    if (socket_entry) p[18] = 12; /* DT_SOCK */
#ifdef NATIVE_DESKTOP
    if (listing.proc_dir && name[0] != '.') {
        size_t len = strlen(listing.proc_dir);
        if ((len >= 3 && EQ(listing.proc_dir + len - 3, "/fd")) ||
            (EQ(listing.proc_dir, "/proc") && EQ(name, "net"))) p[18] = 10;
    }
    if (listing_fifo) p[18] = 1; /* DT_FIFO */
    if (listing_link || home_is_link(home_listing_id())) p[18] = 10; /* DT_LNK */
#endif
    memcpy(p + 19, name, n);
    listing.used += span;
}

static long entries(int fd, unsigned long buf, size_t count)
{
    struct file *f = get(fd);
    if (!f) return -EBADF;
    if (f->kind != DIR_NODE) return -ENOTDIR;
#ifdef NATIVE_DESKTOP
    /* O_PATH directories work as dirfds without granting getdents64. */
    if (f->flags & PATH_ONLY) return -EBADF;
    if (removed_dir(f)) return -ENOENT; /* Linux iterate_dir: IS_DEADDIR */
    if (current.empty_root && !root_handle(f) && !fd_dir(f->path) &&
        !(proc_tree(f->path) && proc_dir(f->path) && !EQ(f->path, "/proc"))) return -EACCES;
    if (process_mntns()) {
        char logical[PATH];
        TRY(m_fd_name(f, logical));
    }
#endif
    if (proc_stale(f)) return -ENOENT;
    if (!user_writable(buf, count)) return -EFAULT;
    listing.buf = (char *)buf;
    listing.in_dev = EQ(f->path, "/dev");
    listing.in_input = EQ(f->path, INPUT_DIR);
#ifdef NATIVE_DESKTOP
    listing.in_pts = EQ(f->path, PTS_DIR);
#endif
    listing.proc_dir = (EQ(f->path, "/proc") || fd_dir(f->path) || proc_dir(f->path))
                       ? f->path : NULL;
    listing.limit = count;
    listing.skip = f->pos;
    listing.used = listing.index = listing.full = 0;
    emit_entry(".", 1);
    emit_entry("..", 1);
    TRY(vfs_list(f->path, emit_entry));
    if (listing.full && !listing.used) return -EINVAL;
    if (listing.index > listing.skip) f->pos = listing.index - listing.full;
#ifdef NATIVE_DESKTOP
    if (listing.used) notify_event(f->path, IN_ACCESS, 1, 0);
#endif
    return listing.used;
}

/* A probe or reapplication of the active mode must not clear VRAM,
 * reset the file offset or switch the console. */
static int fb_mode(struct file *f, unsigned request, unsigned long arg,
                   const struct fb_var_screeninfo *current_mode)
{
    struct fb_var_screeninfo want, reply = *current_mode;
    if (!user_ok(arg, sizeof want) || !user_writable(arg, sizeof reply)) return -EFAULT;
    memcpy(&want, (const void *)arg, sizeof want);
    if (want.activate != FB_ACTIVATE_NOW && want.activate != FB_ACTIVATE_TEST)
        return -EINVAL;
    if (want.xoffset || want.yoffset || want.vmode) return -EINVAL;
    reply.activate = want.activate;
    if (request == FBIOPUT_VSCREENINFO) {
        /* One unpanned BGRX image. Normalize omitted virtual dimensions
         * and channel layout, rejecting changes to timing and format. */
        reply.xres = reply.xres_virtual = want.xres;
        reply.yres = reply.yres_virtual = want.yres;
        if (!want.xres_virtual) want.xres_virtual = reply.xres_virtual;
        if (!want.yres_virtual) want.yres_virtual = reply.yres_virtual;
        if (!want.width) want.width = reply.width;
        if (!want.height) want.height = reply.height;
        if (!want.red.length && !want.green.length && !want.blue.length) {
            want.red = reply.red;
            want.green = reply.green;
            want.blue = reply.blue;
        }
        if (!want.transp.length) want.transp = reply.transp;
        if (memcmp(&want, &reply, sizeof reply)) return -EINVAL;
        int test = want.activate == FB_ACTIVATE_TEST;
        int change = !test && (want.xres != current_mode->xres ||
                               want.yres != current_mode->yres);
        if (change && !(f->flags & 3)) return -EBADF;
        TRY(display_mode(want.xres, want.yres, test));
        if (change) f->pos = 0;
    }
    /* PAN uses only offsets, activation and vmode. Report the actual mode. */
    memcpy((void *)arg, &reply, sizeof reply);
    return 0;
}

/* Each eight-bit truecolor component maps directly to its intensity.
 * No writable palette or alpha channel exists on this display. */
static int fb_get_cmap(unsigned long arg)
{
    struct fb_cmap map;
    _Static_assert(sizeof map == 40, "x86-64 fb_cmap layout");
    if (!user_ok(arg, sizeof map)) return -EFAULT;
    memcpy(&map, (const void *)arg, sizeof map);
    if (!map.len || map.start >= 256 || map.len > 256 - map.start) return -EINVAL;
    uint16_t ramp[256];
    size_t size = map.len * sizeof ramp[0];
    if (!user_writable((unsigned long)map.red, size) ||
        !user_writable((unsigned long)map.green, size) ||
        !user_writable((unsigned long)map.blue, size)) return -EFAULT;
    for (unsigned i = 0; i < map.len; ++i) ramp[i] = (map.start + i) * 257;
    memcpy(map.red, ramp, size);
    memcpy(map.green, ramp, size);
    memcpy(map.blue, ramp, size);
    return 0;
}

static int draw_request(struct file *f, unsigned long arg)
{
    if (!(f->flags & 3)) return -EBADF;
    struct fb_draw_op d;
    if (!user_ok(arg, sizeof d)) return -EFAULT;
    memcpy(&d, (const void *)arg, sizeof d);
    if (d.op < USHERB_FB_CLEAR || d.op > USHERB_FB_RECT) return -EINVAL;
    if (framebuffer_begin() < 0) return -ENODEV;
    switch (d.op) {
    case USHERB_FB_CLEAR: framebuffer_clear(d.color); break;
    case USHERB_FB_PIXEL: framebuffer_pixel(d.x, d.y, d.color); break;
    case USHERB_FB_RECT: framebuffer_rect(d.x, d.y, d.width, d.height, d.color); break;
    }
    framebuffer_end();
    return 0;
}

static int fb_ioctl(struct file *f, unsigned request, unsigned long arg)
{
    if (!display_active()) return -EIO;
    if (request == USHERB_FB_3D) return (f->flags & 3) ? svga_render_ioctl(arg) : -EBADF;
    if (request == USHERB_FB_3D_TEX) return (f->flags & 3) ? svga_render_tex_ioctl(arg) : -EBADF;
    if (request == USHERB_FB_3D_SIZE) return (f->flags & 3) ? svga_render_size_ioctl(arg) : -EBADF;
    /* Never expose physical addresses or uninitialized ABI padding. */
    static struct fb_fix_screeninfo fixed = {
        .id = "Usherb", .type = FB_TYPE_PACKED_PIXELS, .visual = FB_VISUAL_TRUECOLOR
    };
    if (display_vmware()) strcpy(fixed.id, "Usherb SVGA II");
    fixed.smem_len = display_bytes();
    fixed.line_length = display_stride();
    unsigned width = display_width(), height = display_height();
    const struct fb_var_screeninfo mode = {
        .xres = width, .yres = height,
        .xres_virtual = width, .yres_virtual = height,
        .bits_per_pixel = 32, .red = {16, 8, 0}, .green = {8, 8, 0},
        .blue = {0, 8, 0}, .height = UINT32_MAX, .width = UINT32_MAX
    };
    _Static_assert(sizeof fixed == 80 &&
                   offsetof(struct fb_fix_screeninfo, line_length) == 48 &&
                   offsetof(struct fb_fix_screeninfo, mmio_start) == 56,
                   "x86-64 fb_fix_screeninfo layout");
    _Static_assert(sizeof mode == 160 &&
                   offsetof(struct fb_var_screeninfo, red) == 32 &&
                   offsetof(struct fb_var_screeninfo, transp) == 68,
                   "x86-64 fb_var_screeninfo layout");

    const void *value;
    size_t size;
    switch (request) {
    case FBIOGET_FSCREENINFO: value = &fixed; size = sizeof fixed; break;
    case FBIOGET_VSCREENINFO: value = &mode; size = sizeof mode; break;
    case FBIOPUT_VSCREENINFO: case FBIOPAN_DISPLAY:
        return fb_mode(f, request, arg, &mode);
    case FBIOGETCMAP: return fb_get_cmap(arg);
    case FBIOPUTCMAP: return user_ok(arg, sizeof(struct fb_cmap)) ? -EINVAL : -EFAULT;
    default: return -ENOTTY;
    }
    if (!user_writable(arg, size)) return -EFAULT;
    memcpy((void *)arg, value, size);
    return 0;
}

static long terminal(int fd, unsigned request, unsigned long arg)
{
    struct file *f = get(fd);
    if (!f || (f->flags & PATH_ONLY)) return -EBADF;
    /* Linux include/uapi/linux/nsfs.h, NS_GET_NSTYPE. */
    if (f->kind == NS_NODE) return request == 0xb703 ?
        (!strncmp(f->path, "mnt:[", 5) ? 0x20000 :
         !strncmp(f->path, "pid:[", 5) ? 0x20000000 :
         !strncmp(f->path, "net:[", 5) ? 0x40000000 : 0x10000000) : -ENOTTY;
    if (f->kind == RENDER_NODE) {
        /* No fbdev mode, drawing, memory mapping or raw command interface.
           Kernel execution is serialized with display_release and modesets. */
        if (request != USHERB_FB_3D && request != USHERB_FB_3D_SIZE &&
            request != USHERB_FB_3D_TEX) return -ENOTTY;
        if ((f->flags & 3) != 2) return -EBADF;
        if (!display_active()) return -ENODEV;
        if (request == USHERB_FB_3D_TEX) return svga_render_tex_ioctl(arg);
        return request == USHERB_FB_3D_SIZE ? svga_render_size_ioctl(arg) : svga_render_ioctl(arg);
    }
#ifdef NATIVE_DESKTOP
    if (process_uid() && !process_console_user() &&
        (f->kind == FB_NODE || f->kind == INPUT_NODE ||
         (f->kind == TTY_NODE && !pt_fd(f))))
        return -ENOTTY;
#endif
    if (request == 0x5421) { /* FIONBIO */
        int on;
        if (!user_ok(arg, sizeof on)) return -EFAULT;
        memcpy(&on, (const void *)arg, sizeof on);
        f->flags = (f->flags & ~NONBLOCK) | (on ? NONBLOCK : 0);
        return 0;
    }
#ifdef NATIVE_DESKTOP
    if (f->kind == INOTIFY_NODE && request == 0x541b) {
        if (!user_writable(arg, sizeof(int))) return -EFAULT;
        int available = table->notify[f->device].bytes;
        memcpy((void *)arg, &available, sizeof available);
        return 0;
    }
    if (f->kind == INET_NODE && request == 0x541b) {
        if (!user_writable(arg, sizeof(int))) return -EFAULT;
        inet_pump();
        int n = inet_available(f->inet.id);
        if (n < 0) return n;
        memcpy((void *)arg, &n, sizeof n);
        return 0;
    }
#endif
    if (f->kind == INPUT_NODE) return input_ioctl(f->device, request, arg);
    if (f->kind == FB_NODE)
        return request == USHERB_FB_DRAW ? draw_request(f, arg) : fb_ioctl(f, request, arg);
    if ((f->kind == PIPE_NODE || f->kind == SOCKET_NODE) && request == 0x541b) { /* FIONREAD */
        int available = f->kind == PIPE_NODE ? f->pipe->length : socket_bytes(f->socket);
        if (!user_writable(arg, sizeof available)) return -EFAULT;
        memcpy((void *)arg, &available, sizeof available);
        return 0;
    }
    if (f->kind != TTY_NODE) return -ENOTTY;
#ifdef NATIVE_DESKTOP
    if (pt_fd(f)) return pt_ioctl(f, request, arg);
#endif
    struct {
        unsigned input, output, control, local;
        unsigned char line, cc[19];
        unsigned ispeed, ospeed;
    } termios = {0x500, 5, 0xbf, 0x8a3b, 0,
                 {3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26}, 38400, 38400};
    _Static_assert(sizeof termios == 44, "x86-64 termios2 layout");
    enum { LEGACY_TERMIOS = 36, TTY_ECHO = 8 };
#ifdef NATIVE_DESKTOP
    if (!tty_echo_enabled()) termios.local &= ~TTY_ECHO;
#endif
    static const uint16_t winsize[] = {25, 80, 0, 0};
    int group;
    const void *value;
    size_t n;
    switch (request) {
    /* glibc >= 2.42 uses TCGETS2 in isatty(). Keep the original
       TCGETS copy size for older callers, including the static shell. */
    case 0x5401: value = &termios; n = LEGACY_TERMIOS; break;
    case 0x802c542a: value = &termios; n = sizeof termios; break;
    case 0x540e: return 0; /* TIOCSCTTY: a single foreground console */
    case 0x540f: /* TIOCGPGRP */
    case 0x5429: /* TIOCGSID */
        group = request == 0x540f ? runtime_pgid() : runtime_sid();
        value = &group; n = sizeof group; break;
    case 0x5413: value = winsize; n = sizeof winsize; break; /* TIOCGWINSZ */
    case 0x5410: return user_ok(arg, sizeof group) ? 0 : -EFAULT;
    case 0x5402: case 0x5403: case 0x5404:
#ifdef NATIVE_DESKTOP
    case 0x402c542b: case 0x402c542c: case 0x402c542d:
        n = request >= 0x402c542b ? sizeof termios : LEGACY_TERMIOS;
        if (!user_ok(arg, n)) return -EFAULT;
        memcpy(&termios, (const void *)arg, n);
        tty_set_echo(!!(termios.local & TTY_ECHO));
        return 0;
#else
        return user_ok(arg, LEGACY_TERMIOS) ? 0 : -EFAULT;
#endif
    default: return -ENOTTY;
    }
    if (!user_writable(arg, n)) return -EFAULT;
    memcpy((void *)arg, value, n);
    return 0;
}

#ifdef NATIVE_DESKTOP
#include "home_vfs.inc"
#include "game_ipc.inc"
#endif

long vfs_call(long nr, unsigned long a, unsigned long b, unsigned long c,
              unsigned long d, unsigned long e, unsigned long f)
{
#ifdef NATIVE_DESKTOP
    if (nr == 41 && a == 2) return ip_open((unsigned)b, (int)c);
    if ((nr >= 42 && nr <= 55 && nr != 53) || nr == 288 || nr == 307) {
        struct file *sock = get((int)a);
        if (sock && sock->kind == INET_NODE) return ip_call(nr, sock, b, c, d, e, f);
    }
#endif
    if ((nr >= 41 && nr <= 55) || nr == 288) return socket_call(nr, (int)a, b, c, d, e, f);
    int fd = (int)a;
    struct file *file = get(fd);
    switch (nr) {
    case 0: case 1: /* read / write */
        if (c && !(nr == 1 ? user_ok : user_writable)(b, c)) return -EFAULT;
        return transfer(fd, (char *)b, c, nr == 1);
    case 3: /* close */
        if (!file) return -EBADF;
#ifdef NATIVE_DESKTOP
        if (file->kind == INET_NODE && file->refs == 1) {
            unsigned long ms = 0;
            unsigned long key = inet_linger_key(file->inet.id, &ms);
            drop(fd);
            return key ? task_linger(key, ms) : 0;
        }
#endif
        drop(fd);
        return 0;
    case 5: /* fstat */
        if (!file) return -EBADF;
        return proc_stale(file) ? -ENOENT : attributes(file->path, b, 0);
    case 8: return seek(fd, b, c);
    case 16: return terminal(fd, b, c);
    case 17: case 18: { /* pread64 / pwrite64 */
        if (!file) return -EBADF;
        if (unseekable(file)) return -ESPIPE;
        if ((long)d < 0) return -EINVAL;
        if (c && !(nr == 18 ? user_ok : user_writable)(b, c)) return -EFAULT;
        size_t saved = file->pos;
        file->pos = d;
        long result = transfer(fd, (char *)b, c, nr == 18);
        file->pos = saved;
        return result;
    }
    case 19: case 20: return vectored(fd, b, c, nr == 20); /* readv / writev */
    case 22: return make_pipe(a, 0); /* pipe */
    case 293: return make_pipe(a, b); /* pipe2 */
    case 32: return control(fd, 0, 0); /* dup */
    case 33: return duplicate(fd, b, 0); /* dup2 */
    case 72: /* fcntl */
#ifdef NATIVE_DESKTOP
        /* The third argument is a 64-bit pointer, not a scalar flag. */
        if ((int)b >= 5 && (int)b <= 7) return record_lock(file, (int)b, c);
#endif
        return control(fd, b, c);
#ifdef NATIVE_DESKTOP
    case 161: return fdinfo_root(a);
    case 442: return m_setattr(fd, b, c, d, e);
    case 155: return m_pivot(a, b);
    case 165: return m_mount(a, b, c, d, e);
    case 166: return m_umount(a, b);
    case 29: return segment_get(a, b, c);
    case 30: case 31: return segment_op(nr, a, b, c);
    case 64: return sem_get(a, b, c);
    case 65: case 66: return sem_op(nr, a, b, c, d);
    case 220: /* glibc routes semop through semtimedop with NULL timeout. */
        return d ? -EOPNOTSUPP : sem_op(65, a, b, c, 0);
    case 86: case 265: /* link / linkat */
        return home_hardlink(nr, a, b, c, d, e);
    case 88: case 266: { /* symlink / symlinkat */
        char path[PATH];
        unsigned direct;
        TRY(user_path_view(nr == 88 ? CWD : (int)b, nr == 88 ? b : c, 0,
                           path, RES_ENTRY, &direct));
        if (m_ram(path)) return m_symlink(path, a);
        int anchored = nr == 266 && (int)b != CWD && *(const char *)c != '/';
        const char *scope = NULL;
        if (process_mntns()) {
            TRY(m_bind_access(direct, path, 0));
            const struct m_entry *entry = m_by_id(direct);
            if (!entry || !user_str(a, PATH)) return -EFAULT;
            if (*(const char *)a == '/' && !EQ(entry->src, entry->dst)) return -EACCES;
            scope = m_write_root(entry);
        }
        TRY(guest_link_create(path, a, anchored, scope));
        notify_created(path, 0);
        return 0;
    }
    case 133: case 259: { /* mknod / mknodat: desktop FIFO only */
        char path[PATH];
        unsigned direct;
        TRY(user_path_view(nr == 133 ? CWD : fd, nr == 133 ? a : b, 0, path, RES_ENTRY, &direct));
        TRY(m_bind_access(direct, path, 0));
        TRY(fifo_create(path, nr == 133 ? b : c));
        notify_created(path, 0);
        return 0;
    }
    case 90: case 91: case 268: case 452: { /* chmod family */
        char path[PATH];
        if (nr == 91) {
            if (!file || (file->flags & PATH_ONLY)) return -EBADF;
            if (file->kind == PIPE_NODE && fifo_meta(file->pipe)->ino) {
                if (process_mntns()) {
                    if (file->mnt_serial != process_mnt_serial() ||
                        !file->home_root || file->home_root != m_home_root()) return -EACCES;
                    TRY(m_bind_access(file->mnt_id, fifo_meta(file->pipe)->path, 0));
                }
                fifo_meta(file->pipe)->mode = b & 0777;
                return 0;
            }
            if (m_ram(file->path)) {
                struct m_node *n = m_find(file->path);
                struct m_entry *e = m_from_fd(file);
                if (!n || !e) return -ENOENT;
                if (e->flags & M_RO) return -EROFS;
                n->mode = b & 01777;
                return 0;
            }
            if ((file->kind == FILE_NODE || file->kind == DIR_NODE) && home_path(file->path)) {
                TRY(m_home_fd_write(file));
                return notify_change(file->path, IN_ATTRIB, home_chmod(file->path, b));
            }
            if (pt_fd(file) && file->device < 0) {
                if (!pt_holds(-file->device - 1)) return -EACCES;
                pt_get(file)->mode = b & 0777;
                return 0;
            }
            if (foreign_home_fd(file) || !may_change(file->path)) return -EACCES;
            if (file->kind != FILE_NODE && file->kind != DIR_NODE) return -EOPNOTSUPP;
            return -EROFS;
        }
        if (nr == 452 && (d & ~0x1100UL)) return -EINVAL;
        unsigned direct;
        TRY(user_path_view(nr == 90 ? CWD : fd, nr == 90 ? a : b,
                           nr == 452 ? d : 0, path, 0, &direct));
        if (m_ram(path)) {
            if (nr == 452 && (d & EMPTY_PATH)) return -EOPNOTSUPP;
            struct m_node *n = m_find(path);
            if (!n) return -ENOENT;
            if (m_last->flags & M_RO) return -EROFS;
            n->mode = (nr == 90 ? b : c) & 01777;
            return 0;
        }
        if (guest_link_find(path)) return -EOPNOTSUPP;
        unsigned device = pt_device(path);
        if (device >= 0x8800u && device < 0x8800u + PT_COUNT) {
            pts->pairs[device - 0x8800u].mode = (nr == 90 ? b : c) & 0777;
            return 0;
        }
        struct channel *q = fifo_find(path);
        if (q) TRY(m_bind_access(direct, path, 0));
        else TRY(m_home_change(direct, path, 0));
        if (q) {
            fifo_meta(q)->mode = (nr == 90 ? b : c) & 0777;
            return 0;
        }
        if (home_path(path)) return notify_change(path, IN_ATTRIB, home_chmod(path, nr == 90 ? b : c));
        size_t bytes;
        int kind = inspect(path, &bytes);
        return kind < 0 ? kind : -EROFS;
    }
    case 132: case 235: case 261: case 280: /* utime, utimes, futimesat, utimensat */
        return file_utimes(nr, a, b, c, d, 0);
    case 73: return file_lock(file, b);
    case 82: case 264: case 316: /* rename, renameat, renameat2 */
        return home_move(nr, a, b, c, d, e);
    case 137: case 138: /* statfs, fstatfs */
        return home_stats(nr == 138, a, b, 0);
    case 84: case 263: case 87: {
        char path[PATH];
        unsigned direct;
        TRY(user_path_view(nr == 263 ? fd : CWD, nr == 263 ? b : a, 0, path, RES_ENTRY, &direct));
        if (nr == 84 || (nr == 263 && c == 0x200)) {
            /* The path walker collapses dot components. Never let rmdir
               turn "." or ".." into removal of the held directory. */
            const char *name = (const char *)(nr == 263 ? b : a);
            size_t end = strlen(name);
            while (end && name[end - 1] == '/') --end;
            size_t start = end;
            while (start && name[start - 1] != '/') --start;
            if (end - start == 1 && name[start] == '.') return -EINVAL;
            if (end - start == 2 && !memcmp(name + start, "..", 2)) return -39;
        }
        if (posix_child(path)) {
            if (nr == 263 && (c & ~0x200UL)) return -EINVAL;
            if (nr == 84 || (nr == 263 && c)) return -ENOTDIR;
            if (process_mntns() && (m_last->flags & M_RO)) return -EROFS;
            return posix_unlink(path);
        }
        if (m_ram(path)) {
            if (nr == 263 && (c & ~0x200UL)) return -EINVAL;
            return m_remove(path, nr == 84 || (nr == 263 && c));
        }
        struct channel *q = fifo_find(path);
        if (q) {
            if (nr == 263 && (c & ~0x200UL)) return -EINVAL;
            if (nr == 84 || (nr == 263 && c)) return -ENOTDIR;
            TRY(m_bind_access(direct, path, 0));
            fifo_meta(q)->path[0] = 0;
            fifo_idle(q);
            notify_event(path, IN_DELETE, 0, 0);
            return 0;
        }
        if (process_mntns()) {
            if (nr == 263 && (c & ~0x200UL)) return -EINVAL;
            struct guest_link *link = guest_link_find(path);
            if (link) {
                if (nr == 84 || (nr == 263 && c)) return -ENOTDIR;
                TRY(m_bind_access(direct, path, 0));
                if (link != &disk_link || !link->ino) return -EACCES;
                /* RES_ENTRY retained the directory entry, not its target. */
                return home_remove(path, 0);
            }
            struct binding *socket = bound_name(path);
            if (socket) {
                if (nr == 84 || (nr == 263 && c)) return -ENOTDIR;
                TRY(m_bind_access(direct, path, 0));
                if (socket->uid != process_ipc_owner()) return -EACCES;
                if (home_busy(path, NULL)) return -EBUSY;
                memset(socket, 0, sizeof *socket);
                notify_event(path, IN_DELETE, 0, 0);
                return 0;
            }
            TRY(m_home_change(direct, path, 0));
            return home_remove(path, nr == 84 || (nr == 263 && c));
        }
        if (!may_change(path)) return -EACCES;
        struct guest_link *link = guest_link_find(path);
        if (link) {
            if (nr == 263 && (c & ~0x200UL)) return -EINVAL;
            if (nr == 84 || (nr == 263 && c)) return -ENOTDIR;
            if (link == &disk_link) return home_remove(path, 0);
            memset(link, 0, sizeof *link);
            notify_event(path, IN_DELETE, 0, 0);
            return 0;
        }
        struct binding *bound = bound_name(path);
        if (bound && process_uid() && bound->uid != process_ipc_owner()) return -EACCES;
        /* Keep a pinned name or bind mount from silently following a
           different listener when the original path is replaced. */
        if (bound && home_busy(path, NULL)) return -EBUSY;
        if (home_path(path) && !bound) {
            if (nr == 263 && (c & ~0x200UL)) return -EINVAL;
            return home_remove(path, nr == 84 || (nr == 263 && c));
        }
        if (nr == 84) return -EOPNOTSUPP;
        break;
    }
    case 76: { /* truncate */
        char path[PATH];
        unsigned direct;
        TRY(user_path_view(CWD, a, 0, path, 0, &direct));
        if (m_ram(path)) return (m_last->flags & M_RO) ? -EROFS : m_resize(m_find(path), b);
        TRY(m_home_change(direct, path, 0));
        return home_path(path) ? notify_change(path, IN_MODIFY, home_resize_file(path, b)) : -EOPNOTSUPP;
    }
#endif
    case 77: /* ftruncate */
#ifdef NATIVE_DESKTOP
        if (vfs_is_tmpfs(fd)) {
            if ((file->flags & PATH_ONLY) || !(file->flags & 3)) return -EBADF;
            struct m_entry *entry = m_from_fd(file);
            if (!entry || (entry->flags & M_RO)) return -EROFS;
            return m_resize(m_find(file->path), b);
        }
        if (file && file->kind == FILE_NODE && home_path(file->path)) {
            TRY(m_home_fd_write(file));
            return (file->flags & 3) ?
                notify_change(file->path, IN_MODIFY, home_resize_file(file->path, b)) : -EINVAL;
        }
        if (file && file->kind == FILE_NODE && !may_change(file->path)) return -EACCES;
#endif
        return shm_resize(file, b);
    case 157: return proc_prctl(a, b); /* per-thread name */
#ifdef NATIVE_DESKTOP
    case 221: /* fadvise64: Linux mm/fadvise.c, v6.12 */
        if (!file || (file->flags & PATH_ONLY)) return -EBADF;
        if (file->kind == PIPE_NODE) return -ESPIPE;
        if ((long)c < 0 || (unsigned)d > 5) return -EINVAL;
        /* Home uses direct I/O. Package files, tmpfs and memfd are
           already resident. A hint must never alter data or position. */
        return 0;
#endif
    case 285: /* fallocate */
#ifdef NATIVE_DESKTOP
        if (vfs_is_tmpfs(fd)) {
            if ((file->flags & PATH_ONLY) || !(file->flags & 3)) return -EBADF;
            if (b) return -EOPNOTSUPP;
            if ((long)c < 0 || (long)d <= 0) return -EINVAL;
            struct m_entry *entry = m_from_fd(file);
            if (!entry || (entry->flags & M_RO)) return -EROFS;
            struct m_node *n = m_find(file->path);
            if (!n) return -ENOENT;
            /* Both operands fit in a positive signed long. Never shrink. */
            return c + d > n->size ? m_resize(n, c + d) : 0;
        }
        if (file && file->kind == FILE_NODE && home_path(file->path))
            return file_allocate(file, b, c, d);
#endif
        return shm_allocate(file, b, c, d);
    case 213: return (int)a > 0 ? epoll_open(0) : -EINVAL;
    case 233: return epoll_control(fd, b, c, d);
#ifdef NATIVE_DESKTOP
    case 253: return notify_open(0); /* inotify_init */
    case 254: return notify_add(fd, b, c);
    case 255: return notify_rm(fd, (int)b);
    case 294: return notify_open(a); /* inotify_init1 */
    case 282: return signal_fd(fd, b, c, 0);
    case 289: return signal_fd(fd, b, c, (unsigned)d);
#endif
    case 284: return event_open(a, 0);
    case 290: return event_open(a, b);
    case 291: return epoll_open(a);
    case 319: return memfd_create(a, b);
    case 74: case 75:
        if (!file || (file->flags & PATH_ONLY)) return -EBADF;
#ifdef NATIVE_DESKTOP
        if (home_mapped && file->kind == FILE_NODE && home_path(file->path))
            return vfs_home_flush(home_mapping(home_ino(file->path)));
#endif
        return 0; /* ordinary block writes are synchronous */
    case 79: { /* getcwd */
        if (current.detached_cwd || current.cwd_tag != proc_tag(current.cwd)) return -ENOENT;
        size_t n = strlen(current.cwd) + 1;
        if (n > b) return -ERANGE;
        if (!user_writable(a, n)) return -EFAULT;
        memcpy((void *)a, current.cwd, n);
        return n;
    }
    case 81: /* fchdir */
        if (!file) return -EBADF;
        if (file->kind != DIR_NODE) return -ENOTDIR;
        if (proc_stale(file)) return -ENOENT;
#ifdef NATIVE_DESKTOP
        if (removed_dir(file)) return -ENOENT;
        if (foreign_home_fd(file)) return -EACCES;
        if (current.empty_root) {
            if (!root_handle(file)) return -EACCES;
            empty_cwd();
            return 0;
        }
        if (process_mntns()) return m_chdir_fd(file);
#endif
        strcpy(current.cwd, file->path);
        current.cwd_tag = file->proc_tag;
        return 0;
    case 217: return entries(fd, b, c); /* getdents64 */
    case 292: /* dup3 */
        if (fd == (int)b || (c & ~CLOEXEC)) return -EINVAL;
        return duplicate(fd, b, c & CLOEXEC);
    case 2: case 4: case 6: case 21: case 80: case 83: case 85: case 89:
#ifndef NATIVE_DESKTOP
    case 87:
#endif
        break;
    case 257: case 258: case 262: case 267: case 269: case 332: case 439:
#ifndef NATIVE_DESKTOP
    case 263:
#endif
        break;
    default: return -ENOSYS;
    }

    /* Normalize the *at and traditional argument forms into one path. */
    char path[PATH];
    int at = CWD;
    if (nr >= 257) {
        at = fd;
        a = b; b = c; c = d;
    }
    if ((nr == 89 || nr == 267) && (int)c <= 0) return -EINVAL;
    unsigned flags = nr == 332 ? b : (nr == 262 || nr == 439 ? c : 0);
#ifdef NATIVE_DESKTOP
    if (current.empty_root && nr == 262 && file && file->kind == DIR_NODE &&
        fd_dir(file->path) && !proc_stale(file) && !flags) {
        if (!user_str(a, PATH)) return -EFAULT;
        int target = proc_fdinfo_number((const char *)a);
        if (target < 0 || proc_stale(get(target))) return -ENOENT;
        return attributes(get(target)->path, b, 0);
    }
    /* readlinkat(fd, "", ...) addresses an O_PATH symlink itself.
       Leave other descriptors on the normal empty-name ENOENT path. */
    if (nr == 267 && a && file && file->kind == LINK_NODE && (file->flags & PATH_ONLY)) {
        if (file->mnt_serial != process_mnt_serial() && m_ram(file->path)) return -ENOENT;
        flags = EMPTY_PATH;
    }
#endif
    int how = 0;
    if (nr == 83 || nr == 258) how = RES_MKDIR | RES_ENTRY;
    if (nr == 6 || nr == 89 || nr == 267) how = RES_NOFOLLOW;
    if (nr == 2 || nr == 257) {
#ifdef NATIVE_DESKTOP
        /* Linux v6.12 fs/open.c:build_open_how (GPL-2.0). For O_PATH
         * ignore access and creation flags before any lookup, including
         * for socket paths, ordinary files and read-only mounts. */
        if (b & PATH_ONLY)
            b &= PATH_ONLY | DIRECTORY | NOFOLLOW | CLOEXEC;
#endif
        if ((b & (CREATE | EXCL)) == (CREATE | EXCL)) how = RES_ENTRY;
        else if (b & NOFOLLOW) how = RES_NOFOLLOW;
    }
    unsigned direct;
    TRY(user_path_view(at, a, flags, path, how, &direct));
    if (nr == 332) return stat_extended(path, b, c, e);
    const char *target = link_target(path);
    switch (nr) {
    case 2: case 257: return open_file(path, b, c, direct); /* open / openat */
    case 85: return open_file(path, CREATE | TRUNC | 1, b, direct); /* creat */
    case 4: case 6: case 262: /* stat / lstat / newfstatat */
        return attributes(path, b, nr == 6 || (nr == 262 && (c & 0x100)));
    case 21: case 269: case 439: { /* access / faccessat / faccessat2 */
        size_t size;
        const char *p = target ? target : path;
        int kind = inspect(p, &size);
        if (kind < 0) return kind;
#ifdef NATIVE_DESKTOP
        /* Socket writes refer to a connection, not a change to the
           read-only mount. Check the same path owner as connect(). */
        if (kind == SOCKET_NODE && (b & 2) && !(b & ~6UL))
            return socket_path_allowed(p) ? 0 : -EACCES;
        if ((b & 2) && sysfs_tree(p)) return -EROFS;
        if ((b & 1) && kind != DIR_NODE && process_mntns() && !(flags & EMPTY_PATH) &&
            (m_last->flags & M_NOEXEC)) return -EACCES;
        struct channel *fifo = fifo_find(p);
        if ((b & 2) && process_mntns() && home_path(p)) {
            if (fifo) TRY(m_bind_access(direct, p, 0));
            else TRY(m_home_change(direct, p, kind == DIR_NODE));
        }
        if (fifo && b && (process_uid() != DESKTOP_UID ||
                          (b & ~(fifo_meta(fifo)->mode >> 6)))) return -EACCES;
        if (process_uid() && !process_console_user() &&
            (kind == FB_NODE || kind == INPUT_NODE ||
             (kind == TTY_NODE && !pt_access(p)))) return -EACCES;
        if (process_mntns() && *p && !(flags & EMPTY_PATH) &&
            (b & 2) && (m_last->flags & M_RO)) return -EROFS;
        if (process_uid() && (b & 2) && !m_ram(p) && !EQ(p, PSHM) && !desktop_tree(p) && kind != NULL_NODE &&
            kind != PIPE_NODE && kind != SHM_NODE && kind != RENDER_NODE &&
            !(kind == TTY_NODE && pt_access(p)) &&
            !(process_console_user() && (kind == TTY_NODE || kind == FB_NODE)) &&
            !proc_can_write(p)) return -EACCES;
#endif
        if ((b & 1) && kind != DIR_NODE && kind != COMMAND &&
            !(kind == PACKAGE_NODE && pkg_exec(p))) {
#ifdef NATIVE_DESKTOP
            const unsigned char *image;
            unsigned long bytes;
            if (kind != FILE_NODE || vfs_snapshot32(p, &image, &bytes) < 0) return -EACCES;
#else
            return -EACCES;
#endif
        }
        if ((b & 2) && (kind == COMMAND || kind == INPUT_NODE || kind == URANDOM_NODE))
            return -EACCES;
        if ((b & 2) && (EQ(p, INPUT_DIR) || (proc_tree(p) && !proc_can_write(p)))) return -EROFS;
        if ((b & 2) && (kind == PACKAGE_NODE ||
            (kind == DIR_NODE && virtual_dir(p) && fs_is_dir(p)))) return -EROFS;
        return 0;
    }
    case 80: /* chdir */
        TRY(is_directory(path));
#ifdef NATIVE_DESKTOP
        if (current.empty_root) { empty_cwd(); return 0; }
        if (process_mntns()) {
            m_set_cwd(m_logical, path);
            current.home_cwd = direct;
            current.home_root = direct && home_path(path) && !m_home_change(direct, path, 1) ?
                                m_home_root() : 0;
            return 0;
        }
#endif
        proc_canonical(current.cwd, target ? target : path);
        current.cwd_tag = proc_tag(current.cwd);
        return 0;
    case 83: case 258: { /* mkdir / mkdirat */
#ifdef NATIVE_DESKTOP
        if (m_ram(path)) return (m_last->flags & M_RO) ? -EROFS : m_create(path, 1, b & ~runtime_umask());
        /* srt-bwrap walks existing bind targets with mkdirat before
           pivot_root. Report visible directories without requiring write
           authority. All actual creation still passes m_home_change. */
        if (process_mntns() && home_path(path) && !is_directory(path)) return -EEXIST;
        TRY(m_home_change(direct, path, 0));
#else
        if (!may_change(path)) return -EACCES;
#endif
        size_t unused;
        if (proc_tree(path)) return (target || inspect(path, &unused) >= 0) ? -EEXIST : -EROFS;
        if (bound_name(path)) return -EEXIST;
        if (input_child(path)) return input_device(path) >= 0 ? -EEXIST : -EROFS;
#ifdef NATIVE_DESKTOP
        if (fifo_find(path) || guest_link_find(path)) return -EEXIST;
        if (pt_child(path)) return pt_device(path) ? -EEXIST : -EROFS;
#endif
        if (target || tty_device(path) || framebuffer(path) || render_device(path) || urandom(path) || command(path) ||
            virtual_dir(path) || package_file(path, &unused)) return -EEXIST;
#ifdef NATIVE_DESKTOP
        if (home_path(path)) {
            TRY(home_create(path, 1, b & ~runtime_umask()));
            notify_created(path, 1);
            return 0;
        }
#endif
        return status(fs_mkdir(path));
    }
    case 87: case 263: { /* unlink / unlinkat */
        if (nr == 263 && b) return -EOPNOTSUPP;
        if (proc_tree(path)) return -EROFS;
        struct binding *binding = bound_name(path);
        if (binding) {
            memset(binding, 0, sizeof *binding);
#ifdef NATIVE_DESKTOP
            notify_event(path, IN_DELETE, 0, 0);
#endif
            return 0;
        }
        if (input_child(path)) return input_device(path) >= 0 ? -EACCES : -ENOENT;
#ifdef NATIVE_DESKTOP
        if (pt_child(path)) return pt_device(path) ? -EACCES : -ENOENT;
#endif
        if (target || tty_device(path) || framebuffer(path) || render_device(path) || urandom(path) || command(path))
            return -EACCES;
        size_t unused;
        if (package_file(path, &unused)) return -EROFS;
        if (virtual_dir(path)) return -EISDIR;
        /* Descriptors are backed by paths. Until unlink can retain a detached
           inode, do not let an old descriptor overwrite a replacement file. */
        for (unsigned i = 0; i < NOPEN; ++i)
            if (files[i].refs && files[i].kind == FILE_NODE && EQ(files[i].path, path))
                return -EBUSY;
        return status(fs_remove(path));
    }
    case 89: case 267: { /* readlink / readlinkat, with no terminating NUL */
#ifdef NATIVE_DESKTOP
        char logical[PATH];
        struct proc_view pv;
        if (process_mntns() && proc_lookup(path, &pv) &&
            (EQ(pv.leaf, "/exe") || EQ(pv.leaf, "/cwd"))) {
            char backing[PATH];
            TRY(m_self_path(&pv, logical, backing));
            target = logical;
        } else if (process_mntns() && fd_target(path) &&
            (m_ram(fd_target(path)->path) || *fd_target(path)->path == '/')) {
            TRY(m_fd_name(fd_target(path), logical));
            target = logical;
        }
        const struct guest_link *link = guest_link_find(path);
        if (link) target = link->target;
        struct m_node *node = m_find(path);
        if (node && node->symlink) target = (const char *)node->data;
#endif
        char self[32];
        if (!target) target = proc_self_link(path, self);
        if (!target) {
            size_t unused;
            TRY(inspect(path, &unused));
            return -EINVAL;
        }
        if (!c) return -EINVAL;
        size_t n = strlen(target);
        if (n > c) n = c;
        if (!user_writable(b, n)) return -EFAULT;
        memcpy((void *)b, target, n);
        return n;
    }
    default: return -ENOSYS;
    }
}
