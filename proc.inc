/* SPDX-License-Identifier: GPL-2.0-only */
/* Process and thread views. The scheduler owns PID allocation and process
 * state, including zombies awaiting waitpid. Never retain a path pointer
 * supplied by process_query across a syscall boundary. */
extern int process_query(unsigned slot, int *ppid, char *state, const char **path);
extern int process_thread(unsigned slot, int *tgid, char *state);
extern int process_tid(void);

/* Linux TASK_COMM_LEN includes the terminating NUL. Empty names are
 * valid, so distinguish an explicit name from the default basename. */
struct task_name { int set; char text[16]; };
static struct task_name thread_names[VFS_SLOTS];

struct proc_view {
    unsigned slot, leader;
    int pid, tid, ppid, task;
    char state;
    const char *path, *leaf;
};

static int proc_tree(const char *p)
{
    return EQ(p, "/proc") || !strncmp(p, "/proc/", 6);
}

static int proc_number_in(const char **cursor)
{
    const char *p = *cursor;
    if (*p < '1' || *p > '9') return 0;
    unsigned n = 0;
    while (*p >= '0' && *p <= '9') {
        unsigned digit = *p++ - '0';
        if (n > (0x7fffffffu - digit) / 10) return 0;
        n = n * 10 + digit;
    }
    *cursor = p;
    return (int)n;
}

static int proc_lookup(const char *p, struct proc_view *v)
{
    if (strncmp(p, "/proc/", 6)) return 0;
    p += 6;
    int pid, tid = 0;
    if (!strncmp(p, "self", 4)) {
        pid = process_local_pid(process_id());
        p += 4;
    } else if (!strncmp(p, "thread-self", 11)) {
        pid = process_local_pid(process_id());
        tid = process_local_pid(process_tid());
        p += 11;
    } else pid = proc_number_in(&p);
    if (!pid || (*p && *p != '/')) return 0;
    if (!tid && !strncmp(p, "/task/", 6)) {
        p += 6;
        tid = proc_number_in(&p);
        if (!tid || (*p && *p != '/')) return 0;
    }
    v->leaf = p;
    v->task = !!tid;
    v->tid = tid ? tid : pid;
    for (v->slot = 0; v->slot < VFS_SLOTS; ++v->slot) {
        v->pid = process_query(v->slot, &v->ppid, &v->state, &v->path);
        if (v->pid == pid) break;
    }
    if (v->slot == VFS_SLOTS) return 0;
    if (process_uid() && !process_peer(v->slot)) return 0;
    v->leader = v->slot;
#ifdef NATIVE_DESKTOP
    /* Linux v6.12 fs/proc/{base,namespaces}.c uses PTRACE_MODE_READ_FSCREDS
       for these links. Re-evaluate on every lookup, including via dirfds.
       Namespace capabilities never grant access to another process. */
    if (process_uid() && v->pid != process_local_pid(process_id()) && !runtime_dumpable(v->leader) &&
        (EQ(v->leaf, "/cwd") || EQ(v->leaf, "/exe") || EQ(v->leaf, "/maps") ||
         EQ(v->leaf, "/ns") || !strncmp(v->leaf, "/ns/", 4))) return 0;
#endif
    if (!tid) return 1;
    for (v->slot = 0; v->slot < VFS_SLOTS; ++v->slot) {
        int owner;
        if (process_thread(v->slot, &owner, &v->state) == tid && owner == pid) return 1;
    }
    return 0;
}

#ifdef NATIVE_DESKTOP
static int proc_stale(const struct file *);
#include "proc_tcp.inc"
#endif

static int proc_threads(int pid)
{
    int count = 0;
    for (unsigned slot = 0; slot < VFS_SLOTS; ++slot) {
        int owner;
        char state;
        if (process_thread(slot, &owner, &state) && owner == pid) ++count;
    }
    return count ? count : 1; /* retain the final zombie record */
}

static int proc_is_dir(const struct proc_view *v)
{
#ifdef NATIVE_DESKTOP
    if (EQ(v->leaf, "/ns")) return v->state != 'Z';
    if (!v->task && v->leader == active_slot && EQ(v->leaf, "/net")) return 1;
    if (peer_socket_dir(v)) return 1;
    if (!v->task && EQ(v->leaf, "/fdinfo"))
        return v->state != 'Z' && v->pid == process_local_pid(process_id());
#endif
    return !*v->leaf || (!v->task && EQ(v->leaf, "/task"));
}

#ifdef NATIVE_DESKTOP
/* Linux kernel/sysctl.c and include/linux/highuid.h. The overflow
 * identifiers are independent of the uid/gid of the calling task. */
