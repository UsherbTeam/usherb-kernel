/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c. A private mount tree never alters the global path
 * table. Only normalized, backing paths reach the legacy VFS operations.
 * A non-slash prefix identifies private RAM nodes, never disk filenames. */
enum { M_CAP = 96, M_NODES = 384, M_RO = 1, M_NOSUID = 2, M_NODEV = 4,
       M_NOEXEC = 8, M_REMOUNT = 32, M_BIND = 4096, M_REC = 16384,
       M_PRIVATE = 1 << 18, M_SLAVE = 1 << 19 };
struct m_entry {
    char dst[PATH], src[PATH];
    unsigned flags, id, home_dir;
};
/* A mount namespace copies the topology, not the contents of a tmpfs.
   A backing pool holds the tmpfs instances created by one view. Their
   internal paths start with the creating namespace's immutable serial.
   Each child keeps a reference to every pool still visible in its tree.
   Unlike a namespace slot, the serial cannot be recycled. */
enum { M_WIDE_COUNT = 2, M_WIDE_SIZE = 96 * 1024 };
struct m_node {
    char name[PATH];
    unsigned dir, mode, size, symlink, wide, store;
    unsigned char data[4096];
};
struct m_tree {
    struct m_entry mounts[M_CAP];
    unsigned next, detached, locked_through, stores;
};
struct m_store {
    char prefix[16];
    struct m_node nodes[M_NODES];
    unsigned wide_used;
    unsigned char wide[M_WIDE_COUNT][M_WIDE_SIZE];
};
struct m_arena {
    struct m_tree views[VFS_MNT_LIMIT];
    struct m_store stores[VFS_MNT_LIMIT];
};
_Static_assert(sizeof(struct m_arena) <= (MNT_POOL_SIZE_MIB << 20) && VFS_MNT_LIMIT < 32,
               "mount namespace pool overflow");
static struct m_arena *const m_arena = (void *)(MNT_POOL_MIB * (1UL << 20));
static unsigned m_active, m_refs[VFS_MNT_LIMIT];
static struct m_tree *m_current(void) { return &m_arena->views[process_mntns()]; }

static void m_put_stores(struct m_tree *t, unsigned keep)
{
    for (unsigned i = 0; i < VFS_MNT_LIMIT; ++i)
        if ((t->stores & ~keep & (1u << i)) && !--m_refs[i])
            memset(&m_arena->stores[i], 0, sizeof m_arena->stores[i]);
    t->stores &= keep;
}

static struct m_store *m_backing(const char *p)
{
    unsigned mask = m_current()->stores;
    for (unsigned i = 0; i < VFS_MNT_LIMIT; ++i) {
        if (!(mask & (1u << i))) continue;
        struct m_store *store = &m_arena->stores[i];
        if (!strncmp(p, store->prefix, strlen(store->prefix))) return store;
    }
    return NULL;
}

static int m_register_store(const char *prefix)
{
    if (m_backing(prefix)) return 0;
    for (unsigned i = 0; i < VFS_MNT_LIMIT; ++i) {
        if (m_refs[i]) continue;
        struct m_store *store = &m_arena->stores[i];
        if (strlen(prefix) >= sizeof store->prefix) return -ENOSPC;
        memset(store, 0, sizeof *store);
        strcpy(store->prefix, prefix);
        m_refs[i] = 1;
        m_current()->stores |= 1u << i;
        return 0;
    }
    return -ENOSPC;
}

/* Once the last local bind is detached, this view cannot reach the
   backing via old fds either. Other views keep their own references. */
static void m_prune_stores(struct m_tree *t)
{
    unsigned keep = 0;
    for (unsigned i = 0; i < M_CAP; ++i) {
        const struct m_entry *e = &t->mounts[i];
        if (!e->id || e->src[0] != '\001') continue;
        struct m_store *store = m_backing(e->src);
        if (store) keep |= 1u << (store - m_arena->stores);
    }
    m_put_stores(t, keep);
}

int vfs_mount_clone(unsigned dst, unsigned src, int lock_inherited)
{
    if (!dst || dst >= VFS_MNT_LIMIT || (m_active & (1u << dst)) ||
        src >= VFS_MNT_LIMIT || (src && !(m_active & (1u << src)))) return -EINVAL;
    struct m_tree *t = &m_arena->views[dst];
    if (src) {
        const struct m_tree *parent = &m_arena->views[src];
        if (parent->detached || current.detached_cwd) return -EBUSY;
        memcpy(t, parent, sizeof *t);
        if (lock_inherited) t->locked_through = t->next;
        for (unsigned i = 0; i < VFS_MNT_LIMIT; ++i)
            if (t->stores & (1u << i)) ++m_refs[i];
    } else {
        memset(t, 0, sizeof *t);
        strcpy(t->mounts[0].dst, "/");
        strcpy(t->mounts[0].src, "/");
        t->mounts[0].id = t->next = 1;
    }
    m_active |= 1u << dst;
    return 0;
}

void vfs_mount_destroy(unsigned slot)
{
    if (slot && slot < VFS_MNT_LIMIT && (m_active & (1u << slot))) {
        struct m_tree *t = &m_arena->views[slot];
        m_active &= ~(1u << slot);
        m_put_stores(t, 0);
        memset(t, 0, sizeof *t);
    }
}

/* Our Home backend has path-based handles. While another process has
 * a bind mount, pin its path and ancestors against replacement. */
static int m_busy(const char *path)
{
    if (!m_active) return 0;
    for (unsigned i = 1; i < VFS_MNT_LIMIT; ++i) {
        if (!(m_active & (1u << i))) continue;
        for (unsigned j = 0; j < M_CAP; ++j) {
            const struct m_entry *e = &m_arena->views[i].mounts[j];
            if (e->id && beneath(e->src, path)) return 1;
        }
    }
    return 0;
}

