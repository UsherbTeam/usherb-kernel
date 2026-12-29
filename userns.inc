/* SPDX-License-Identifier: GPL-2.0-only */
/* Nested user namespaces and one private mount layer. Adapted from
 * Linux v6.12 kernel/user_namespace.c (set_cred_user_ns, new_idmap_permitted
 * and proc_setgroups_write), kernel/nsproxy.c (copy_namespaces), kernel/fork.c,
 * fs/namespace.c (copy_mnt_ns) and include/uapi/linux/{sched,capability}.h.
 * Local capabilities never override the immutable kernel credential used
 * for device, signal, file and process authorization. */
enum {
    CLONE_NEWNS = 0x00020000, CLONE_NEWUSER = 0x10000000, CLONE_NEWNET = 0x40000000,
    CAP_SETPCAP = 8, CAP_SYS_ADMIN = 21, CAP_SETFCAP = 31, MAX_USER_DEPTH = 32,
    CAP_LAST_CAP = 40, OVERFLOW_ID = 65534
};
#define NS_FULL_CAPS ((1UL << (CAP_LAST_CAP + 1)) - 1)

struct user_namespace {
    word serial, creator;
    uint32_t inside[2]; /* UID, GID. Each maps exactly one kernel ID. */
    /* Immutable parent snapshot. An exited parent may lose its slot,
       but no later creator inherits the authority of its serial. */
    word parent_serial;
    uint32_t outside[2];
    unsigned deny_groups, depth, parent_setfcap;
};
struct ns_cred {
    word group_serial;
    unsigned ns, mnt, net_serial;
    word effective, permitted, inheritable, bounding;
};
struct mount_namespace {
    word serial, owner_serial;
    unsigned refs; /* one per live thread group, independent of zombies */
};
static struct mount_namespace mount_spaces[VFS_MNT_LIMIT];
static struct user_namespace user_spaces[SLOTS];
static struct ns_cred credentials[SLOTS];
static word identity_serial;
/* Never recycle nsfs inodes while namespace handles may still exist.
   Linux v6.12 reserves 0xEFFFFFFD for the initial user namespace. */
static unsigned next_ns_ino = 0xf0000000U;

/* The socket holds its creating namespace's immutable serial, even if
 * the task later unshares, exits or passes the fd over a UNIX socket. */
unsigned process_netns(void) { return credentials[active].net_serial; }
unsigned process_net_serial_at(unsigned slot) { return credentials[slot].net_serial; }

unsigned process_mntns(void)
{
    return credentials[current.leader].mnt;
}

word process_mnt_serial(void)
{
    return mount_spaces[process_mntns()].serial;
}

word process_mnt_serial_at(unsigned slot)
{
    if (slot >= task_end || tasks[slot].state == FREE) return 0;
    return mount_spaces[credentials[tasks[slot].leader].mnt].serial;
}

static int local_admin(void)
{
    const struct ns_cred *cred = &credentials[active];
    return process_uid() == DESKTOP_UID && cred->ns &&
           (cred->effective & (1UL << CAP_SYS_ADMIN));
}

int process_chroot_admin(void)
{
    const struct ns_cred *cred = &credentials[active];
    return process_uid() == DESKTOP_UID && cred->ns &&
           (cred->effective & (1UL << 18)); /* CAP_SYS_CHROOT */
}

int process_mnt_admin(void)
{
    if (vfs_chrooted()) return 0;
    const struct mount_namespace *tree = &mount_spaces[process_mntns()];
    return tree->refs && local_admin() &&
           tree->owner_serial == user_spaces[credentials[active].ns].serial;
}

static void inherit_identity(unsigned slot, unsigned leader)
{
    credentials[slot] = credentials[active];
    if (slot == leader) {
        credentials[slot].group_serial = ++identity_serial;
        unsigned mnt = credentials[slot].mnt;
        if (mnt) ++mount_spaces[mnt].refs;
    }
}

/* finish() runs exactly once per group. A leader exiting before its last
   thread, a parked vfork parent and an exec all keep their reference. */
static void release_mount_namespace(unsigned leader)
{
    unsigned mnt = credentials[leader].mnt;
    if (!mnt) return;
    if (!--mount_spaces[mnt].refs) {
        vfs_mount_destroy(mnt);
        mount_spaces[mnt] = (struct mount_namespace){0};
    }
    credentials[leader].mnt = 0;
}