static int proc_kernel_dir(const char *p)
{
    return EQ(p, "/proc/sys") || EQ(p, "/proc/sys/kernel") || EQ(p, "/proc/net");
}

static int proc_overflow_id(const char *p)
{
    return EQ(p, "/proc/sys/kernel/overflowuid") || EQ(p, "/proc/sys/kernel/overflowgid");
}
#endif

static int proc_dir(const char *p)
{
#ifdef NATIVE_DESKTOP
    if (proc_kernel_dir(p)) return 1;
#endif
    struct proc_view v;
    return proc_lookup(p, &v) && proc_is_dir(&v);
}

#ifdef NATIVE_DESKTOP
static enum userns_field proc_ns_field(const char *leaf)
{
    if (EQ(leaf, "/uid_map")) return NS_UID_MAP;
    if (EQ(leaf, "/gid_map")) return NS_GID_MAP;
    if (EQ(leaf, "/setgroups")) return NS_SETGROUPS;
    return 0;
}

static int proc_own_process(const struct proc_view *v)
{
    return v->pid == process_local_pid(process_id()) && v->state != 'Z';
}

static int proc_fdinfo_number(const char *digits)
{
    if (!*digits || (digits[0] == '0' && digits[1])) return -1;
    unsigned n = 0;
    for (; *digits; ++digits) {
        if (*digits < '0' || *digits > '9') return -1;
        n = n * 10 + *digits - '0';
        if (n >= NFD) return -1;
    }
    return get(n) ? (int)n : -1;
}

static int proc_own_maps(const struct proc_view *v)
{
    return !v->task && proc_own_process(v);
}

/* Linux v6.12 fs/proc/base.c:proc_root_link. The current thread group
   has the guest root and the caller's existing filesystem restrictions.
   Never substitute another task's view, even for the same kernel UID. */
static int proc_root_link(const struct proc_view *v)
{
    return EQ(v->leaf, "/root") && proc_own_process(v);
}
#endif

static int proc_kind(const char *p)
{
#ifdef NATIVE_DESKTOP
    if (proc_kernel_dir(p)) return DIR_NODE;
    if (EQ(p, "/proc/mounts") || tcp_net_file(p)) return PROC_NODE;
    if (EQ(p, "/proc/cpuinfo") || EQ(p, "/proc/meminfo") || proc_overflow_id(p))
        return PROC_NODE;
#endif
    struct proc_view v;
    if (!proc_lookup(p, &v)) return -ENOENT;
    if (proc_is_dir(&v)) return DIR_NODE;
#ifdef NATIVE_DESKTOP
    if (proc_root_link(&v) || peer_socket_link(&v)) return LINK_NODE;
    if (!v.task && proc_own_process(&v) && !strncmp(v.leaf, "/fdinfo/", 8))
        return proc_fdinfo_number(v.leaf + 8) >= 0 ? PROC_NODE : -ENOENT;
    if (proc_own_process(&v) && (EQ(v.leaf, "/mounts") || EQ(v.leaf, "/mountinfo")))
        return PROC_NODE;
    if ((EQ(v.leaf, "/ns/user") || EQ(v.leaf, "/ns/mnt") ||
         EQ(v.leaf, "/ns/pid") || EQ(v.leaf, "/ns/net")) && v.state != 'Z') return NS_NODE;
    if (proc_ns_field(v.leaf) || (EQ(v.leaf, "/maps") && proc_own_maps(&v)))
        return PROC_NODE;
#endif
    if (EQ(v.leaf, "/stat") || EQ(v.leaf, "/status") || EQ(v.leaf, "/comm"))
        return PROC_NODE;
    if (EQ(v.leaf, "/exe")) return LINK_NODE;
    return -ENOENT;
}

/* Every use of a process slot has a distinct generation. An fd to an
 * earlier process must not start following a recycled PID. */
static uint64_t proc_tag(const char *p)
{
    struct proc_view v;
    if (strncmp(p, "/proc/", 6) || p[6] == 's') return 0;
    return proc_lookup(p, &v) ? generation[v.slot] : 0;
}

/* A thread group has one working directory. Never use a thread's own
 * (possibly recycled) slot, and don't expose a previous occupant's cwd. */
static const char *proc_cwd(const struct proc_view *v)
{
    const struct context *ctx = &contexts[v->leader];
    if (v->state == 'Z' || !ctx->cwd[0] || ctx->cwd_tag != proc_tag(ctx->cwd))
        return NULL;
    return ctx->cwd;
}

static int proc_stale(const struct file *f)
{
    return f->proc_tag && f->proc_tag != proc_tag(f->path);
}