static int m_ram(const char *p) { return p[0] == '\001'; }

static struct m_node *m_find(const char *p)
{
    if (!m_ram(p) || !process_mntns()) return NULL;
    struct m_store *t = m_backing(p);
    if (!t) return NULL;
    for (unsigned i = 0; i < M_NODES; ++i)
        if (EQ(t->nodes[i].name, p)) return &t->nodes[i];
    return NULL;
}

static int m_inspect(const char *p, size_t *size)
{
    struct m_node *n = m_find(p);
    if (!n) return -ENOENT;
    *size = n->size;
    return n->symlink ? LINK_NODE : n->dir ? DIR_NODE : FILE_NODE;
}

static int m_create(const char *p, int dir, unsigned mode)
{
    struct m_store *t = m_backing(p);
    if (!t) return -ENOENT;
    if (m_find(p)) return -EEXIST;
    for (unsigned i = 0; i < M_NODES; ++i) {
        struct m_node *n = &t->nodes[i];
        if (n->name[0]) continue;
        strcpy(n->name, p);
        n->store = (unsigned)(t - m_arena->stores);
        n->dir = dir;
        n->mode = mode & 01777;
        return 0;
    }
    return -ENOSPC;
}

static int m_inside(const char *p, const char *root)
{
    return EQ(root, "/") ? p[0] == '/' : beneath(p, root);
}

static int m_replace(char *out, const char *p, const char *from, const char *to)
{
    if (!m_inside(p, from)) return -ENOENT;
    const char *s = p + (EQ(from, "/") ? 0 : strlen(from));
    if (EQ(s, "/")) s++;
    size_t n = *s && EQ(to, "/") ? 0 : strlen(to);
    if (n + strlen(s) >= PATH) return -ENAMETOOLONG;
    memmove(out + n, s, strlen(s) + 1);
    memcpy(out, to, n);
    return 0;
}

static struct m_entry *m_match(const char *path, int strict)
{
    struct m_tree *t = m_current();
    struct m_entry *best = NULL;
    for (unsigned i = 0; i < M_CAP; ++i) {
        struct m_entry *e = &t->mounts[i];
        if (!e->id || !m_inside(path, e->dst) || (strict && EQ(path, e->dst))) continue;
        if (!best || strlen(e->dst) > strlen(best->dst)) best = e;
    }
    return best;
}

/* A dirfd names a particular mount. Do not silently attach an old fd to
 * a newly mounted object after pivot, umount or namespace slot reuse. */
static struct m_entry *m_by_id(unsigned id)
{
    struct m_tree *t = m_current();
    for (unsigned i = 0; i < M_CAP; ++i) {
        struct m_entry *e = &t->mounts[i];
        if (e->id && e->id == id) return e;
    }
    return NULL;
}

static struct m_entry *m_from_fd(const struct file *f)
{
    if (f->mnt_serial && f->mnt_serial != process_mnt_serial()) return NULL;
    return m_by_id(f->mnt_id ? f->mnt_id : 1);
}

static int m_fd_name(const struct file *f, char *out)
{
    struct m_entry *e = m_from_fd(f);
    if (!e) {
        /* Bubblewrap opens proc before cloning. An old directory handle
         * can address only a proc explicitly re-exposed in the new root. */
        if (!EQ(f->path, "/proc")) return -ENOENT;
        e = m_match("/proc", 0);
        if (!e || !EQ(e->src, "/proc") || !EQ(e->dst, "/proc")) return -ENOENT;
    }
    TRY(m_replace(out, f->path, e->src, e->dst));
    return m_match(out, 0) == e ? 0 : -ENOENT;
}

/* Home writes require a private RAM root with the initial tree detached.
 * An fd additionally remembers the root it was opened under. Like the
 * namespace serial and mount ID, root IDs cannot be recycled. */
static unsigned m_home_root(void)
{
    if (!process_mntns() || m_current()->detached || m_by_id(1)) return 0;
    struct m_entry *root = m_match("/", 0);
    return root && m_ram(root->src) ? root->id : 0;
}

/* A bind of /home may expose the current guest's marked home. The
   parent and any sibling names remain outside the guest's writable root. */
static const char *m_write_root(const struct m_entry *e)
{
    return EQ(e->src, "/home") ? DESKTOP_HOME : e->src;
}

/* Pressure Vessel can re-bind an already-visible directory at exactly
   the same location. Only a downward step into an identical backed
   subtree may retain authority. A read-only parent is never upgraded. */
static int m_identity_child(unsigned parent, const struct m_entry *child, const char *logical)
{
    const struct m_entry *outer = m_by_id(parent);
    if (!outer || (outer->flags & M_RO) || !outer->home_dir || !child->home_dir ||
        !EQ(child->dst, logical) || EQ(outer->dst, child->dst) ||
        !beneath(child->src, m_write_root(outer))) return 0;
    char previous[PATH];
    return !m_replace(previous, child->dst, outer->dst, outer->src) && EQ(previous, child->src);
}

/* Revalidate the exact mount on every mutation. No m_last, path-prefix
 * fallback to another bind, or namespace-local capability grants access.
 * Home cannot expose an alias set read-only per name, so multi-link files
 * remain immutable here, even when a link was added after open. */