/* A slot is pinned by every task referring to it, including an exited
 * leader or unreaped zombie. Proc fds retain only serial numbers. Scan
 * only on namespace creation, while the single CPU cannot switch tasks. */
static int unused_namespace(void)
{
    if (process_uid() != DESKTOP_UID || vfs_chrooted()) return -1;
    unsigned parent = credentials[active].ns;
    if (parent) {
        const struct user_namespace *p = &user_spaces[parent];
        if (p->depth >= MAX_USER_DEPTH) return -28;
        if (p->inside[0] == UINT32_MAX || p->inside[1] == UINT32_MAX) return -1;
    }
    unsigned char used[SLOTS] = {0};
    for (unsigned i = 0; i < task_end; ++i)
        if (tasks[i].state != FREE) used[credentials[i].ns] = 1;
    for (unsigned i = 1; i < SLOTS; ++i)
        if (!used[i]) return (int)i;
    return -28;
}

static void install_namespace(unsigned slot, unsigned ns)
{
    const struct ns_cred *cred = &credentials[active];
    const struct user_namespace *parent = &user_spaces[cred->ns];
    user_spaces[ns] = (struct user_namespace){
        .serial = next_ns_ino++, .creator = cred->group_serial,
        .inside = {UINT32_MAX, UINT32_MAX},
        .outside = {cred->ns ? parent->inside[0] : DESKTOP_UID,
                    cred->ns ? parent->inside[1] : DESKTOP_UID},
        .parent_serial = parent->serial, .depth = parent->depth + 1,
        .parent_setfcap = !!(cred->effective & (1UL << CAP_SETFCAP)),
        .deny_groups = parent->deny_groups
    };
    credentials[slot] = (struct ns_cred){
        .group_serial = credentials[slot].group_serial, .ns = ns,
        .mnt = credentials[slot].mnt, .net_serial = credentials[slot].net_serial,
        .permitted = NS_FULL_CAPS, .effective = NS_FULL_CAPS, .bounding = NS_FULL_CAPS
    };
    protection[slot].signal = 0;
}

struct new_namespaces { unsigned user, mnt, net; };

/* No task switch between preparation and installation. The parent stays
   unchanged, including on failure to allocate a VM or copy a mount tree.
   CLONE_NEWUSER confers CAP_SYS_ADMIN in the prospective user namespace
   only. A tree copied in the same syscall belongs to that new namespace. */
static int prepare_namespaces(word flags, struct new_namespaces *pending)
{
    *pending = (struct new_namespaces){0};
    if (flags & ~(word)(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWNET)) return -22;
    if ((flags & CLONE_NEWNS) && vfs_chrooted()) return -1;
    if (flags & CLONE_NEWUSER) {
        int ns = unused_namespace();
        if (ns < 0) return ns;
        pending->user = ns;
    }
    if ((flags & CLONE_NEWNET) && !pending->user && !local_admin()) return -1;
    pending->net = !!(flags & CLONE_NEWNET);
    unsigned needed = !!pending->user + !!(flags & CLONE_NEWNS) + pending->net;
    if (next_ns_ino > UINT32_MAX - needed) return -28;
    if (!(flags & CLONE_NEWNS)) return 0;
    if (!pending->user && !local_admin()) return -1;
    unsigned mnt;
    for (mnt = 1; mnt < VFS_MNT_LIMIT && mount_spaces[mnt].refs; ++mnt) {}
    if (mnt == VFS_MNT_LIMIT) return -28;
    /* copy_mnt_ns locks inherited mounts when authority changes.
       A nested user namespace may add mounts but may not unmask a
       parent mount by detaching an inherited one. */
    int rc = vfs_mount_clone(mnt, process_mntns(), pending->user || !process_mnt_admin());
    if (rc < 0) return rc;
    pending->mnt = mnt;
    return 0;
}