static char *proc_number(char *out, unsigned n)
{
    char digits[10];
    unsigned used = 0;
    do { digits[used++] = '0' + n % 10; n /= 10; } while (n);
    while (used) *out++ = digits[--used];
    *out = 0;
    return out;
}

#ifdef NATIVE_DESKTOP
/* nsfs identity, following Linux v6.12 include/linux/proc_ns.h and
   fs/nsfs.c. The handle exposes an immutable, never-reused inode.
   There is no setns implementation or way to change identity with it. */
static unsigned proc_ns_inode(const char *path)
{
    struct proc_view v;
    if (!proc_lookup(path, &v) || v.state == 'Z') return 0;
    if (EQ(v.leaf, "/ns/net")) {
        unsigned serial = process_net_serial_at(v.slot);
        return serial ? serial : 0xeffffffaU;
    }
    if (EQ(v.leaf, "/ns/pid")) {
        unsigned serial = process_pid_serial(v.slot);
        return serial ? serial : 0xeffffffbU;
    }
    if (EQ(v.leaf, "/ns/mnt")) {
        unsigned serial = process_mnt_serial_at(v.slot);
        return serial ? serial : 0xeffffffcU;
    }
    if (!EQ(v.leaf, "/ns/user")) return 0;
    unsigned ino = process_userns(v.slot);
    return ino ? ino : 0xeffffffdU;
}

static void proc_ns_name(char *out, unsigned ino, const char *path)
{
    struct proc_view v;
    if (proc_lookup(path, &v) && (EQ(v.leaf, "/ns/mnt") ||
                                    EQ(v.leaf, "/ns/pid") || EQ(v.leaf, "/ns/net"))) {
        strcpy(out, EQ(v.leaf, "/ns/pid") ? "pid:[" : EQ(v.leaf, "/ns/net") ? "net:[" : "mnt:[");
        strcpy(proc_number(out + 5, ino), "]");
        return;
    }
    strcpy(out, "user:[");
    strcpy(proc_number(out + 6, ino), "]");
}
#endif

/* /proc/thread-self points to TGID/task/TID, unlike /proc/self which
 * always identifies the thread group. Caller provides at least 27 bytes. */
static const char *proc_self_link(const char *path, char *out)
{
    if (EQ(path, "/proc/self")) {
        proc_number(out, process_local_pid(process_id()));
    } else if (EQ(path, "/proc/thread-self")) {
        char *end = proc_number(out, process_local_pid(process_id()));
        strcpy(end, "/task/");
        proc_number(end + 6, process_local_pid(process_tid()));
    } else {
#ifdef NATIVE_DESKTOP
        if (EQ(path, "/proc/mounts")) return "self/mounts";
        if (EQ(path, "/proc/net")) return "self/net";
        unsigned ino = proc_ns_inode(path);
        if (!ino) return NULL;
        proc_ns_name(out, ino, path);
#else
        return NULL;
#endif
    }
    return out;
}

static void proc_canonical(char *out, const char *path)
{
    /* Resolve magic links at open time. A descriptor can be passed
     * between threads or inherited by a child with a different PID. */
    if (!strncmp(path, "/proc/thread-self", 17) && (!path[17] || path[17] == '/')) {
        strcpy(out, "/proc/");
        char *end = proc_number(out + 6, process_local_pid(process_id()));
        strcpy(end, "/task/");
        end = proc_number(end + 6, process_local_pid(process_tid()));
        strcpy(end, path + 17);
    } else if (!strncmp(path, "/proc/self/", 11) && !EQ(path, "/proc/self/fd")) {
        strcpy(out, "/proc/");
        char *end = proc_number(out + 6, process_local_pid(process_id()));
        strcpy(end, path + 10);
    } else if (out != path) strcpy(out, path);
}

static void proc_open_name(struct file *f, const char *path)
{
    proc_canonical(f->path, path);
    f->proc_tag = proc_tag(f->path);
#ifdef NATIVE_DESKTOP
    struct proc_view v;
    f->userns_serial = f->proc_tag && proc_lookup(f->path, &v) && proc_ns_field(v.leaf)
                       ? process_userns(v.slot) : 0;
#endif
}

/* Directory cookies are tied to slots. A disappearing task must not
 * shift another PID behind the cursor of a short getdents64 read. */