static int m_bind_access(unsigned id, const char *path, int directory_handle)
{
    if (!process_mntns()) return may_change(path) ? 0 : -EACCES;
    if (!id || process_uid() != DESKTOP_UID) return -EACCES;
    struct m_entry *e = m_by_id(id);
    if (!e) return -EACCES;
    if (e->flags & M_RO) return -EROFS;
    const char *scope = m_write_root(e);
    if (!e->home_dir || !m_home_root() || !home_path(path) || !desktop_tree(path) ||
        !desktop_tree(scope) || !beneath(path, scope) ||
        (!directory_handle && (EQ(path, scope) || EQ(path, DESKTOP_RUN_STORE)))) return -EACCES;
    char visible[PATH];
    if (m_replace(visible, path, e->src, e->dst) || m_match(visible, 0) != e)
        return -EACCES;
    return 0;
}

static int m_home_change(unsigned id, const char *path, int directory_handle)
{
    TRY(m_bind_access(id, path, directory_handle));
    if (!process_mntns()) return 0;
    if (bound_name(path) || fifo_find(path) || guest_link_find(path)) return -EACCES;
    int ino = home_ino(path);
    if (ino < 0 && ino != -ENOENT) return ino;
    if (ino > 0 && (home_is_link(ino) || home_nlink(ino) != 1)) return -EACCES;
    return 0;
}

static int m_home_fd_write(const struct file *f)
{
    if (f->mnt_serial != process_mnt_serial()) return -EACCES;
    if (process_mntns()) {
        if (!f->home_root || f->home_root != m_home_root()) return -EACCES;
        if (f->flags & PATH_ONLY) return -EBADF;
    }
    return m_home_change(f->mnt_id, f->path, 0);
}

/* Single CPU, non-preemptible syscall path. Copy the result before the
 * next resolution (notably for the two operands of mount and pivot). */
static char m_logical[PATH];
static struct m_entry *m_last;
enum { M_BIND_SOURCE = 8 }; /* m_walk_view only, never from user flags */

void vfs_stage_exec_mount(const char *path)
{
    current.next_exe_mount = 0;
    if (!process_mntns() || !path || !m_last) return;
    char expected[PATH];
    if (m_match(m_logical, 0) == m_last &&
        !m_replace(expected, m_logical, m_last->dst, m_last->src) && EQ(path, expected))
        current.next_exe_mount = m_last->id;
}

/* Linux /proc/self/{exe,cwd} are magic links. A process may follow its
   own still-visible object. Never interpret a backing name as a fresh
   absolute path, disclose another namespace's path or grant a write ID. */
static int m_self_path(const struct proc_view *v, char *logical, char *out)
{
    if (!proc_own_process(v)) return -EACCES;
    if (EQ(v->leaf, "/exe")) {
        if (current.exe_serial != process_mnt_serial() || !current.exe_mount)
            return -ENOENT;
        struct m_entry *e = m_by_id(current.exe_mount);
        if (!e || !v->path || *v->path != '/' || !desktop_visible(v->path))
            return -ENOENT;
        TRY(m_replace(logical, v->path, e->src, e->dst));
        if (m_match(logical, 0) != e) return -ENOENT;
        strcpy(out, v->path);
        return 0;
    }
    const char *cwd = proc_cwd(v);
    if (!cwd || current.detached_cwd) return -ENOENT;
    struct m_entry *e = m_match(cwd, 0);
    if (!e) return -ENOENT;
    TRY(m_replace(out, cwd, e->dst, e->src));
    if (!EQ(out, current.cwd_alias[0] ? current.cwd_alias : cwd)) return -ENOENT;
    if (!m_ram(out) && !desktop_visible(out)) return -EACCES;
    strcpy(logical, cwd);
    return 0;
}