static void install_namespaces(unsigned slot, const struct new_namespaces *pending)
{
    if (pending->user) install_namespace(slot, pending->user);
    if (pending->net) credentials[slot].net_serial = next_ns_ino++;
    if (pending->mnt) {
        /* fork copied a group reference. unshare replaces the caller's
           own reference. The prepared view already owns its tmpfs refs. */
        release_mount_namespace(slot);
        mount_spaces[pending->mnt] = (struct mount_namespace){
            .serial = next_ns_ino++, .refs = 1,
            .owner_serial = user_spaces[credentials[slot].ns].serial
        };
        credentials[slot].mnt = pending->mnt;
    }
}

static long unshare_userns(word flags)
{
    if (!flags) return 0;
    /* The leader owns its own fs context. No unsharing a live shared
       cwd, thread group or vfork address space on this kernel. */
    if (active != current.leader || has_siblings() || !runtime_private_vm()) return -22;
    struct new_namespaces pending;
    int rc = prepare_namespaces(flags, &pending);
    if (rc < 0) return rc;
    install_namespaces(active, &pending);
    return 0;
}

unsigned process_map_id(unsigned kernel_id, int group)
{
    unsigned ns = credentials[active].ns;
    if (!ns) return kernel_id;
    unsigned id = user_spaces[ns].inside[!!group];
    return kernel_id == DESKTOP_UID && id != UINT32_MAX ? id : OVERFLOW_ID;
}

/* The overflow display value does not create an actual mapping. */
int process_id_matches(unsigned id, int group)
{
    unsigned ns = credentials[active].ns;
    if (!ns) return id == (unsigned)process_uid();
    return id != UINT32_MAX && id == user_spaces[ns].inside[!!group];
}

word process_userns(unsigned slot)
{
    return user_spaces[credentials[slot].ns].serial;
}

int userns_can_write(unsigned slot)
{
    unsigned ns = credentials[slot].ns;
    const struct ns_cred *caller = &credentials[active];
    if (!ns || process_uid() != DESKTOP_UID || !process_peer(slot) ||
        tasks[slot].state == FREE || tasks[slot].state == ZOMBIE) return 0;
    if (tasks[slot].leader != current.leader && !runtime_dumpable(tasks[slot].leader))
        return 0;
    if (caller->ns == ns) return !!(caller->effective & (1UL << CAP_SYS_ADMIN));
    /* Only the creating process in the parent namespace. A reused PID
       or unrelated task with the same global UID is insufficient. */
    return user_spaces[caller->ns].serial == user_spaces[ns].parent_serial &&
           caller->group_serial == user_spaces[ns].creator;
}

unsigned userns_read_field(unsigned slot, enum userns_field field)
{
    const struct user_namespace *ns = &user_spaces[credentials[slot].ns];
    return field == NS_SETGROUPS ? ns->deny_groups : ns->inside[field == NS_GID_MAP];
}

unsigned userns_read_parent(unsigned slot, enum userns_field field)
{
    unsigned target = credentials[slot].ns;
    int group = field == NS_GID_MAP;
    if (target == credentials[active].ns) return user_spaces[target].outside[group];
    return process_map_id(DESKTOP_UID, group);
}

int userns_write_field(unsigned slot, enum userns_field field, unsigned inside,
                       unsigned parent, unsigned count)
{
    if (!userns_can_write(slot)) return -1;
    struct user_namespace *ns = &user_spaces[credentials[slot].ns];
    if (field == NS_SETGROUPS) {
        if (!inside) return ns->deny_groups ? -1 : 0;
        if (ns->inside[1] != UINT32_MAX) return -1;
        ns->deny_groups = 1;
        return 0;
    }
    unsigned group = field == NS_GID_MAP;
    if (inside == UINT32_MAX || parent == UINT32_MAX || !count) return -22;
    if (!group && !parent && !ns->parent_setfcap) return -1;
    if (parent != ns->outside[group] || count != 1 || ns->inside[group] != UINT32_MAX ||
        (group && !ns->deny_groups)) return -1;
    ns->inside[group] = inside;
    return 0;
}

void process_userns_exec(void)
{
    struct ns_cred *c = &credentials[active];
    if (!c->ns) return;
    /* Linux security/commoncap.c, reduced to files without setid bits
       or file capabilities. Unmapped and non-root IDs lose capabilities.
       no_new_privs and the bounding set constrain local root on exec. */
    word next = process_id_matches(0, 0) ? c->bounding : 0;
    if (protection[active].no_new_privs) next &= c->permitted;
    c->effective = c->permitted = next;
}
