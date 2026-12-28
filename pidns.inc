/* SPDX-License-Identifier: GPL-2.0-only */
/* PID namespaces. Linux semantics from kernel/pid.c:pid_nr_ns,
 * kernel/pid_namespace.c:zap_pid_ns_processes and pid_namespaces(7).
 * Slots and kernel IDs remain global. PID 1 is local to each namespace.
 * Every other visible task keeps its collision-free kernel number. */
enum { CLONE_NEWPID = 0x20000000 };
struct pid_space { unsigned parent, depth, serial; };
/* The namespace occupies its init leader's slot. The leader outlives
 * every member, including all nested init processes and their threads.
 * A recycled slot always gets a fresh nsfs inode. */
static struct pid_space pid_spaces[SLOTS];
static unsigned pid_ns[SLOTS];

static int pid_inside(unsigned ns, unsigned ancestor)
{
    while (ns && ns != ancestor) ns = pid_spaces[ns].parent;
    return ns == ancestor;
}

static int pid_view(unsigned ns, unsigned slot)
{
    if (!ns) return tasks[slot].pid;
    if (slot == ns) return 1;
    if (!pid_inside(pid_ns[slot], ns)) return 0;
    return tasks[slot].pid;
}

/* NSpid and NStgid in proc_pid_status(5). Our /proc view is relative
   to the reader. Fill the fields from the innermost namespace back to
   the reader's, never disclose a number from an invisible ancestor. */
unsigned process_ns_pids(unsigned slot, unsigned ids[PID_MAX_DEPTH + 1])
{
    unsigned viewer = pid_ns[active];
    if (slot >= task_end || tasks[slot].state == FREE || !pid_inside(pid_ns[slot], viewer))
        return 0;
    unsigned ns = pid_ns[slot];
    unsigned count = 1 + pid_spaces[ns].depth - pid_spaces[viewer].depth;
    for (unsigned i = count; i; --i) {
        ids[i-1] = pid_view(ns, slot);
        ns = pid_spaces[ns].parent;
    }
    return count;
}

unsigned process_pid_serial(unsigned slot)
{
    return pid_spaces[pid_ns[slot]].serial;
}

int process_pid_for(unsigned viewer, int pid)
{
    unsigned ns = pid_ns[viewer];
    if (!ns || pid <= 0) return pid;
    if (tasks[ns].pid == pid) return 1;
    if (pid == current.pid || pid == owner.pid)
        return pid_inside(pid_ns[active], ns) ? pid : 0;
    for (unsigned i = 1; i < task_end; ++i)
        if (tasks[i].state != FREE && tasks[i].pid == pid) return pid_view(ns, i);
    return 0;
}

int process_local_pid(int pid)
{
    return process_pid_for(active, pid);
}

/* Never map an invisible numeric ID to zero. Several syscalls interpret
   zero as "self", and negative IDs can mean a whole process group. */
int process_global_pid(int pid)
{
    unsigned ns = pid_ns[active];
    if (!ns || pid <= 0) return pid;
    if (pid == 1) return tasks[ns].pid;
    return process_local_pid(pid) == pid ? pid : -3;
}

static int prepare_pidns(word flags)
{
    if (!(flags & CLONE_NEWPID)) return 0;
    if (!(flags & CLONE_NEWUSER) && !local_admin()) return -1;
    if (pid_spaces[pid_ns[active]].depth >= PID_MAX_DEPTH ||
        next_ns_ino >= UINT32_MAX - 3) return -28;
    return 0;
}

static void install_pidns(unsigned slot)
{
    unsigned parent = pid_ns[active];
    pid_spaces[slot] = (struct pid_space){parent, pid_spaces[parent].depth + 1, next_ns_ino++};
    pid_ns[slot] = slot;
}