static int m_walk_view(int at, const char *arg, char *out, int how, unsigned *direct)
{
    if (current.empty_root) {
        if (direct) *direct = 0;
        return empty_walk(at, arg, out, how);
    }
    /* A direct path can supply a mount ID for this one operand. Traversal
       through symlinks, magic links or a different Home bind cannot.
       A checked parent inside the same writable directory mount is safe.
       Such an operand can never delegate a new bind. */
    unsigned entered = 0;
    int unsafe = 0;
    if (direct) *direct = 0;
    char *logical = m_logical;
    char expanded[PATH];
    if (*arg == '/') strcpy(logical, "/");
    else if (at == CWD) {
        if (current.detached_cwd) return -ENOENT;
        strcpy(logical, current.cwd);
        if (direct) {
            entered = current.home_cwd;
            unsafe = !entered || !current.home_root || current.home_root != m_home_root();
        }
    } else {
        struct file *f = get(at);
        if (!f) return -EBADF;
        if (f->kind != DIR_NODE) return -ENOTDIR;
        if (proc_stale(f)) return -ENOENT;
        TRY(m_fd_name(f, logical));
        if (direct) {
            entered = f->mnt_id;
            unsafe = f->mnt_serial != process_mnt_serial() ||
                     !f->home_root || f->home_root != m_home_root();
        }
    }
    const char *p = arg;
    unsigned links = 0, home_bind = 0;
    for (;;) {
        while (*p == '/') ++p;
        if (*p) {
            const char *name = p;
            while (*p && *p != '/') ++p;
            size_t len = p - name, used = strlen(logical);
            if (len == 2 && !memcmp(name, "..", 2)) {
                /* The preceding component was checked by is_directory,
                   or is a live directory handle. A traversal above the
                   bind root or across an overlay permanently loses direct. */
                struct m_entry *before = entered ? m_by_id(entered) : NULL;
                if (how == M_BIND_SOURCE || !before || !before->home_dir ||
                    EQ(before->dst, logical) || m_match(logical, 0) != before)
                    unsafe = 1;
                while (used > 1 && logical[used - 1] != '/') --used;
                if (used > 1) --used;
            } else if (len != 1 || *name != '.') {
                if (used > 1) ++used;
                if (len > 255 || used + len >= PATH) return -ENAMETOOLONG;
                logical[used - 1] = '/';
                memcpy(logical + used, name, len);
                used += len;
            }
            logical[used] = 0;
        }
        m_last = m_match(logical, 0);
        if (!m_last) return -ENOENT;
        if (entered && entered != m_last->id &&
            (how == M_BIND_SOURCE || !m_identity_child(entered, m_last, logical))) unsafe = 1;
        if (m_last->home_dir) entered = m_last->id;
        TRY(m_replace(out, logical, m_last->dst, m_last->src));
        if (home_bind && !desktop_tree(out)) return -EACCES;
        if (home_bind && home_bind != m_last->id) {
            /* ~/.steam/root can descend into an identical re-bind of
               ~/.local/share/Steam. links stays nonzero: traversing this
               alias never supplies a writable handle or a bind source. */
            if (how == M_BIND_SOURCE || (m_last->flags & M_RO) ||
                !m_identity_child(home_bind, m_last, logical)) return -EACCES;
            home_bind = m_last->id;
        }
        if (m_ram(out)) {
            struct m_node *node = m_find(out);
            if (node && node->symlink && (*p || !(how & (RES_ENTRY | RES_NOFOLLOW)))) {
                if (++links > MAXSYMLINKS) return -ELOOP;
                const char *to = (const char *)node->data;
                size_t n = node->size;
                if (n + strlen(p) >= PATH) return -ENAMETOOLONG;
                memmove(expanded + n, p, strlen(p) + 1);
                memcpy(expanded, to, n);
                p = expanded;
                size_t base = strlen(logical);
                if (*to == '/') base = 1;
                while (base > 1 && logical[base - 1] != '/') --base;
                logical[base > 1 ? base - 1 : 1] = 0;
                continue;
            }
        } else {
            /* Resolve only the original session's synthetic runtime
               name. After pivot it must exist as a real bind or tmpfs. */
            if (m_last->id == 1 && process_private_tmp() && beneath(out, DESKTOP_RUN)) {
                if (home_session_dir(DESKTOP_RUN_STORE, 0)) return -EACCES;
                TRY(m_replace(out, out, DESKTOP_RUN, DESKTOP_RUN_STORE));
            }
            if (process_private_tmp() && beneath(out, "/tmp") && !beneath(out, DESKTOP_TMP))
                TRY(m_replace(out, out, "/tmp", DESKTOP_TMP));
            if (!desktop_visible(out)) return -EACCES;
            struct guest_link *link = guest_link_find(out);
            if (link && (*p || !(how & (RES_ENTRY | RES_NOFOLLOW)))) {
                if (!link->ino) return -EIO;
                if (process_uid() != DESKTOP_UID || !desktop_tree(out)) return -EACCES;
                if (++links > MAXSYMLINKS) return -ELOOP;
                if (link->target[0] == '/' && !guest_link_root(link->target)) {
                    /* Only a private, already-pivoted root can interpret
                     * an absolute package link. Walk every component again
                     * through this tree's normal visibility/RO checks. */
                    struct m_entry *root = m_match("/", 0);
                    if (!root || !m_ram(root->src)) return -EACCES;
                    size_t n = strlen(link->target);
                    if (n + strlen(p) >= PATH) return -ENAMETOOLONG;
                    memmove(expanded + n, p, strlen(p) + 1);
                    memcpy(expanded, link->target, n);
                    p = expanded;
                    home_bind = 0;
                    strcpy(logical, "/");
                    continue;
                }
                /* Resolve Home links inside the same bind and ownership
                 * domain. Absolute names outside this source are hidden. */
                home_bind = m_last->id;
                size_t used = strlen(out);
                TRY(guest_link_expand(link, expanded, &p, out, &used));
                TRY(m_replace(logical, out, m_last->src, m_last->dst));
                continue;
            }
            struct proc_view v;
            if (proc_lookup(out, &v) && proc_root_link(&v)) {
                if (!*p && (how & (RES_ENTRY | RES_NOFOLLOW))) return 0;
                if (++links > MAXSYMLINKS) return -ELOOP;
                strcpy(logical, "/");
                continue;
            }
            const char *target = link_target(out);
            if (proc_lookup(out, &v) && (EQ(v.leaf, "/exe") || EQ(v.leaf, "/cwd")) &&
                (*p || !(how & (RES_ENTRY | RES_NOFOLLOW)))) {
                if (++links > MAXSYMLINKS) return -ELOOP;
                TRY(m_self_path(&v, logical, out));
                m_last = m_match(logical, 0);
                if (!m_last) return -ENOENT;
            } else if (target && (*target == '/' || m_ram(target)) && (*p || !(how & (RES_ENTRY | RES_NOFOLLOW)))) {
                struct file *f = fd_target(out);
                if (!f || ++links > MAXSYMLINKS) return -EACCES;
                TRY(m_fd_name(f, logical));
                m_last = m_match(logical, 0);
                if (!m_last) return -ENOENT;
                /* Bubblewrap 0.12 pins the source with openat(O_PATH)
                   and gives mount(2) the exact proc fd path. Only that
                   operand may convey a directory from the still-mounted
                   original tree. A suffix, inherited fd, symlink chain or
                   proc traversal by any file operation cannot do so. */
                if (how == M_BIND_SOURCE && direct && !*p && links == 1 && !unsafe &&
                    fd_tail(out) && f->kind == DIR_NODE && (f->flags & PATH_ONLY) &&
                    f->mnt_serial == process_mnt_serial() && f->mnt_id == 1 &&
                    m_last->id == 1 && !m_current()->detached)
                    *direct = 1;
                strcpy(out, f->path);
            }
            /* No device access through nodev aliases. */
            if ((m_last->flags & M_NODEV) && beneath(out, "/dev") && !beneath(out, PSHM) && !virtual_dir(out))
                return -EACCES;
        }
        if (!*p) break;
        const char *q = p;
        while (*q == '/') ++q;
        int rc = is_directory(out);
        if (rc < 0 && !((how & RES_MKDIR) && !*q && rc == -ENOENT)) return rc;
        if (!*q) break;
    }
    if (direct && !unsafe && !links) *direct = m_last->id;
    return 0;
}

