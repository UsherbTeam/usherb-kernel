/* SPDX-License-Identifier: GPL-2.0-only */
/* Single-level unprivileged user namespaces. Adapted from Linux v6.12
 * kernel/user_namespace.c (set_cred_user_ns, new_idmap_permitted and
 * proc_setgroups_write) and include/uapi/linux/{sched,capability}.h.
 * Device, signal, VFS and process authorization uses the immutable kernel
 * credential. Only the ID reported to a user is mapped. */
enum {
    CLONE_NEWUSER = 0x10000000, CAP_SETPCAP = 8, CAP_SYS_ADMIN = 21,
    CAP_LAST_CAP = 40, OVERFLOW_ID = 65534
};
#define NS_FULL_CAPS ((1UL << (CAP_LAST_CAP + 1)) - 1)

struct user_namespace {
    word serial, creator;
    uint32_t inside[2]; /* UID, GID. Each maps exactly one kernel ID. */
    unsigned deny_groups;
};
struct ns_cred {
    word group_serial;
    unsigned ns;
    word effective, permitted, inheritable, bounding;
};
static struct user_namespace user_spaces[SLOTS];
static struct ns_cred credentials[SLOTS];
static word identity_serial;
/* Never recycle nsfs inodes while namespace handles may still exist.
   Linux v6.12 reserves 0xEFFFFFFD for the initial user namespace. */
static unsigned next_userns_ino = 0xf0000000U;

static void inherit_identity(unsigned slot, unsigned leader)
{
    credentials[slot] = credentials[active];
    if (slot == leader) credentials[slot].group_serial = ++identity_serial;
}

/* A slot is pinned by every task referring to it, including an exited
 * leader or unreaped zombie. Proc fds retain only serial numbers. Scan
 * only on namespace creation, while the single CPU cannot switch tasks. */
static int unused_namespace(void)
{
    if (process_uid() != DESKTOP_UID) return -1;
    if (credentials[active].ns || next_userns_ino == UINT32_MAX) return -28;
    unsigned char used[SLOTS] = {0};
    for (unsigned i = 0; i < task_end; ++i)
        if (tasks[i].state != FREE) used[credentials[i].ns] = 1;
    for (unsigned i = 1; i < SLOTS; ++i)
        if (!used[i]) return (int)i;
    return -28;
}

static void install_namespace(unsigned slot, unsigned ns)
{
    user_spaces[ns] = (struct user_namespace){
        .serial = next_userns_ino++, .creator = credentials[active].group_serial,
        .inside = {UINT32_MAX, UINT32_MAX}
    };
    credentials[slot] = (struct ns_cred){
        .group_serial = credentials[slot].group_serial, .ns = ns,
        .permitted = NS_FULL_CAPS, .effective = NS_FULL_CAPS, .bounding = NS_FULL_CAPS
    };
    protection[slot].signal = 0;
}

static long unshare_userns(word flags)
{
    if (!flags) return 0;
    /* As in Linux v6.12 kernel/fork.c, CLONE_NEWUSER implies a private
       thread group and fs_struct. Here the leader owns its private cwd. */
    if (flags != CLONE_NEWUSER || active != current.leader ||
        has_siblings() || !runtime_private_vm()) return -22;
    int ns = unused_namespace();
    if (ns < 0) return ns;
    install_namespace(active, ns);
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
    if (!ns || process_uid() != DESKTOP_UID ||
        tasks[slot].state == FREE || tasks[slot].state == ZOMBIE) return 0;
    if (tasks[slot].leader != current.leader && !runtime_dumpable(tasks[slot].leader))
        return 0;
    if (caller->ns == ns) return !!(caller->effective & (1UL << CAP_SYS_ADMIN));
    /* Only the creating process in the parent namespace. A reused PID
       or unrelated task with the same global UID is insufficient. */
    return !caller->ns && caller->group_serial == user_spaces[ns].creator;
}

unsigned userns_read_field(unsigned slot, enum userns_field field)
{
    const struct user_namespace *ns = &user_spaces[credentials[slot].ns];
    return field == NS_SETGROUPS ? ns->deny_groups : ns->inside[field == NS_GID_MAP];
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
    if (parent != DESKTOP_UID || count != 1 || ns->inside[group] != UINT32_MAX ||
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
