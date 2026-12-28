/* SPDX-License-Identifier: GPL-2.0-only */
/* A restricted chroot(2) for the namespace sandbox. Only the caller's
 * own proc fdinfo directory can become a root. It has no subdirectories
 * and its entries vanish with its owner. No mount, absolute path, inherited
 * dirfd or proc magic link can restore access to the old filesystem. */

int vfs_chrooted(void) { return current.empty_root != 0; }

void vfs_copy_fs(unsigned parent)
{
    struct context *p = &contexts[parent];
    strcpy(p->cwd, current.cwd);
    strcpy(p->cwd_alias, current.cwd_alias);
    p->cwd_tag = current.cwd_tag;
    p->detached_cwd = current.detached_cwd;
    p->home_cwd = current.home_cwd;
    p->home_root = current.home_root;
    p->empty_root = current.empty_root;
}

static void empty_cwd(void)
{
    strcpy(current.cwd, "/");
    current.cwd_alias[0] = 0;
    current.home_cwd = current.home_root = current.detached_cwd = 0;
    current.cwd_tag = 0;
}

static int fdinfo_root(unsigned long addr)
{
    if (!process_chroot_admin() || current.empty_root) return -EPERM;
    char path[PATH];
    struct proc_view v;
    TRY(user_path(CWD, addr, 0, path, 0));
    if (!proc_lookup(path, &v) || !proc_own_process(&v) || v.task || !EQ(v.leaf, "/fdinfo"))
        return -EPERM;
    if (!generation[active_slot]) return -EPERM;
    current.empty_root = generation[active_slot];
    /* Do not leave an implicit descriptor outside the new root. */
    empty_cwd();
    return 0;
}

static int root_handle(const struct file *f)
{
    struct proc_view v;
    return f && f->kind == DIR_NODE && !proc_stale(f) &&
           proc_lookup(f->path, &v) && proc_own_process(&v) && EQ(v.leaf, "/fdinfo");
}

/* Chromium retains a proc fd solely to count threads and audit its
 * descriptor table. Permit the two metadata directories via that fd.
 * An fd number is handled separately by fstatat, never by openat. */
static int empty_walk(int at, const char *path, char *out, int how)
{
    if (how & RES_ENTRY) return -EROFS;
    if (*path != '/' && at != CWD) {
        struct file *f = get(at);
        if (!f) return -EBADF;
        if (f->kind != DIR_NODE) return -ENOTDIR;
        if (proc_stale(f)) return -ENOENT;
        if (EQ(f->path, "/proc")) {
            /* Reopening "." on this retained capability creates a distinct
               file description. It has the same two metadata-only walks.
               entries() and fchdir() still reject the proc root itself. */
            if (EQ(path, ".") || EQ(path, "./"))
                strcpy(out, "/proc");
            else if (EQ(path, "self/fd") || EQ(path, "self/fd/"))
                strcpy(out, "/proc/self/fd");
            else if (EQ(path, "self/task") || EQ(path, "self/task/"))
                strcpy(out, "/proc/self/task");
            else return -ENOENT;
            goto validate;
        }
        if (!root_handle(f)) return -EACCES;
    }
    while (*path == '/') ++path;
    const char *part = path;
    for (;;) {
        while (*part == '/') ++part;
        if (!*part) break;
        if (*part == '.') {
            ++part;
            if (*part == '.') ++part;
            if (!*part || *part == '/') continue;
        }
        if (current.empty_root == generation[active_slot] && *part != '.' &&
            part == path && strlen(part) <= 3 && proc_fdinfo_number(part) >= 0) {
            strcpy(out, "/proc/self/fdinfo/");
            strcpy(out + sizeof("/proc/self/fdinfo/") - 1, part);
            goto validate;
        }
        return -ENOENT;
    }
    strcpy(out, "/proc/self/fdinfo");
validate:
    if (process_mntns()) {
        /* Do not reinterpret a different bind as proc after a remount. */
        m_last = m_match(out, 0);
        if (!m_last || !EQ(m_last->src, m_last->dst) || (!EQ(m_last->dst, "/proc") && !EQ(m_last->dst, "/")))
            return -ENOENT;
        strcpy(m_logical, out);
    }
    return 0;
}