/* Chromium keeps its lock and cookie in the profile, but its listener
   lives below a short, per-session directory. Persist only the guest
   spelling, never a hidden backing path. Even a dangling socket name must
   have a reachable parent on the exact marked session bind. A subsequent
   lookup walks the private root afresh and cannot grant write authority. */
static const char *m_session_target(const char *path, const char *target)
{
    if (!process_private_tmp() || !beneath(path, DESKTOP_HOME) || !m_home_root())
        return NULL;
    const char *base, *store;
    if (beneath(target, "/tmp")) {
        base = "/tmp";
        store = DESKTOP_TMP;
        if (beneath(target, DESKTOP_TMP) || beneath(target, "/tmp/.xdg-runtime") ||
            beneath(target, "/tmp/.X11-unix")) return NULL;
    } else if (beneath(target, DESKTOP_RUN)) {
        base = DESKTOP_RUN;
        store = DESKTOP_RUN_STORE;
    } else return NULL;
    const char *part = target + strlen(base);
    if (!*part) return NULL;
    while (*part) {
        const char *start = ++part;
        while (*part && *part != '/') ++part;
        size_t n = part - start;
        if (!n || (n == 1 && *start == '.') || (n == 2 && !memcmp(start, "..", 2)))
            return NULL;
    }
    const struct m_entry *e = m_match(target, 0);
    if (!e || !EQ(e->dst, base) || !EQ(e->src, store)) return NULL;
    char saved[PATH], out[PATH];
    struct m_entry *last = m_last;
    strcpy(saved, m_logical);
    unsigned direct;
    int ok = !m_walk_view(CWD, target, out, RES_ENTRY, &direct) &&
             direct == e->id && !m_bind_access(direct, out, 0) &&
             beneath(out, store) && EQ(out + strlen(store), target + strlen(base));
    strcpy(m_logical, saved);
    m_last = last;
    return ok ? base : NULL;
}

static int m_walk(int at, const char *arg, char *out, int how)
{
    return m_walk_view(at, arg, out, how, NULL);
}

static int m_operand(unsigned long addr, char *logical, char *path, unsigned *direct)
{
    if (!user_str(addr, PATH)) return -EFAULT;
    if (!*(const char *)addr) return -ENOENT;
    TRY(m_walk_view(CWD, (const char *)addr, path, direct ? M_BIND_SOURCE : 0, direct));
    strcpy(logical, m_logical);
    size_t unused;
    return inspect(path, &unused);
}

static int m_mount(unsigned long src, unsigned long dst, unsigned long fs,
                   unsigned flags, unsigned long options)
{
    if (!process_mnt_admin()) return -EPERM;
    if ((flags & 0xffff0000u) == 0xc0ed0000u) flags &= 0xffffu;
    flags &= ~32768u; /* MS_SILENT */
    char where[PATH], dest[PATH], from[PATH], source[PATH];
    int type = m_operand(dst, where, dest, NULL);
    if (type < 0) return type;
    struct m_tree *t = m_current();
    struct m_entry *point = m_last;
    if ((flags & ~M_REC) == M_PRIVATE || (flags & ~M_REC) == M_SLAVE)
        return EQ(where, point->dst) ? 0 : -EINVAL; /* all trees are private */
    if (flags & M_REMOUNT) {
        if (!(flags & M_BIND) || !EQ(where, point->dst)) return -EINVAL;
        if (flags & ~(15u | M_BIND | M_REMOUNT | 1024u | 2048u | (1u << 21))) return -EOPNOTSUPP;
        if ((flags & M_RO) && home_writer_on(process_mnt_serial(), point->id)) return -EBUSY;
        /* Never clear restrictions carried by a bind source. */
        point->flags |= flags & 15;
        return 0;
    }
    if (flags & ~(15u | M_BIND | M_REC)) return -EOPNOTSUPP;
    unsigned slot = M_CAP;
    for (unsigned i = 0; i < M_CAP; ++i) {
        struct m_entry *e = &t->mounts[i];
        if (!e->id) slot = i;
        else if (m_inside(e->dst, where)) return -EBUSY;
    }
    if (slot == M_CAP || t->next >= 0x7fffffffu) return -ENOSPC;
    struct m_entry *e = &t->mounts[slot];
    unsigned mode = flags & 15, home_dir = 0;
    if (flags & M_BIND) {
        unsigned direct;
        int kind = m_operand(src, from, source, &direct);
        if (kind < 0) return kind;
        if ((type == DIR_NODE) != (kind == DIR_NODE)) return -ENOTDIR;
        if (kind == LINK_NODE || kind == NS_NODE || kind == SHM_NODE) return -EOPNOTSUPP;
        if (kind == SOCKET_NODE && !socket_path_allowed(source)) return -EACCES;
        for (unsigned i = 0; i < M_CAP; ++i) {
            struct m_entry *other = &t->mounts[i];
            if (other->id && !EQ(other->dst, from) && m_inside(other->dst, from))
                return -EOPNOTSUPP; /* no flattening nested mount protections */
        }
        mode |= m_last->flags;
        /* Only a directly named, marked guest directory from the original
           tree or another such bind can carry Home write authority. */
        home_dir = kind == DIR_NODE && direct == m_last->id &&
                   (direct == 1 || m_last->home_dir) && process_uid() == DESKTOP_UID &&
                   home_path(source) && (desktop_tree(source) ||
                   (EQ(source, "/home") && desktop_tree(DESKTOP_HOME)));
        if (sysfs_tree(source)) mode |= M_RO | M_NOSUID | M_NODEV | M_NOEXEC;
    } else {
        if (type != DIR_NODE) return -ENOTDIR;
        if (!fs || !user_str(fs, 32)) return -EFAULT;
        if (options && !user_str(options, PATH)) return -EFAULT;
        if (!EQ((const char *)fs, "tmpfs")) return -EOPNOTSUPP;
        unsigned perms = 01777;
        if (options && *(const char *)options) {
            const char *opt = (const char *)options;
            if (strncmp(opt, "mode=", 5) || !opt[5]) return -EOPNOTSUPP;
            perms = 0;
            for (opt += 5; *opt; ++opt) {
                if (*opt < '0' || *opt > '7') return -EOPNOTSUPP;
                perms = perms * 8 + *opt - '0';
                if (perms > 01777) return -EINVAL;
            }
        }
        source[0] = '\001';
        char *end = proc_number(source + 1, process_mnt_serial());
        *end++ = ':';
        *end = 0;
        TRY(m_register_store(source));
        proc_number(end, t->next + 1);
        TRY(m_create(source, 1, perms));
        mode |= M_NOSUID | M_NODEV;
    }
    e->id = ++t->next;
    e->flags = mode;
    e->home_dir = home_dir;
    strcpy(e->src, source);
    strcpy(e->dst, where);
    return 0;
}