static unsigned proc_cookie;
static void proc_list(int tgid, void (*emit)(const char *, int))
{
    unsigned first = 2; /* after "." and ".." */
    if (!tgid) {
        emit("self", 1);
        emit("thread-self", 1);
        first += 2;
#ifdef NATIVE_DESKTOP
        emit("cpuinfo", 0);
        emit("meminfo", 0);
        emit("sys", 1);
        emit("mounts", 0);
        emit("net", 1);
        first += 5;
#endif
    }
    for (unsigned slot = 0; slot < VFS_SLOTS; ++slot) {
        int id, owner;
        char state;
        if (tgid) {
            id = process_thread(slot, &owner, &state);
            if (!id || owner != tgid) continue;
        } else {
            const char *path;
            id = process_query(slot, &owner, &state, &path);
            if (!id) continue;
        }
        if (process_uid() && !process_peer(slot)) continue;
        char name[11];
        proc_number(name, id);
        proc_cookie = first + slot;
        emit(name, 1);
    }
    proc_cookie = 0;
}

static int proc_dir_entries(const char *p, void (*emit)(const char *, int))
{
    struct proc_view v;
    if (EQ(p, "/proc")) { proc_list(0, emit); return 1; }
#ifdef NATIVE_DESKTOP
    if (EQ(p, "/proc/net")) { emit("tcp", 0); return 1; }
    if (EQ(p, "/proc/sys")) { emit("kernel", 1); return 1; }
    if (EQ(p, "/proc/sys/kernel")) {
        emit("overflowuid", 0);
        emit("overflowgid", 0);
        return 1;
    }
#endif
    if (!proc_lookup(p, &v) || !proc_is_dir(&v)) return 0;
#ifdef NATIVE_DESKTOP
    if (EQ(v.leaf, "/net")) { emit("tcp", 0); return 1; }
    if (EQ(v.leaf, "/fd")) {
        /* Only the metadata-only peer case reaches proc_is_dir(). */
        for (unsigned fd = 0; fd < NFD; ++fd) if (tcp_descriptor(v.leader, fd)) {
            char num[11];
            proc_number(num, fd);
            proc_cookie = 2 + fd;
            emit(num, 0);
        }
        proc_cookie = 0;
        return 1;
    }
    if (EQ(v.leaf, "/fdinfo")) {
        if (current.empty_root && current.empty_root != generation[active_slot]) return 1;
        for (int i = 0; i < NFD; ++i) if (get(i)) {
            char num[11];
            proc_number(num, i);
            proc_cookie = 2 + i;
            emit(num, 0);
        }
        proc_cookie = 0;
        return 1;
    }
    if (EQ(v.leaf, "/ns")) {
        emit("user", 0);
        emit("mnt", 0);
        emit("pid", 0);
        emit("net", 0);
        return 1;
    }
#endif
    if (*v.leaf) proc_list(v.pid, emit);
    else {
        if (proc_cwd(&v)) emit("cwd", 0);
#ifdef NATIVE_DESKTOP
        if (!v.task && proc_own_process(&v)) {
            emit("fd", 1);
            emit("fdinfo", 1);
            emit("net", 1);
        } else if (peer_socket_view(&v)) {
            struct proc_view dir = v;
            dir.leaf = "/fd";
            if (peer_socket_dir(&dir)) emit("fd", 1);
        }
#else
        if (EQ(p, "/proc/self")) emit("fd", 1);
#endif
        if (!v.task) emit("task", 1);
        emit("exe", 0); emit("comm", 0); emit("stat", 0); emit("status", 0);
#ifdef NATIVE_DESKTOP
        if (proc_own_process(&v)) {
            emit("root", 0);
            emit("mounts", 0);
            emit("mountinfo", 0);
        }
        if (v.state != 'Z') emit("ns", 1);
        if (proc_own_maps(&v)) emit("maps", 0);
        emit("uid_map", 0); emit("gid_map", 0); emit("setgroups", 0);
#endif
    }
    return 1;
}

static char *proc_text(char *dst, const char *s)
{
    while (*s) *dst++ = *s++;
    return dst;
}

static const char *state_name(char state)
{
    switch (state) {
    case 'R': return "running";
    case 'S': return "sleeping";
    case 'T': return "stopped";
    case 'Z': return "zombie";
    default: return "unknown";
    }
}

static void proc_comm(const struct proc_view *v, char *comm)
{
    memset(comm, 0, 16);
    if (thread_names[v->slot].set) {
        memcpy(comm, thread_names[v->slot].text, 16);
        return;
    }
    const char *name = v->path ? v->path : "";
    for (const char *p = name; *p; ++p) if (*p == '/') name = p + 1;
    for (unsigned i = 0; i < 15 && name[i]; ++i) comm[i] = name[i];
}

/* CLONE_THREAD and fork inherit the calling thread's name, not necessarily
 * the leader's. The scheduler calls this before switching to the new task. */
