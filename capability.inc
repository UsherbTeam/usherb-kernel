/* SPDX-License-Identifier: GPL-2.0-only */
/* Adapted from Linux v6.8 kernel/capability.c (cap_validate_magic,
 * capget, capset) and the layouts in include/uapi/linux/capability.h.
 * Copyright (C) 1997 Andrew Main <zefram@fysh.org>
 * Integrated by Andrew G. Morgan, cleanup by Robert M. Love.
 *
 * The desktop session permanently drops all global privileges. Namespace
 * capabilities apply only to local maps, credentials and owned mount trees.
 * The privileged system session does not implement Linux capability sets.
 * It must never be told that it has successfully dropped its privileges. */
struct cap_header { uint32_t version; int32_t pid; };
struct cap_data { uint32_t effective, permitted, inheritable; };
_Static_assert(sizeof(struct cap_header) == 8 && sizeof(struct cap_data) == 12,
               "capability ABI common to i386 and x86-64");

static long cap_sets(int set, word addr, word data)
{
    struct cap_header header;
    if (!user_ok(addr, 4)) return -14;
    memcpy(&header.version, (const void *)addr, 4);
    unsigned count;
    switch (header.version) {
    case 0x19980330: count = 1; break;
    case 0x20071026:
    case 0x20080522: count = 2; break;
    default:
        if (!user_writable(addr, 4)) return -14;
        header.version = 0x20080522;
        memcpy((void *)addr, &header.version, 4);
        return !set && !data ? 0 : -22;
    }
    if (!set && !data) return 0;
    if (!user_ok(addr, sizeof header)) return -14;
    memcpy(&header, (const void *)addr, sizeof header);
    unsigned bytes = count * sizeof(struct cap_data);
    if (set) {
        if (header.pid && header.pid != process_local_pid(process_tid())) return -1;
        if (!user_ok(data, bytes)) return -14;
        if (process_uid() != DESKTOP_UID) return -1;
        struct cap_data sets[2] = {0};
        memcpy(sets, (const void *)data, bytes);
        /* Adapt Linux v6.12 security/commoncap.c:cap_capset. A task may
           lower its permitted set. Effective bits must stay within it. */
        struct ns_cred *cred = &credentials[active];
        word effective = sets[0].effective | ((word)sets[1].effective << 32);
        word permitted = sets[0].permitted | ((word)sets[1].permitted << 32);
        word inheritable = sets[0].inheritable | ((word)sets[1].inheritable << 32);
        word added = inheritable & ~cred->inheritable;
        if ((permitted & ~cred->permitted) || (effective & ~permitted) ||
            (added & ~cred->bounding) ||
            (!(cred->effective & (1UL << CAP_SETPCAP)) && (added & ~cred->permitted)))
            return -1;
        cred->permitted = permitted;
        cred->effective = effective;
        cred->inheritable = inheritable;
        return 0;
    }
    if (header.pid < 0) return -22;
    unsigned slot = active;
    if (header.pid) {
        header.pid = process_global_pid(header.pid);
        if (header.pid < 0) return -3;
        slot = 0;
        while (slot < task_end && (tasks[slot].state == FREE || tasks[slot].pid != header.pid))
            ++slot;
        if (slot == task_end) return -3;
    }
    if (process_uid_at(slot) != DESKTOP_UID || !process_permits(slot)) return -1;
    if (!user_writable(data, bytes)) return -14;
    const struct ns_cred *cred = &credentials[slot];
    struct cap_data sets[2];
    for (unsigned i = 0; i < count; ++i)
        sets[i] = (struct cap_data){cred->effective >> (32 * i), cred->permitted >> (32 * i),
                                  cred->inheritable >> (32 * i)};
    memcpy((void *)data, sets, bytes);
    return 0;
}

/* PR_CAPBSET_READ and PR_CAPBSET_DROP. The initial desktop bounding set
 * stays empty. In a user namespace only CAP_SETPCAP can drop a bit. */
static long cap_bound(unsigned operation, word bit)
{
    if (process_uid() != DESKTOP_UID) return -1;
    struct ns_cred *cred = &credentials[active];
    if (operation == 24 && !(cred->effective & (1UL << CAP_SETPCAP))) return -1;
    if (bit > CAP_LAST_CAP) return -22;
    if (operation == 23) return !!(cred->bounding & (1UL << bit));
    cred->bounding &= ~(1UL << bit);
    return 0;
}

static long desktop_prctl(unsigned op, word b, word c, word d, word e)
{
    if (op == 21) return sc_head[active] ? 2 : 0; /* PR_GET_SECCOMP */
    if (op == 22) return b == 2 ? sc_install(0, c, runtime_is_compat()) : -22;
    if (op == 3) return runtime_dumpable(current.leader); /* PR_GET_DUMPABLE */
    if (op == 4) { /* PR_SET_DUMPABLE, Linux kernel/sys.c */
        if (b > 1) return -22;
        runtime_set_dumpable(b);
        return 0;
    }
    if (op == 36) { /* PR_SET_CHILD_SUBREAPER */
        protection[current.leader].subreaper = !!b;
        return 0;
    }
    if (op == 37) { /* PR_GET_CHILD_SUBREAPER, int on both ABIs */
        if (!user_writable(b, sizeof(int))) return -14;
        int value = protection[current.leader].subreaper;
        memcpy((void *)b, &value, sizeof value);
        return 0;
    }
    /* No exec path raises the caller's credentials. The monotonic bit
     * is equally available before and after the desktop UID handoff. */
    if (op == 38) { /* PR_SET_NO_NEW_PRIVS */
        if (b != 1 || c || d || e) return -22;
        protection[active].no_new_privs = 1;
        return 0;
    }
    if (op == 39) { /* PR_GET_NO_NEW_PRIVS */
        if (b || c || d || e) return -22;
        return protection[active].no_new_privs;
    }
    if (op == 23 || op == 24) return cap_bound(op, b);
    if (process_uid() != DESKTOP_UID)
        return vfs_call(157, op, b, c, d, e, 0);
    switch (op) {
    case 1: /* PR_SET_PDEATHSIG */
        if (b > 64) return -22;
        if (b != 0 && b != 9 && b != 15) return -38;
        if (active != current.leader) return -38;
        protection[active].signal = b;
        return 0;
    case 2: { /* PR_GET_PDEATHSIG */
        if (!user_writable(b, sizeof(int))) return -14;
        int signal = protection[active].signal;
        memcpy((void *)b, &signal, sizeof signal);
        return 0;
    }
    default:
        return vfs_call(157, op, b, c, d, e, 0);
    }
}