/* Linux pivot_root(new, put_old), including the stacking idiom
 * pivot_root(".", "."); fchdir(oldfd); umount2(".", MNT_DETACH).
 * The covered root can only be used for that final detach operation. */
static int m_pivot(unsigned long addr, unsigned long put)
{
    if (!process_mnt_admin()) return -EPERM;
    char root[PATH], old[PATH], path[PATH], tmp[PATH], prefix[PATH];
    int type = m_operand(addr, root, path, NULL);
    if (type < 0) return type;
    if (type != DIR_NODE) return -ENOTDIR;
    struct m_entry *fresh = m_last;
    if (!EQ(root, fresh->dst) || EQ(root, "/") || !m_ram(path)) return -EINVAL;
    type = m_operand(put, old, path, NULL);
    if (type < 0) return type;
    if (type != DIR_NODE) return -ENOTDIR;
    if (fresh != m_last || !m_inside(old, root)) return -EINVAL;
    struct m_tree *t = m_current();
    if (t->detached) return -EBUSY;
    if (fresh->id <= t->locked_through) return -EINVAL;
    int stack = EQ(root, old);
    TRY(m_replace(prefix, old, root, "/"));
    for (int commit = 0; commit < 2; ++commit) {
        for (unsigned i = 0; i < M_CAP; ++i) {
            struct m_entry *e = &t->mounts[i];
            if (!e->id) continue;
            if (m_inside(e->dst, root)) {
                if (!stack && m_inside(e->dst, old)) return -EBUSY;
                TRY(m_replace(tmp, e->dst, root, "/"));
            } else if (stack) {
                if (commit) {
                    if (EQ(e->dst, "/")) t->detached = e->id;
                    e->id = 0;
                }
                continue;
            } else TRY(m_replace(tmp, e->dst, "/", prefix));
            if (commit) strcpy(e->dst, tmp);
        }
    }
    m_prune_stores(t);
    strcpy(current.cwd, "/");
    current.cwd_alias[0] = 0;
    current.cwd_tag = current.detached_cwd = 0;
    current.home_cwd = current.home_root = 0;
    return 0;
}

static int m_umount(unsigned long addr, unsigned flags)
{
    if (!process_mnt_admin()) return -EPERM;
    if (flags & ~10u) return -EINVAL;
    if (!user_str(addr, PATH)) return -EFAULT;
    struct m_tree *t = m_current();
    if (current.detached_cwd && EQ((const char *)addr, ".") &&
        t->detached == current.detached_cwd && (flags & 2)) {
        t->detached = 0;
        return 0;
    }
    char where[PATH], path[PATH];
    TRY(m_operand(addr, where, path, NULL));
    if (EQ(where, "/") || !EQ(where, m_last->dst)) return -EINVAL;
    for (unsigned i = 0; i < M_CAP; ++i) {
        struct m_entry *e = &t->mounts[i];
        if (!e->id || !m_inside(e->dst, where)) continue;
        if (e->id <= t->locked_through) return -EINVAL;
        if ((!(flags & 2) && e != m_last) || home_writer_on(process_mnt_serial(), e->id))
            return -EBUSY;
    }
    for (unsigned i = 0; i < M_CAP; ++i) {
        struct m_entry *e = &t->mounts[i];
        if (e->id && m_inside(e->dst, where)) e->id = 0;
    }
    m_prune_stores(t);
    return 0;
}

/* Emit one bounded line at a time. Escape whitespace and backslashes as
 * in /proc/PID/mountinfo, including when a read splits a line. */
static char *m_escape(char *out, const char *s)
{
    for (; *s; ++s) {
        unsigned c = (unsigned char)*s;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\\') {
            *out++ = '\\';
            *out++ = '0' + (c >> 6);
            *out++ = '0' + ((c >> 3) & 7);
            *out++ = '0' + (c & 7);
        } else *out++ = c;
    }
    return out;
}