static void proc_inherit(unsigned slot)
{
    struct proc_view v;
    thread_names[slot] = (struct task_name){0};
    if (proc_lookup("/proc/thread-self", &v)) thread_names[slot] = thread_names[v.slot];
}

static int proc_set_name(unsigned slot, unsigned long src, size_t count)
{
    struct task_name name = { .set = 1 };
    for (size_t i = 0; i < count && i < sizeof name.text - 1; ++i) {
        if (!user_ok(src + i, 1)) return -EFAULT;
        name.text[i] = *(const char *)(src + i);
        if (!name.text[i]) break;
    }
    thread_names[slot] = name;
    return 0;
}

static int proc_prctl(int operation, unsigned long addr)
{
    if (operation != 15 && operation != 16) return -ENOSYS;
    struct proc_view v;
    if (!proc_lookup("/proc/thread-self", &v)) return -ENOENT;
    if (operation == 15) return proc_set_name(v.slot, addr, 15); /* PR_SET_NAME */
    if (!user_writable(addr, 16)) return -EFAULT;
    proc_comm(&v, (char *)addr); /* PR_GET_NAME */
    return 0;
}

static int proc_can_write(const char *p)
{
    struct proc_view v;
    if (!proc_lookup(p, &v)) return 0;
#ifdef NATIVE_DESKTOP
    if (proc_ns_field(v.leaf)) return userns_can_write(v.slot);
#endif
    return v.pid == process_local_pid(process_id()) && EQ(v.leaf, "/comm");
}

#ifdef NATIVE_DESKTOP
#include "cpuinfo.inc"

/* Linux v6.12 fs/proc/base.c and kernel/user_namespace.c. This kernel has
   one unprivileged parent identity, hence one mapping extent at most.
   Validate the complete write before publishing any field. */
static int proc_map_number(const char **cursor, const char *end, unsigned *out)
{
    const char *p = *cursor;
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    const char *digits = p;
    unsigned n = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        unsigned digit = *p++ - '0';
        if (n > (UINT32_MAX - digit) / 10) return -EINVAL;
        n = n * 10 + digit;
    }
    if (p == digits) return -EINVAL;
    *cursor = p;
    *out = n;
    return 0;
}

static char *proc_map_column(char *out, unsigned id)
{
    char digits[11];
    char *end = proc_number(digits, id);
    for (unsigned i = end - digits; i < 10; ++i) *out++ = ' ';
    return proc_text(out, digits);
}

static long proc_map_io(struct file *f, unsigned slot, enum userns_field field,
                        char *buf, size_t count, int writing)
{
    unsigned long serial = process_userns(slot);
    if (f->userns_serial != serial) return -ENOENT;
    if (writing) {
        if (!userns_can_write(slot)) return -EPERM;
        if (f->pos || !count || count >= (field == NS_SETGROUPS ? 8u : 4096u))
            return -EINVAL;
        const char *p = buf, *end = buf + count;
        unsigned inside, parent = 0, extent = 0;
        if (end[-1] == '\n') --end;
        if (field == NS_SETGROUPS) {
            if (end - p >= 4 && !memcmp(p, "deny", 4)) { inside = 1; p += 4; }
            else if (end - p >= 5 && !memcmp(p, "allow", 5)) { inside = 0; p += 5; }
            else return -EINVAL;
        } else {
            TRY(proc_map_number(&p, end, &inside));
            TRY(proc_map_number(&p, end, &parent));
            TRY(proc_map_number(&p, end, &extent));
        }
        while (p < end && (*p == ' ' || *p == '\t')) ++p;
        if (p != end) return -EINVAL;
        TRY(userns_write_field(slot, field, inside, parent, extent));
        f->pos = count;
        return count;
    }
    char text[36], *p = text;
    unsigned value = userns_read_field(slot, field);
    if (field == NS_SETGROUPS) p = proc_text(p, value ? "deny\n" : "allow\n");
    else if (!serial || value != UINT32_MAX) {
        p = proc_map_column(p, serial ? value : 0);
        *p++ = ' ';
        p = proc_map_column(p, serial ? userns_read_parent(slot, field) : 0);
        *p++ = ' ';
        p = proc_map_column(p, serial ? 1 : UINT32_MAX);
        *p++ = '\n';
    }
    size_t n = p - text;
    if (f->pos >= n) return 0;
    if (count > n - f->pos) count = n - f->pos;
    memcpy(buf, text + f->pos, count);
    f->pos += count;
    return count;
}


/* Linux v6.12 fs/proc/meminfo.c, GPL-2.0. Adapt show_val_kb and the
   corresponding meminfo_proc_show fields to this kernel's byte counters.
   Fixed-width fields keep the read cursor stable if free RAM changes. */