static long m_report(struct file *f, char *buf, size_t count, int detailed)
{
    struct m_tree *t = m_current();
    size_t off = 0, total = 0;
    for (unsigned i = 0; i < M_CAP && total < count; ++i) {
        struct m_entry *e = &t->mounts[i];
        if (!e->id) continue;
        char line[8 * PATH + 256], *p = line;
        int sys = sysfs_tree(e->src);
        const char *fs = m_ram(e->src) ? "tmpfs" : sys ? "sysfs" :
            beneath(e->src, "/proc") ? "proc" : "usherb";
        if (detailed) {
            struct m_entry *parent = m_match(e->dst, 1);
            p = proc_number(p, e->id);
            *p++ = ' ';
            p = proc_number(p, parent ? parent->id : 0);
            p = proc_text(p, m_ram(e->src) ? " 0:10 " : sys ? " 0:11 " : " 0:1 ");
            const char *root = sys ? e->src + sizeof("/sys") - 1 : e->src;
            p = m_escape(p, m_ram(e->src) || !*root ? "/" : root);
        } else p = proc_text(p, fs);
        *p++ = ' ';
        p = m_escape(p, e->dst);
        *p++ = ' ';
        if (!detailed) { p = proc_text(p, fs); *p++ = ' '; }
        p = proc_text(p, e->flags & M_RO ? "ro" : "rw");
        if (e->flags & M_NOSUID) p = proc_text(p, ",nosuid");
        if (e->flags & M_NODEV) p = proc_text(p, ",nodev");
        if (e->flags & M_NOEXEC) p = proc_text(p, ",noexec");
        if (detailed) {
            p = proc_text(p, " - ");
            p = proc_text(p, fs);
            p = proc_text(p, sys ? " sysfs ro\n" : " none rw\n");
        } else p = proc_text(p, " 0 0\n");
        size_t bytes = p - line;
        if (f->pos < off + bytes) {
            size_t start = f->pos - off, n = bytes - start;
            if (n > count - total) n = count - total;
            memcpy(buf + total, line + start, n);
            total += n;
            f->pos += n;
        }
        off += bytes;
    }
    return total;
}

static unsigned char *m_bytes(struct m_node *n)
{
    return n->wide ? m_arena->stores[n->store].wide[n->wide - 1] : n->data;
}

static int m_resize(struct m_node *n, unsigned long size)
{
    if (!n) return -ENOENT;
    if (n->dir) return -EISDIR;
    if (n->symlink) return -EINVAL;
    if (size > M_WIDE_SIZE) return -EFBIG;
    struct m_store *t = &m_arena->stores[n->store];
    if (size > sizeof n->data && !n->wide) {
        unsigned i;
        for (i = 0; i < M_WIDE_COUNT; ++i)
            if (!(t->wide_used & (1u << i))) break;
        if (i == M_WIDE_COUNT) return -ENOSPC;
        t->wide_used |= 1u << i;
        n->wide = i + 1;
        memcpy(m_bytes(n), n->data, n->size);
    } else if (size <= sizeof n->data && n->wide) {
        /* On shrink the first size bytes survive, the rest are never
           observable if this slot is assigned to another file. */
        memcpy(n->data, m_bytes(n), size);
        t->wide_used &= ~(1u << (n->wide - 1));
        n->wide = 0;
    }
    if (size > n->size) memset(m_bytes(n) + n->size, 0, size - n->size);
    n->size = (unsigned)size;
    return 0;
}

static int m_open(const char *p, unsigned flags, unsigned mode, int fd, struct file *f)
{
    struct m_node *n = m_find(p);
    if (!n) {
        if (!(flags & CREATE) || (flags & DIRECTORY)) return -ENOENT;
        TRY(m_create(p, 0, mode & ~runtime_umask()));
        n = m_find(p);
        if (!n) return -EIO;
    } else if ((flags & (CREATE | EXCL)) == (CREATE | EXCL)) return -EEXIST;
    if (n->symlink && !(flags & PATH_ONLY)) return -ELOOP;
    if (n->dir && (flags & (3 | TRUNC))) return -EISDIR;
    if (!n->dir && (flags & DIRECTORY)) return -ENOTDIR;
    if ((flags & TRUNC) && (flags & 3)) TRY(m_resize(n, 0));
    *f = (struct file){ .kind = n->symlink ? LINK_NODE : n->dir ? DIR_NODE : FILE_NODE,
        .refs = 1, .flags = flags & ~(CREATE | EXCL | TRUNC | CLOEXEC),
        .mnt_serial = process_mnt_serial(), .mnt_id = m_last->id };
    strcpy(f->path, p);
    current.fd[fd] = (struct descriptor){f, !!(flags & CLOEXEC)};
    return fd;
}

static long m_io(struct file *f, char *buf, size_t count, int writing)
{
    if ((f->flags & PATH_ONLY) || !m_from_fd(f)) return -EBADF;
    struct m_node *n = m_find(f->path);
    if (!n) return -ENOENT;
    if (n->dir) return -EISDIR;
    if (n->symlink) return -EBADF;
    if (writing) {
        struct m_entry *e = m_from_fd(f);
        if (!e || (e->flags & M_RO)) return -EROFS;
        if (f->flags & APPEND) f->pos = n->size;
        if (!count) return 0;
        if (f->pos >= M_WIDE_SIZE) return -EFBIG;
        if (count > M_WIDE_SIZE - f->pos) count = M_WIDE_SIZE - f->pos;
        if (f->pos + count > n->size) TRY(m_resize(n, f->pos + count));
        memcpy(m_bytes(n) + f->pos, buf, count);
    } else {
        if (f->pos >= n->size) return 0;
        if (count > n->size - f->pos) count = n->size - f->pos;
        memcpy(buf, m_bytes(n) + f->pos, count);
    }
    f->pos += count;
    return count;
}