static char *proc_value_kb(char *p, const char *name, unsigned long bytes)
{
    p = proc_text(p, name);
    unsigned long kb = bytes >> 10;
    char *end = p + 8;
    memset(p, ' ', 8);
    do {
        *--end = '0' + kb % 10;
        kb /= 10;
    } while (kb && end > p);
    return proc_text(p + 8, " kB\n");
}

static long proc_meminfo(struct file *f, char *buf, size_t count)
{
    /* The physical map ends at 20 GiB, so every KiB value fits 8 digits. */
    unsigned long total, free_bytes;
    runtime_memory(&total, &free_bytes);
    char text[8 * 28], *p = text;
    p = proc_value_kb(p, "MemTotal:       ", total);
    p = proc_value_kb(p, "MemFree:        ", free_bytes);
    p = proc_value_kb(p, "MemAvailable:   ", free_bytes); /* no reclaimable cache */
    p = proc_value_kb(p, "Buffers:        ", 0);
    p = proc_value_kb(p, "Cached:         ", 0);
    p = proc_value_kb(p, "SwapTotal:      ", 0);
    p = proc_value_kb(p, "SwapFree:       ", 0);
    p = proc_value_kb(p, "Shmem:          ", vfs_shm_used_bytes());
    size_t n = p - text;
    if (f->pos >= n) return 0;
    n -= f->pos;
    if (n > count) n = count;
    memcpy(buf, text + f->pos, n);
    f->pos += n;
    return n;
}

/* For its initial thread glibc's pthread_getattr_np searches /proc/self/maps
 * for the range containing __libc_stack_end. Only the main stack is exported.
 * The runtime walks the current VM in ascending order, including lazy pages. */
extern int runtime_stack_map(unsigned long *start, unsigned long *end);

static char *proc_hex(char *out, unsigned long value)
{
    char digits[2 * sizeof value];
    unsigned n = 0;
    do {
        digits[n++] = "0123456789abcdef"[value & 15];
        value >>= 4;
    } while (value || n < 8);
    while (n) *out++ = digits[--n];
    return out;
}

static long proc_maps(struct file *f, char *buf, size_t count)
{
    size_t skip = f->pos, done = 0;
    unsigned long cursor = 0;
    while (done < count) {
        unsigned long start = cursor, end;
        int prot = runtime_stack_map(&start, &end);
        if (prot < 0) break;
        if (start < cursor || end <= start) return -EIO;
        cursor = end;
        char line[96], *p = proc_hex(line, start);
        *p++ = '-';
        p = proc_hex(p, end);
        *p++ = ' ';
        *p++ = prot & 1 ? 'r' : '-';
        *p++ = prot & 2 ? 'w' : '-';
        *p++ = prot & 4 ? 'x' : '-';
        p = proc_text(p, "p 00000000 00:00 0 ");
        while (p - line < 73) *p++ = ' ';
        p = proc_text(p, "[stack]\n");
        size_t n = p - line;
        if (skip >= n) {
            skip -= n;
            continue;
        }
        n -= skip;
        if (n > count - done) n = count - done;
        memcpy(buf + done, line + skip, n);
        done += n;
        skip = 0;
    }
    f->pos += done;
    return done;
}
#endif

#ifdef NATIVE_DESKTOP
/* fs/proc_namespace.c mountinfo and mounts layouts. Report only mounted
 * filesystems in the calling task's view. Home has two fixed subtrees.
 * Package archive entries and virtual devices are synthetic VFS nodes. */
static long proc_mounts(struct file *f, char *buf, size_t count, int detailed)
{
    if (process_mntns()) return m_report(f, buf, count, detailed);
    char text[640], *p = text;
    if (!archive_only) p = proc_text(p, detailed ?
        "1 0 0:1 / / rw - ext2 Usherb rw\n" : "Usherb / ext2 rw 0 0\n");
    p = proc_text(p, detailed ?
        "2 1 0:3 / /proc rw,nosuid,nodev,noexec - proc proc rw\n" :
        "proc /proc proc rw,nosuid,nodev,noexec 0 0\n");
    p = proc_text(p, detailed ?
        "6 1 0:11 / /sys ro,nosuid,nodev,noexec - sysfs sysfs ro\n" :
        "sysfs /sys sysfs ro,nosuid,nodev,noexec 0 0\n");
    p = proc_text(p, detailed ?
        "5 1 0:5 / /dev/shm rw,nosuid,nodev,noexec - tmpfs tmpfs rw\n" :
        "tmpfs /dev/shm tmpfs rw,nosuid,nodev,noexec 0 0\n");
    if (home_path("/home")) {
        p = proc_text(p, detailed ?
            "3 1 0:8 /home /home rw,nosuid,nodev - usherb Home rw\n" :
            "Home /home usherb rw,nosuid,nodev 0 0\n");
        if (detailed) {
            p = proc_text(p, !process_private_tmp() ? "4 1 0:8 /tmp" :
                               process_game() ? "4 1 0:8 " GAME_TMP :
                               process_steam() ? "4 1 0:8 " STEAM_TMP : "4 1 0:8 " DESKTOP_TMP);
            p = proc_text(p, " /tmp rw,nosuid,nodev - usherb Home rw\n");
        } else p = proc_text(p, "Home /tmp usherb rw,nosuid,nodev 0 0\n");
    }
    size_t bytes = p - text;
    if (f->pos >= bytes) return 0;
    if (count > bytes - f->pos) count = bytes - f->pos;
    memcpy(buf, text + f->pos, count);
    f->pos += count;
    return count;
}
#endif

#ifdef NATIVE_DESKTOP
static char *proc_integer(char *out, unsigned long n, unsigned base)
{
    char digits[24];
    unsigned count = 0;
    do { digits[count++] = '0' + n % base; n /= base; } while (n);
    while (count) *out++ = digits[--count];
    *out++ = '\n';
    return out;
}

static long proc_fdinfo(struct file *file, int fd, char *buf, size_t count)
{
    struct file *f = get(fd);
    if (!f) return -ENOENT;
    char text[96], *p = proc_text(text, "pos:\t");
    p = proc_integer(p, f->pos, 10);
    p = proc_text(p, "flags:\t0");
    p = proc_integer(p, f->flags | (current.fd[fd].cloexec ? CLOEXEC : 0), 8);
    p = proc_text(p, "mnt_id:\t");
    p = proc_integer(p, f->mnt_id, 10);
    size_t n = p - text;
    if (file->pos >= n) return 0;
    n -= file->pos;
    if (count < n) n = count;
    memcpy(buf, text + file->pos, n);
    file->pos += n;
    return n;
}
#endif

static long proc_io(struct file *f, char *buf, size_t count, int writing)
{
#ifdef NATIVE_DESKTOP
    if (tcp_net_file(f->path)) return writing ? -EROFS : proc_tcp_read(f, buf, count);
    if (EQ(f->path, "/proc/mounts")) return writing ? -EROFS : proc_mounts(f, buf, count, 0);
    if (EQ(f->path, "/proc/cpuinfo")) return writing ? -EROFS : proc_cpuinfo(f, buf, count);
    if (EQ(f->path, "/proc/meminfo")) return writing ? -EROFS : proc_meminfo(f, buf, count);
    if (proc_overflow_id(f->path)) {
        static const char id[] = "65534\n";
        if (writing) return -EROFS;
        if (f->pos >= sizeof(id) - 1) return 0;
        size_t left = sizeof(id) - 1 - f->pos;
        if (count > left) count = left;
        memcpy(buf, id + f->pos, count);
        f->pos += count;
        return count;
    }
#endif
    struct proc_view v;
    if (!proc_lookup(f->path, &v) || generation[v.slot] != f->proc_tag) return -ENOENT;
#ifdef NATIVE_DESKTOP
    if (!v.task && !strncmp(v.leaf, "/fdinfo/", 8)) {
        if (writing || !proc_own_process(&v)) return -EACCES;
        return proc_fdinfo(f, proc_fdinfo_number(v.leaf + 8), buf, count);
    }
    enum userns_field field = proc_ns_field(v.leaf);
    if (field) return proc_map_io(f, v.slot, field, buf, count, writing);
    if (EQ(v.leaf, "/mounts") || EQ(v.leaf, "/mountinfo")) {
        if (writing || !proc_own_process(&v)) return -EACCES;
        return proc_mounts(f, buf, count, EQ(v.leaf, "/mountinfo"));
    }
    if (EQ(v.leaf, "/maps")) {
        /* fork and SCM_RIGHTS can transfer an open description to a new PID. */
        if (writing || !proc_own_maps(&v)) return -EACCES;
        return proc_maps(f, buf, count);
    }
#endif
    if (writing) {
        /* pthread_setname_np writes the target thread's comm file. Recheck
         * ownership after SCM_RIGHTS or fork, not only at open time. */
        if (v.pid != process_local_pid(process_id()) || !EQ(v.leaf, "/comm")) return -EACCES;
        TRY(proc_set_name(v.slot, (unsigned long)buf, count));
        return count;
    }
    char comm[16];
    proc_comm(&v, comm);
    /* Keep stat/status one-line fields intact for names with controls. */
    if (!EQ(v.leaf, "/comm"))
        for (size_t i = 0; comm[i]; ++i)
            if ((unsigned char)comm[i] < 32 || comm[i] == 127) comm[i] = '?';
    unsigned threads = proc_threads(v.pid);
    /* Includes four decimal UIDs and GIDs of up to ten digits each. */
#ifdef NATIVE_DESKTOP
    /* Two columns of tab + up to ten decimal digits per PID level. */
    char text[256 + 64 + 24 + 2 * 11 * (PID_MAX_DEPTH + 1)];
#else
    char text[256];
#endif
    char *p = text;
    if (EQ(v.leaf, "/comm")) {
        p = proc_text(p, comm);
        *p++ = '\n';
    } else if (EQ(v.leaf, "/stat")) {
        long group = 0, session = 0;
        if (v.state != 'Z') {
            group = runtime_call(121, v.pid, 0, 0, 0, 0, 0);
            session = runtime_call(124, v.pid, 0, 0, 0, 0, 0);
        }
        p = proc_number(p, v.tid);
        p = proc_text(p, " (");
        p = proc_text(p, comm);
        p = proc_text(p, ") ");
        *p++ = v.state; *p++ = ' ';
        p = proc_number(p, v.ppid); *p++ = ' ';
        p = proc_number(p, group > 0 ? group : 0); *p++ = ' ';
        p = proc_number(p, session > 0 ? session : 0);
        /* tty_nr and tpgid describe the controlling terminal of the
         * queried session, even when a different process reads stat. */
        unsigned device = 0, foreground = 0;
#ifdef NATIVE_DESKTOP
        int pair = pt_session(session);
        if (pair >= 0) {
            device = 0x8800u + pair;
            foreground = pts->pairs[pair].group;
        }
#endif
        *p++ = ' '; p = proc_number(p, device);
        *p++ = ' '; p = foreground ? proc_number(p, foreground) : proc_text(p, "-1");
        /* Fields 9..24 end at RSS. Counters are not yet measured. */
        for (unsigned field = 9; field <= 24; ++field) {
            *p++ = ' ';
#ifdef NATIVE_DESKTOP
            if (field == 18 || field == 19) {
                int n = process_nice(v.slot) + (field == 18 ? 20 : 0);
                if (n < 0) { *p++ = '-'; n = -n; }
                p = proc_number(p, n);
                continue;
            }
#endif
            p = proc_number(p, field == 20 ? threads : 0);
        }
        *p++ = '\n';
    } else {
        p = proc_text(p, "Name:\t");
        p = proc_text(p, comm);
        p = proc_text(p, "\nState:\t");
        *p++ = v.state;
        p = proc_text(p, " (");
        p = proc_text(p, state_name(v.state));
        p = proc_text(p, ")\nTgid:\t");
        p = proc_number(p, v.pid);
        p = proc_text(p, "\nPid:\t");
        p = proc_number(p, v.tid);
        p = proc_text(p, "\nPPid:\t");
        p = proc_number(p, v.ppid);
        for (int group = 0; group < 2; ++group) {
            unsigned uid = process_map_id(process_uid_at(v.leader), group);
            p = proc_text(p, group ? "\nGid:" : "\nUid:");
            for (int i = 0; i < 4; ++i) {
                *p++ = '\t';
                p = proc_number(p, uid);
            }
        }
        p = proc_text(p, "\nThreads:\t");
        p = proc_number(p, threads);
#ifdef NATIVE_DESKTOP
        unsigned nnp, depth;
        process_filter_status(v.slot, &nnp, &depth);
        p = proc_text(p, "\nNoNewPrivs:\t");
        p = proc_number(p, nnp);
        p = proc_text(p, "\nSeccomp:\t");
        p = proc_number(p, depth ? 2 : 0);
        p = proc_text(p, "\nSeccomp_filters:\t");
        p = proc_number(p, depth);
        for (int tid = 0; tid < 2; ++tid) {
            unsigned ids[PID_MAX_DEPTH + 1];
            unsigned count_ids = process_ns_pids(tid ? v.slot : v.leader, ids);
            if (!count_ids) return -ENOENT;
            p = proc_text(p, tid ? "\nNSpid:" : "\nNStgid:");
            for (unsigned i = 0; i < count_ids; ++i) {
                *p++ = '\t';
                p = proc_number(p, ids[i]);
            }
        }
#endif
        *p++ = '\n';
    }
    size_t n = p - text;
    if (f->pos >= n) return 0;
    if (count > n - f->pos) count = n - f->pos;
    memcpy(buf, text + f->pos, count);
    f->pos += count;
    return count;
}