static int m_list(const char *path, void (*emit)(const char *, int))
{
    struct m_store *t = m_backing(path);
    if (!t || !m_find(path)) return -ENOENT;
    size_t off = strlen(path);
    for (unsigned i = 0; i < M_NODES; ++i) {
        struct m_node *n = &t->nodes[i];
        if (!beneath(n->name, path) || !n->name[off]) continue;
        const char *leaf = n->name + off + 1;
        if (!strchr(leaf, '/')) emit(leaf, n->dir);
    }
    return 0;
}

static int m_remove(const char *path, int dir)
{
    struct m_node *n = m_find(path);
    if (!n) return -ENOENT;
    if (m_last->flags & M_RO) return -EROFS;
    if (dir != (int)n->dir) return dir ? -ENOTDIR : -EISDIR;
    struct m_store *t = &m_arena->stores[n->store];
    if (m_busy(path) || EQ(m_last->dst, m_logical)) return -EBUSY;
    for (unsigned i = 0; i < M_NODES; ++i)
        if (&t->nodes[i] != n && beneath(t->nodes[i].name, path)) return -39;
    for (unsigned i = 0; i < NOPEN; ++i)
        if (files[i].refs && EQ(files[i].path, path)) return -EBUSY;
    if (n->wide) t->wide_used &= ~(1u << (n->wide - 1));
    memset(n, 0, sizeof *n);
    return 0;
}

/* rename(2) for cache files made by GLib and ldconfig. Both operands
   are resolved with RES_ENTRY. Replacing a symlink must never overwrite
   its target. The path-based VFS refuses busy destinations, and only
   updates source handles after every fallible check has passed. */
static int m_rename(const char *old, const struct m_entry *from, const char *dst, int noreplace)
{
    if (!m_ram(old) || !m_ram(dst) || !from || from != m_last) return -18; /* EXDEV */
    if (from->flags & M_RO) return -EROFS;
    struct m_node *n = m_find(old), *target = m_find(dst);
    if (!n) return -ENOENT;
    if (target && noreplace) return -EEXIST;
    if (EQ(old, dst)) return 0;
    if (n->dir) return -EOPNOTSUPP;
    if (m_busy(old) || m_busy(dst)) return -EBUSY;
    if (target) TRY(m_remove(dst, 0));
    strcpy(n->name, dst);
    for (unsigned i = 0; i < NOPEN; ++i)
        if (files[i].refs && EQ(files[i].path, old)) strcpy(files[i].path, dst);
    return 0;
}

/* Only the logical name is visible to getcwd and proc. The backing
   path is for Home busy checks, never for resolution or authorization. */
static void m_set_cwd(const char *logical, const char *backing)
{
    strcpy(current.cwd, logical);
    current.cwd_tag = current.detached_cwd = 0;
    if (EQ(logical, backing)) current.cwd_alias[0] = 0;
    else strcpy(current.cwd_alias, backing);
}

static int m_chdir_fd(const struct file *f)
{
    if (f->mnt_id && f->mnt_id == m_current()->detached &&
        f->mnt_serial == process_mnt_serial()) {
        current.detached_cwd = f->mnt_id;
        current.cwd_alias[0] = 0;
        return 0;
    }
    char path[PATH];
    TRY(m_fd_name(f, path));
    m_set_cwd(path, f->path);
    current.home_cwd = f->mnt_id;
    current.home_root = f->home_root;
    return 0;
}

static int m_symlink(const char *path, unsigned long target)
{
    if (m_last->flags & M_RO) return -EROFS;
    if (!user_str(target, PATH)) return -EFAULT;
    const char *text = (const char *)target;
    if (!*text) return -ENOENT;
    TRY(m_create(path, 0, 0777));
    struct m_node *n = m_find(path);
    if (!n) return -EIO;
    n->size = strlen(text);
    memcpy(n->data, text, n->size + 1);
    n->symlink = 1;
    return 0;
}

/* Linux mount_setattr(2), version 0. Only additive restrictions on
 * existing private mounts. Never reinterpret a user pointer as a kernel
 * path or silently drop a request to change propagation or ownership. */
static int m_setattr(int fd, unsigned long name, unsigned flags,
                     unsigned long data, size_t size)
{
    if (!process_mnt_admin()) return -EPERM;
    if (flags & ~(0x8000u | EMPTY_PATH)) return -EINVAL;
    uint64_t attr[4];
    if (size != sizeof attr) return -EINVAL;
    if (!user_ok(data, size) || !user_str(name, PATH)) return -EFAULT;
    memcpy(attr, (const void *)data, size);
    if ((attr[0] & ~15UL) || attr[1] || attr[2] || attr[3]) return -EOPNOTSUPP;
    char logical[PATH];
    if (!*(const char *)name) {
        if (!(flags & EMPTY_PATH)) return -ENOENT;
        struct file *f = get(fd);
        if (!f) return -EBADF;
        TRY(m_fd_name(f, logical));
    } else {
        char path[PATH];
        TRY(m_walk(fd, (const char *)name, path, 0));
        strcpy(logical, m_logical);
    }
    struct m_entry *e = m_match(logical, 0);
    if (!e || !EQ(e->dst, logical)) return -EINVAL;
    if (attr[0] & M_RO) {
        struct m_tree *t = m_current();
        for (unsigned i = 0; i < M_CAP; ++i) {
            const struct m_entry *p = &t->mounts[i];
            if (p->id && (p == e || ((flags & 0x8000u) && m_inside(p->dst, logical))) &&
                home_writer_on(process_mnt_serial(), p->id)) return -EBUSY;
        }
    }
    e->flags |= attr[0];
    if (flags & 0x8000u) {
        struct m_tree *t = m_current();
        for (unsigned i = 0; i < M_CAP; ++i)
            if (t->mounts[i].id && m_inside(t->mounts[i].dst, logical))
                t->mounts[i].flags |= attr[0];
    }
    return 0;
}
