/* SPDX-License-Identifier: GPL-2.0-only */
/* Single CPU. Preempt only on a user timer frame. Blocking kernel calls
 * suspend a saved syscall, never a kernel stack or a borrowed user pointer. */
#include <stdint.h>
#include "arch.h"
#ifdef USHERB_INSTALLER
#include "ide.h"
#endif
#include "display.h"
#include "packages.h"
#include "online.h"
#include "net.h"
#include "kernel.h"
#include "runtime.h"
#include "rtl8139.h"
#include "vfs.h"
#include "string.h"

#define MIB (1024UL * 1024)
#define TOOLS (182 * MIB)
#define TOOL_ARG (TOOLS + 0x10000)
#define TOOL_TOP (183 * MIB)
#ifdef NATIVE_DESKTOP
#include "home.h"
#define MAX_ARGS 192
#else
#define MAX_ARGS 64
#endif
#define SLOTS RUNTIME_SLOTS
#define BLOCKED VFS_RETRY
#define FOREVER (~0UL)

typedef unsigned long word;
/* A leader that exits before its workers keeps ownership of the process
   resources. It cannot run again, nor be reaped until the last thread exits. */
enum state { FREE, RUN, RETRY, SLEEP, FUTEX, VFORK, LINGER_WAIT, LEADER_EXITED, ZOMBIE };
struct task {
    struct regs frame;
    unsigned char fx[512] __attribute__((aligned(16)));
    char path[512];
    int pid, group, status, execed, stopped, changed, fatal;
    unsigned parent, held, leader;
    enum state state;
    word start, timeout, key, wait_file;
    unsigned mask;
    int timed;
};

_Static_assert(SLOTS == VFS_SLOTS, "one file table per address space");
#ifdef NATIVE_DESKTOP
/* boot.S clears this supervisor-only region. The lower 512 KiB at
   504 MiB hold the task table followed by i386 TLS (tls32.inc).
   runtime.c owns [504.5,505) MiB for protected signal return frames. */
#define TASK_BASE (504UL * MIB)
#define TASK_BYTES (SLOTS * sizeof(struct task))
#define tasks ((struct task *)TASK_BASE)
_Static_assert(sizeof(struct task) == 1280, "scheduler snapshot stride");
#ifdef NATIVE_DIAGNOSTICS
_Static_assert(SLOTS == 384 && __builtin_offsetof(struct task, pid) == 1184 &&
               __builtin_offsetof(struct task, state) == 1224 &&
               LINGER_WAIT == 6 && LEADER_EXITED == 7 && ZOMBIE == 8,
               "update tests/native.py scheduler snapshot layout");
#endif
_Static_assert(TASK_BYTES <= MIB / 2, "task reserve");
void process_init(void)
{
    tasks[0].pid = 1;
    tasks[0].state = RUN;
    strcpy(tasks[0].path, INIT_PATH);
}
#else
static struct task tasks[SLOTS] = {
    [0] = { .pid = 1, .path = INIT_PATH, .state = RUN }
};
#endif
static unsigned active;
/* One past the last potentially occupied slot. All fork and clone paths
 * enter start_child. Shrink lazily in schedule, keeping zombies and exited
 * leaders until reaped. Leave the slot numbering and task ABI unchanged. */
static unsigned task_end = 1;
#define current (tasks[active])
#define owner (tasks[current.leader])
#define executable (owner.path)
#ifdef NATIVE_DESKTOP
#include "tls32.inc"
/* Only leaders own credentials. Keep the assembly-visible task stride fixed.
 * A slot retains the ID through waitid and is overwritten on every reuse. */
static unsigned char desktop_user[SLOTS], shared_fs[SLOTS];
/* Kept outside the assembly-visible task records. The creating thread,
 * not necessarily its leader, owns PR_SET_PDEATHSIG notification. */
static struct { int creator; unsigned char signal, no_new_privs, subreaper; } protection[SLOTS];
int process_uid_at(unsigned slot)
{
    return desktop_user[tasks[slot].leader] ? DESKTOP_UID : 0;
}
int process_uid(void) { return process_uid_at(active); }
enum { DESKTOP_APP = 1, PRIVATE_APP, LOCAL_CONSOLE, STEAM_APP, PRIVATE_STEAM, PRIVATE_GAME };
static int domain_at(unsigned i)
{
    unsigned kind = desktop_user[tasks[i].leader];
    return kind == PRIVATE_GAME ? DOMAIN_GAME : kind >= STEAM_APP ? DOMAIN_STEAM : DOMAIN_USER;
}
int process_domain(void) { return domain_at(active); }
int process_private_tmp(void)
{
    unsigned kind = desktop_user[current.leader];
    return kind == PRIVATE_APP || kind == PRIVATE_STEAM || kind == PRIVATE_GAME;
}
int process_console_user(void) { return desktop_user[current.leader] == LOCAL_CONSOLE; }

/* UID 1000 is shared for Linux/NSS compatibility. Neither a mapped root
   nor an ordinary app can control the seat or an unrelated Steam client. */
int process_peer(unsigned slot)
{
    return process_uid_at(slot) == process_uid() && domain_at(slot) == process_domain() &&
           (desktop_user[tasks[slot].leader] == LOCAL_CONSOLE) == process_console_user();
}
int process_permits(unsigned slot)
{
    if (!process_uid()) return 1;
    return process_peer(slot) || (process_console_user() && process_uid_at(slot) == DESKTOP_UID);
}
#endif
static int next_pid = 2, restarting;
extern const unsigned char _binary_applets_bin_start[], _binary_applets_bin_end[];

static int live(unsigned s)
{
    return tasks[s].state != FREE && tasks[s].state != ZOMBIE &&
           tasks[s].state != LEADER_EXITED;
}

static int group_live(unsigned slot)
{
    return tasks[slot].leader == slot &&
           (live(slot) || tasks[slot].state == LEADER_EXITED);
}

static int has_siblings(void)
{
    for (unsigned i = 0; i < task_end; ++i)
        if (i != active && live(i) && tasks[i].leader == current.leader) return 1;
    return 0;
}

#ifdef NATIVE_DESKTOP
#include "userns.inc"
#include "pidns.inc"
#include "priority.inc"
#include "seccomp.inc"

/* There can be only one live game domain, including disowned children.
   Set its storage key only on successful entry. In particular, killing a
   sender or revoking a request must never retarget an existing game's I/O. */
static unsigned game_storage;
unsigned process_game_app(void)
{
    return process_game() ? game_storage : 0;
}

static long enter_profile(int surface, int input, int console, int domain, unsigned app,
                          int transfer_fd)
{
    /* A vfork child still sees its parent's VM until the first exec. A
     * session may not keep privileged children, shared pages or open files. */
    /* A console session may drop its device rights through the same
       sanitized handoff. No non-root caller may acquire them. */
    if (!active || process_mntns()) return -1;
    if (domain == DOMAIN_GAME && surface == -1 && transfer_fd < 0) {
        if (!process_steam() || !process_private_tmp()) return -1;
    } else if (process_uid() && (console || !process_console_user())) return -1;
    if (active != current.leader || has_siblings() || !runtime_private_vm()) return -16;
    for (unsigned i = 1; i < SLOTS; ++i)
        if (tasks[i].state != FREE && tasks[i].leader == i && tasks[i].parent == active)
            return -16;
    if (domain) {
        /* Do not transfer a namespace owner's authority or race a second
           updater against the same persistent profile. Live orphans count. */
        if (credentials[active].ns || pid_ns[active] || process_netns()) return -1;
        for (unsigned i = 1; i < task_end; ++i)
            if (group_live(i) && domain_at(i) == domain) return -16;
    }
    /* All groups of this profile are gone. Never release a live external pin. */
    if (domain && vfs_clear_profile_ipc(domain) < 0) return -16;
    int rc = vfs_enter_desktop(surface, input, console, domain, app, transfer_fd);
    if (rc < 0) return rc;
    if (domain == DOMAIN_GAME) game_storage = app;
    runtime_unmap_shared();
    if (!process_uid() || domain) runtime_set_dumpable(0);
    desktop_user[active] = domain == DOMAIN_GAME ? PRIVATE_GAME : domain == DOMAIN_STEAM ?
                           STEAM_APP : console ? LOCAL_CONSOLE : DESKTOP_APP;
    protection[active].signal = 0;
    runtime_call(95, 0077, 0, 0, 0, 0, 0);
    return 0;
}
static long enter_desktop(int surface, int input, int console, int domain, unsigned app)
{
    return enter_profile(surface, input, console, domain, app, -1);
}
#include "play.inc"
#endif

static char task_state(const struct task *t)
{
    if (t->state == ZOMBIE) return 'Z';
    if (tasks[t->leader].stopped) return 'T';
    return t->state == RUN ? 'R' : 'S';
}

int process_id(void) { return owner.pid; }
int process_tid(void) { return current.pid; }
unsigned process_slot(void) { return active; }
int process_parent_id(void) { return current.leader ? process_local_pid(tasks[owner.parent].pid) : 0; }
const char *process_path(void) { return executable; }
const char *process_init_path(void) { return tasks[0].path; }
int process_wants_reboot(void) { return restarting; }

/* /proc lists each process once. /proc/PID/task enumerates live threads. */
int process_query(unsigned slot, int *ppid, char *state, const char **path)
{
    if (slot >= SLOTS || tasks[slot].state == FREE || tasks[slot].leader != slot) return 0;
    const struct task *t = &tasks[slot];
    *ppid = slot ? process_local_pid(tasks[t->parent].pid) : 0;
    *state = task_state(t);
    *path = t->path;
#ifdef NATIVE_DESKTOP
    return pid_view(pid_ns[active], slot);
#else
    return t->pid;
#endif
}

int process_thread(unsigned slot, int *tgid, char *state)
{
    if (slot >= SLOTS || !live(slot)) return 0;
    const struct task *t = &tasks[slot];
    *state = task_state(t);
#ifdef NATIVE_DESKTOP
    *tgid = pid_view(pid_ns[active], t->leader);
    return pid_view(pid_ns[active], slot);
#else
    *tgid = tasks[t->leader].pid;
    return t->pid;
#endif
}

#ifdef NATIVE_DESKTOP
/* Invalidation on rename must include tasks invisible to the caller. */
const char *process_exec_path_at(unsigned i)
{
    if (i >= task_end || !group_live(i)) return NULL;
    return tasks[i].path;
}
#endif

int process_child(int pid)
{
    for (unsigned i = 1; i < SLOTS; ++i)
        if (group_live(i) && tasks[i].parent == current.leader && tasks[i].pid == pid)
            return tasks[i].execed ? -13 : 1;
    return 0;
}

static int new_pid(void)
{
    for (;;) {
        int candidate = next_pid++;
        if (next_pid > 32767) next_pid = 2;
        unsigned i;
        for (i = 0; i < SLOTS; ++i)
            if (tasks[i].state != FREE && tasks[i].pid == candidate) break;
        if (i == SLOTS) return candidate;
    }
}

static void save_fx(struct task *t)
{
    __asm__ volatile ("fxsave64 %0" : "=m"(t->fx));
}

static unsigned free_slot(void)
{
    unsigned slot;
    for (slot = 1; slot < SLOTS && tasks[slot].state != FREE; ++slot) {}
    return slot;
}

static struct task *start_child(unsigned slot, unsigned leader, int id, const struct regs *r)
{
    struct task *t = &tasks[slot];
    memset(t, 0, sizeof *t);
    t->pid = id;
    if (slot >= task_end) task_end = slot + 1;
    t->leader = leader;
    t->state = RUN;
    t->frame = *r;
    t->frame.rax = 0;
#ifdef NATIVE_DESKTOP
    slices[slot] = (struct slice){ .nice = slices[active].nice };
    compat[slot] = compat[active];
    desktop_user[slot] = desktop_user[current.leader];
    inherit_identity(slot, leader);
    pid_ns[slot] = pid_ns[active];
    shared_fs[slot] = 0;
    protection[slot].creator = slot == leader ? current.pid : protection[current.leader].creator;
    protection[slot].signal = 0;
    /* This prctl flag belongs to the thread group. Fork starts with it
       clear, clone threads use the leader, and exec leaves it intact. */
    protection[slot].subreaper = 0;
    protection[slot].no_new_privs = protection[active].no_new_privs;
    sc_head[slot] = sc_head[active];
#endif
    save_fx(t);
    return t;
}

static long fork_child(struct regs *r, word set_tid, word clear_tid, int wait_exec,
                       word child_sp)
{
#ifdef NATIVE_DESKTOP
    /* Only the calling thread sleeps. Its siblings can keep using the
       original VM while the child runs with private process/FD state. */
    int share_vm = wait_exec;
    if (child_sp && (child_sp < 8 || !user_writable(child_sp - 8, 8))) return -14;
#else
    int share_vm = 0;
    if (active != current.leader || has_siblings()) return -11;
#endif
    unsigned slot = free_slot();
    if (slot == SLOTS) return -11;
    int id = new_pid();
    int rc = runtime_fork(slot, id, clear_tid, share_vm);
    if (rc < 0) return rc;
    vfs_fork(slot);
    struct task *t = start_child(slot, slot, id, r);
    t->parent = current.leader;
    if (child_sp) t->frame.rsp = child_sp;
    strcpy(t->path, executable);
    if (set_tid) {
        runtime_switch(slot);
        memcpy((void *)set_tid, &id, sizeof id);
        runtime_switch(active);
    }
    if (wait_exec) {
        current.state = VFORK;
        current.held = slot;
    }
    return id;
}

#ifdef NATIVE_DESKTOP
static long clone_userns(struct regs *r, word flags, word stack,
                         word parent_tid, word child_tid)
{
    const word parent_set = 0x100000, clear = 0x200000, set = 0x1000000;
    /* Only separate processes with their own VM, files and fs context.
       Reject CLONE_FS, CLONE_THREAD and unsupported namespace requests. */
    word requested = flags & (CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET);
    if (!requested || (flags & ~(parent_set | set | clear)) != (requested | 17)) return -22;
    if ((flags & parent_set) && !user_writable(parent_tid, sizeof(int))) return -14;
    if ((flags & (set | clear)) && !user_writable(child_tid, sizeof(int))) return -14;
    unsigned slot = free_slot();
    if (slot == SLOTS) return -11;
    struct new_namespaces pending;
    int rc = prepare_pidns(requested);
    if (rc < 0) return rc;
    rc = prepare_namespaces(requested & ~(word)CLONE_NEWPID, &pending);
    if (rc < 0) return rc;
    /* fork_child uses the same free slot. Kernel execution cannot switch
       before the private child's identity and optional TID are committed. */
    long result = fork_child(r, (flags & set) ? child_tid : 0,
                            (flags & clear) ? child_tid : 0, 0, stack);
    if (result < 0) {
        if (pending.mnt) vfs_mount_destroy(pending.mnt);
        return result;
    }
    install_namespaces(slot, &pending);
    if (requested & CLONE_NEWPID) {
        install_pidns(slot);
        if (flags & set) {
            const int one = 1;
            runtime_switch(slot);
            memcpy((void *)child_tid, &one, sizeof one);
            runtime_switch(active);
        }
    }
    int pid = result;
    if (flags & parent_set) memcpy((void *)parent_tid, &pid, sizeof pid);
    return result;
}
#endif

/* Linux x86-64 clone(flags, child_sp, parent_tid, child_tid, tls).
   For CLONE_THREAD support the coherent pthread sharing model. A thread
   consumes one scheduler slot but no private memory image or file table. */
static long clone_thread(const struct regs *r, word flags, word stack,
                         word parent_tid, word child_tid, word tls)
{
    enum {
        VM = 0x100, FS = 0x200, FILES = 0x400, SIGHAND = 0x800,
        THREAD = 0x10000, SYSVSEM = 0x40000, SETTLS = 0x80000,
        PARENT_SETTID = 0x100000, CHILD_CLEARTID = 0x200000, CHILD_SETTID = 0x1000000
    };
    const word required = VM | FS | FILES | SIGHAND | THREAD;
    const word supported = required | SYSVSEM | SETTLS | PARENT_SETTID |
                           CHILD_CLEARTID | CHILD_SETTID;
    if ((flags & required) != required || (flags & ~supported) || !stack) return -22;
    if (stack < 8 || !user_writable(stack - 8, 8)) return -14;
    if ((flags & SETTLS) && tls && !user_ok(tls, 1)) return -14;
    if ((flags & PARENT_SETTID) && !user_writable(parent_tid, sizeof(int))) return -14;
    if ((flags & (CHILD_SETTID | CHILD_CLEARTID)) &&
        !user_writable(child_tid, sizeof(int))) return -14;
    unsigned slot = free_slot();
    if (slot == SLOTS) return -11;

    int tid = new_pid();
    runtime_clone_thread(slot, tid, (flags & SETTLS) ? tls : ~0UL,
                         (flags & CHILD_CLEARTID) ? child_tid : 0);
    struct task *t = start_child(slot, current.leader, tid, r);
    t->frame.rsp = stack;
    vfs_thread(slot);
    if (flags & PARENT_SETTID) memcpy((void *)parent_tid, &tid, sizeof tid);
    if (flags & CHILD_SETTID) memcpy((void *)child_tid, &tid, sizeof tid);
    return tid;
}

static void activate(unsigned slot)
{
    if (slot == active) return;
    runtime_switch(slot);
    vfs_switch(tasks[slot].leader);
    active = slot;
}

#ifdef NATIVE_DESKTOP
/* Both waitid and the handler see the same Linux siginfo child status.
   The kernel's wait4 record uses the conventional encoded wait status. */
static struct child_info child_info(unsigned slot, int status)
{
    struct child_info info = { .signo = 17, .pid = tasks[slot].pid, .uid = process_uid_at(slot) };
    if (status == 0xffff) {
        info.code = 6; /* CLD_CONTINUED */
        info.status = 18;
    } else if ((status & 255) == 127) {
        info.code = 5; /* CLD_STOPPED */
        info.status = status >> 8;
    } else if (status & 127) {
        info.code = (status & 128) ? 3 : 2; /* CLD_DUMPED / CLD_KILLED */
        info.status = status & 127;
    } else {
        info.code = 1; /* CLD_EXITED */
        info.status = status >> 8;
    }
    return info;
}

#ifdef NATIVE_DIAGNOSTICS
static void diagnostic(unsigned pid, unsigned nr, long status, unsigned option);
#ifdef NATIVE_DESKTOP
static void send_recent_calls(unsigned event);
static void record_shutdown(void);
#endif
#endif
static long send_signal(int target, unsigned sig);

static void parent_exiting(unsigned group, int tid)
{
    /* A particular thread can go away while its thread group is still
       alive. As with reparenting to a subreaper, PDEATHSIG can fire
       again when the new parent thread also exits. During exec the
       surviving group leader is always the new parent. */
    int survivor = 0;
    if (tid) {
        if (live(group) && tasks[group].pid != tid) survivor = tasks[group].pid;
        else for (unsigned i = 1; i < task_end; ++i)
            if (live(i) && tasks[i].leader == group && tasks[i].pid != tid) {
                survivor = tasks[i].pid;
                break;
            }
    }
    for (unsigned i = 1; i < task_end; ++i) {
        if (!group_live(i) || tasks[i].parent != group || !protection[i].creator ||
            (tid && protection[i].creator != tid)) continue;
        protection[i].creator = survivor;
        unsigned sig = protection[i].signal;
        if (sig) send_signal(tasks[i].pid, sig);
    }
}

/* The supported CLONE_FS combination suspends a single-threaded
 * parent. Publish the shared cwd, umask and root just before waking it.
 * A killed or recycled parent slot must never receive this state. */
static void publish_fs(void)
{
    if (!shared_fs[current.leader]) return;
    shared_fs[current.leader] = 0;
    unsigned parent = owner.parent;
    if (tasks[parent].state == VFORK && tasks[parent].held == current.leader) {
        vfs_copy_fs(parent);
        runtime_share_umask(parent);
    }
}

#ifdef NATIVE_DIAGNOSTICS
static unsigned inspector_pid[SLOTS];
#endif

/* Like de_thread() in Linux fs/exec.c. The new image passed all checks,
 * but the old user mappings are still installed. No task can run during
 * commit. Cancel the workers' blocked calls and run their per-thread
 * teardown against the old VM. Shared descriptors and the waitable
 * process remain owned by the caller, which must be the group leader. */
void process_exec_commit(void)
{
    publish_fs();
#ifdef NATIVE_DIAGNOSTICS
    /* Fixed numeric classes only. Never log argv, environment or paths. */
    const char *name = executable;
    for (const char *q = name; *q; ++q) if (*q == '/') name = q + 1;
    inspector_pid[active] = !strcmp(name, "lsof") ? (unsigned)current.pid : 0;
    static const char *const classes[] = {
        "steam", "srt-bwrap", "pv-adverb", "pressure-vessel-wrap", "steamwebhelper",
        "steam-runtime-launcher-service", "ldconfig", "x86_64-linux-gnu-srt-launcher-service",
        "x86_64-linux-gnu-exec", "srt-client-container", "srt-logger", "bash",
        "steamsysinfo", "steam_monitor", "dirname", "steam-window",
        "x86_64-linux-gnu-detect-lib", "x86_64-linux-gnu-detect-platform",
        "steam-runtime-launch-client", "pv-locale-gen", "lsof"
    };
    for (unsigned i = 0; i < sizeof classes / sizeof classes[0]; ++i)
        if (!strcmp(name, classes[i])) diagnostic(current.pid, 0x7ff7, 0, i + 1);
    /* The two Valve probes share a basename. Record the installed variant
       only after successful exec, never the Home path or query output. */
    if (!strcmp(name, "vulkandriverquery") && name - executable >= 12) {
        if (!strncmp(name - 12, "ubuntu12_32/", 12)) diagnostic(current.pid, 0x7ff7, 0, 22);
        if (!strncmp(name - 12, "ubuntu12_64/", 12)) diagnostic(current.pid, 0x7ff7, 0, 23);
    }
#endif
    for (unsigned i = 1; i < task_end; ++i) {
        if (i == active || !live(i) || tasks[i].leader != active) continue;
        parent_exiting(active, tasks[i].pid);
        vfs_release_send(i);
        runtime_switch(i);
        runtime_thread_exit();
        runtime_switch(active);
        tasks[i].state = FREE;
    }
}

static void notify_parent(const struct task *t)
{
    struct child_info info = child_info((unsigned)(t - tasks), t->status);
    runtime_queue_child(t->parent, &info);
}

/* Linux child subreapers, as used by Steam Runtime's process manager.
   The ancestor chain stops at the local init. It uses group leaders
   even when the last thread alive is not itself the leader. */
static unsigned adoption_parent(unsigned dying, int *tid)
{
    for (unsigned p = tasks[dying].parent; p && group_live(p); p = tasks[p].parent) {
        if (pid_ns[p] != pid_ns[dying]) break;
        if (!protection[p].subreaper && p != pid_ns[dying]) continue;
        if (live(p)) {
            *tid = tasks[p].pid;
            return p;
        }
        for (unsigned i = 1; i < task_end; ++i) {
            if (live(i) && tasks[i].leader == p) {
                *tid = tasks[i].pid;
                return p;
            }
        }
    }
    unsigned reaper = pid_ns[dying];
    *tid = tasks[reaper].pid;
    return reaper;
}
#endif

/* Tear down the group once, regardless of which thread called exit_group
   or faulted. Only the leader becomes waitable by the parent process. */
static void finish_group(int status, int drained)
{
    unsigned leader = current.leader;
#ifdef NATIVE_DESKTOP
#ifdef NATIVE_DIAGNOSTICS
    if (leader && !drained && status && process_mntns()) {
        if (status == (1 << 8)) record_shutdown();
        diagnostic(current.pid, 0x7f11, -(long)((status >> 8) & 255), owner.pid);
        send_recent_calls(0x7f12);
    }
    if (leader) diagnostic(owner.pid, 0x7ff6, 0, (unsigned)status);
#endif
    play_departure(leader, status);
    if (!drained) publish_fs();
    if (leader && !drained) parent_exiting(leader, 0);
#endif
    /* A group exit also cancels syscalls blocked in sibling threads. */
    for (unsigned i = 0; i < SLOTS; ++i)
        if (tasks[i].state != FREE && tasks[i].leader == leader) vfs_release_send(i);
    if (!leader) {
        runtime_unmap_shared();
        vfs_close_all();
#if defined(USHERB_INSTALLER) && defined(NATIVE_DESKTOP)
        /* The only initial program on the Native CD is the registrar.
           Its exit/fault status gates the installer's write path. */
        installer_complete(status);
#elif defined(NATIVE_DESKTOP)
        /* Recovery has no authentication. Never enter it after runit
           terminates or faults on a machine with local accounts. */
        console_write("\nPID 1 exited. Usherb halted.\n");
#else
        console_write("\nPID 1 exited. Usherb recovery console.\n");
        shell_run();
#endif
        machine_halt();
    }
#ifdef NATIVE_DESKTOP
    int parent_tid;
    unsigned reaper = adoption_parent(leader, &parent_tid);
#else
    unsigned reaper = 0;
#endif
    for (unsigned i = 1; i < task_end; ++i) {
        struct task *t = &tasks[i];
        if (t->state == FREE) continue;
        if (i != leader && t->leader == leader) t->state = FREE;
        else if (t->leader == i && t->parent == leader) {
            t->parent = reaper;
#ifdef NATIVE_DESKTOP
            if (t->state == ZOMBIE) {
                /* Its resources were already released at exit. Transfer
                   the pending wait status and report it to the new parent. */
                t->changed = 1;
                notify_parent(t);
                if (runtime_no_zombie(reaper)) t->state = FREE;
            } else {
                protection[i].creator = parent_tid;
            }
#endif
        }
    }
    owner.group = runtime_pgid();
    owner.status = status;
    owner.stopped = owner.fatal = 0;
    owner.changed = 1;
#ifdef NATIVE_DESKTOP
    if (!drained) notify_parent(&owner);
#endif
    vfs_close_all();
    runtime_drop(owner.parent);
#ifdef NATIVE_DESKTOP
    release_mount_namespace(leader);
    /* Drop any held slot before SIG_IGN or a different waiting thread can
       reap this child. A recycled PID slot must never delay vfork. */
    for (unsigned i = 0; i < SLOTS; ++i)
        if (tasks[i].state == VFORK && tasks[i].held == leader)
            tasks[i].state = RUN;
#endif
    owner.state = drained || runtime_no_zombie(owner.parent) ? FREE : ZOMBIE;
}

static void finish(int status)
{
#ifdef NATIVE_DESKTOP
    unsigned init = current.leader;
    if (init && pid_ns[init] == init) {
        /* No process in a dead PID namespace may run again. Reparent
           first, then drain all levels iteratively on this CPU. Each
           live group releases its own VM, files and mount reference.
           Only the original init's status is reported to its parent. */
        unsigned saved = active;
        for (unsigned i = 1; i < task_end; ++i) {
            if (i == init || tasks[i].leader != i || tasks[i].state == FREE ||
                !pid_inside(pid_ns[i], init)) continue;
            if (tasks[i].state == ZOMBIE) tasks[i].state = FREE;
            else tasks[i].parent = init;
        }
        for (unsigned i = 1; i < task_end; ++i) {
            if (!live(i) || tasks[i].leader == init || !pid_inside(pid_ns[i], init)) continue;
            activate(i);
            finish_group(9, 1);
        }
        activate(saved);
    }
#endif
    finish_group(status, 0);
}

static void exit_thread(int status)
{
    if (!has_siblings()) {
        finish(owner.state == LEADER_EXITED ? owner.status : status);
        return;
    }
#ifdef NATIVE_DESKTOP
    parent_exiting(current.leader, current.pid);
#endif
    vfs_release_send(active);
    runtime_thread_exit();
    if (active == current.leader) {
        current.status = status;
        current.state = LEADER_EXITED;
    } else current.state = FREE;
}

static int child_event(void)
{
    /* PID 1 uses a self-pipe for SIGCHLD. Interrupt it at most once per
     * child. An unreaped zombie must not turn every poll into EINTR. */
    if (current.leader) return 0;
    for (unsigned i = 1; i < task_end; ++i) {
        struct task *t = &tasks[i];
        if (!t->parent && t->state == ZOMBIE && t->changed) {
            t->changed = 0;
            return 1;
        }
    }
    return 0;
}

enum {
    ANY_CHILD = 0, BY_PID = 1, BY_GROUP = 2,
    NOHANG = 1, STOPPED = 2, EXITED = 4, CONTINUED = 8, NOWAIT = 0x01000000
};

/* Only leaders are waitable. A repeated WNOWAIT query must neither clear
   a stop/continue report nor release the zombie's task slot. */
static long wait_event(unsigned parent, unsigned which, int id, unsigned options,
                       int *status, unsigned *slot)
{
    int found = 0;
    for (unsigned i = 1; i < task_end; ++i) {
        struct task *t = &tasks[i];
        if (t->state == FREE || t->leader != i || t->parent != parent) continue;
        if (which == BY_PID && t->pid != id) continue;
        if (which == BY_GROUP) {
            long pgid = t->state == ZOMBIE ? t->group :
                runtime_group(i, 0);
            if (pgid != id) continue;
        }
        if (t->state == ZOMBIE) {
            if (!(options & EXITED)) continue;
            *status = t->status;
            if (!(options & NOWAIT)) t->state = FREE;
        } else {
            found = 1;
            if (!t->changed || !(options & (t->stopped ? STOPPED : CONTINUED))) continue;
            *status = t->stopped ? (t->stopped << 8) | 127 : 0xffff;
            if (!(options & NOWAIT)) t->changed = 0;
        }
        if (slot) *slot = i;
        return t->pid;
    }
    return !found ? -10 : (options & NOHANG) ? 0 : BLOCKED;
}

static long wait_child(int target, word status, unsigned options, word usage)
{
    if (options & ~(NOHANG | STOPPED | CONTINUED)) return -22;
    if ((status && !user_writable(status, 4)) ||
        (usage && !user_writable(usage, 144))) return -14;
    if (target == (-2147483647 - 1)) return -3;
    unsigned which = target == -1 ? ANY_CHILD : target > 0 ? BY_PID : BY_GROUP;
    int id = !target ? runtime_pgid() : target > 0 ? target : process_global_pid(-target);
    if (id < 0) return -10;
    int code;
    long pid = wait_event(current.leader, which, id, options | EXITED, &code, NULL);
    if (pid > 0) {
        if (status) memcpy((void *)status, &code, sizeof code);
        if (usage) memset((void *)usage, 0, 144);
    }
    return pid;
}

#ifdef NATIVE_DESKTOP
static long wait_id(unsigned which, int id, word dst, unsigned options, word usage)
{
    if (which > BY_GROUP || (which == BY_PID && id <= 0) ||
        (which == BY_GROUP && id < 0)) return -22;
    if (!(options & (EXITED | STOPPED | CONTINUED)) ||
        (options & ~(EXITED | STOPPED | CONTINUED | NOHANG | NOWAIT))) return -22;
    if ((dst && !user_writable(dst, sizeof(struct child_info))) ||
        (usage && !user_writable(usage, 144))) return -14;
    if (which == BY_GROUP) {
        id = id ? process_global_pid(id) : runtime_pgid();
        if (id < 0) return -10;
    }
    int code;
    unsigned slot = 0;
    long pid = wait_event(current.leader, which, id, options, &code, &slot);
    if (pid < 0) return pid;
    struct child_info info = {0};
    if (pid) {
        info = child_info(slot, code);
        info.uid = process_map_id(info.uid, 0);
        if (usage) memset((void *)usage, 0, 144);
    }
    if (dst) memcpy((void *)dst, &info, sizeof info);
    return 0;
}
#endif

#ifdef NATIVE_DESKTOP
/* The PTY may signal only its own foreground process group. A caught or
   blocked signal needs a user signal frame, which is not supported yet. */
int process_tty_signal(int sid, int pgrp, unsigned sig)
{
    if (sid <= 0 || pgrp <= 0 ||
        (sig != 1 && sig != 2 && sig != 3 && sig != 20 && sig != 28)) return -22;
    int seen = 0;
    for (unsigned i = 1; i < task_end; ++i) {
        struct task *t = &tasks[i];
        if (!group_live(i) || !pid_view(pid_ns[active], i) ||
            !process_permits(i) ||
            runtime_group(i, 1) != sid || runtime_group(i, 0) != pgrp) continue;
        int action = runtime_disposition(i, sig);
        if (action < 0) {
            if (!seen) seen = action;
            continue;
        }
        seen = 1;
        if (action || sig == 28) continue;
        if (sig == 20) {
            if (!t->stopped) {
                t->stopped = sig;
                t->changed = 1;
                struct child_info info = child_info(i, (sig << 8) | 127);
                runtime_queue_child(t->parent, &info);
            }
        } else if (!t->fatal) t->fatal = sig;
    }
    return seen > 0 ? 0 : (seen ? seen : -3);
}
#endif

static long send_signal(int target, unsigned sig)
{
    if (sig > 64 || (!sig && !process_uid()))
        return runtime_call(62, target, sig, 0, 0, 0, 0);
    if (target == 1) return -1; /* PID 1 owns system shutdown. */
    unsigned hits = 0;
    int failure = -3;
    for (unsigned i = 1; i < task_end; ++i) {
        struct task *t = &tasks[i];
        if (!group_live(i) || (target > 0 && t->pid != target)) continue;
#ifdef NATIVE_DESKTOP
        if (!pid_view(pid_ns[active], i)) continue;
        if (pid_ns[active] == i && sig) {
            /* PID 1 can only be forcibly stopped by an ancestor.
               kill(-1, sig) always excludes init. */
            if (target == -1) continue;
            if (sig == 9 || sig == 19 || sig == 15) { failure = -1; continue; }
        }
#endif
        if (target == -1 && current.leader == i) continue;
        if (target <= 0 && target != -1) {
            long group = runtime_group(i, 0);
            if (group != (target ? -(long)target : runtime_pgid())) continue;
        }
        if (!process_permits(i)) {
            failure = -1;
            continue;
        }
        if (!sig) return 0;
#ifdef NATIVE_DESKTOP
        /* Permission and target checks above apply equally to signalfd. */
        int queued = runtime_queue_async(i, SLOTS, sig);
        if (queued < 0) { failure = queued; continue; }
        if (queued) { ++hits; continue; }
#endif
        if (sig != 9 && sig != 19 && sig != 18 && sig != 15) return -38;
        if (sig == 15) {
            int disposition = runtime_disposition(i, sig);
            if (disposition < 0) { failure = disposition; continue; }
            if (!disposition) t->fatal = sig;
        } else if (sig == 9) t->fatal = sig;
        else if (!!t->stopped != (sig == 19)) {
            t->stopped = sig == 19 ? 19 : 0;
            t->changed = 1;
#ifdef NATIVE_DESKTOP
            struct child_info info = child_info(i, t->stopped ? (19 << 8) | 127 : 0xffff);
            runtime_queue_child(t->parent, &info);
#endif
        }
        ++hits;
    }
    return hits ? 0 : failure;
}

/* A retry must keep its original deadline across unrelated input and ticks.
 * Millisecond time is rounded down by the clock, so allow one partial tick. */
static void timer(word delay)
{
    if (current.timed) return;
    current.timed = 1;
    current.start = net_millis();
    current.timeout = delay;
}

static int expired(const struct task *t)
{
    return t->timed && t->timeout != FOREVER &&
           (!t->timeout || net_millis() - t->start > t->timeout);
}

#ifdef NATIVE_DESKTOP
long task_linger(word key, word ms)
{
    if (!inet_linger_pending(key)) return 0;
    timer(ms);
    current.key = key;
    current.state = LINGER_WAIT;
    return BLOCKED;
}

int task_socket_expired(word ms)
{
    /* A timeout is a property of the in-flight call. Changing the option
       on a duplicate must not cancel an armed deadline, or add a new one. */
    timer(ms ? ms : FOREVER);
    return expired(&current);
}
#endif

long task_sleep(word ms)
{
    if (!ms) return 0;
    timer(ms);
    current.state = SLEEP;
    return BLOCKED;
}

long task_futex_wait(word key, unsigned mask, word ms)
{
    if (!ms) return -110;
    timer(ms);
    current.key = key;
    current.mask = mask;
    current.state = FUTEX;
    return BLOCKED;
}

long task_futex_wake(word key, unsigned mask, unsigned limit)
{
    unsigned count = 0;
    for (unsigned i = 0; i < task_end && count < limit; ++i) {
        struct task *t = &tasks[i];
        if (t->state != FUTEX || t->key != key || !(t->mask & mask) || expired(t))
            continue;
        t->state = RUN;
        t->frame.rax = 0;
        t->timed = 0;
        ++count;
    }
    return count;
}

static long poll_result(int ready, word timeout)
{
    if (ready || !timeout) return ready;
    /* In particular, wake runit for waitpid even when its self-pipe is empty. */
    if (child_event()) return -4;
    timer(timeout);
    return expired(&current) ? 0 : BLOCKED;
}

struct poll_fd { int fd; short events, revents; };
#ifdef NATIVE_DESKTOP
/* The small poll vectors used by X11 and GLib fit here. As in Linux
 * fs/select.c:do_sys_poll, copy interests on entry and write only the
 * revents members on return. A sibling cannot replace the wait vector
 * by modifying the original user memory while this thread sleeps. */
enum { SHORT_POLL = 16 };
static struct poll_fd poll_entries[SLOTS][SHORT_POLL];
#endif

static long poll_read(word addr, word n, word timeout)
{
    struct poll_fd *fds = (void *)addr;
    if (n > VFS_FD_LIMIT) return -22;
    if (n && !user_writable(addr, n * sizeof(*fds))) return -14;
#ifdef NATIVE_DESKTOP
    if (n && n <= SHORT_POLL) {
        if (!current.timed) memcpy(poll_entries[active], fds, n * sizeof *fds);
        fds = poll_entries[active];
    }
#endif
    int ready = 0;
    for (unsigned i = 0; i < n; ++i) {
        struct poll_fd *p = &fds[i];
        p->revents = p->fd < 0 ? 0 : vfs_poll(p->fd, p->events);
        if (p->revents) ++ready;
    }
    long rc = poll_result(ready, timeout);
#ifdef NATIVE_DESKTOP
    if (rc != BLOCKED && n && n <= SHORT_POLL) {
        struct poll_fd *out = (void *)addr;
        for (unsigned i = 0; i < n; ++i) out[i].revents = fds[i].revents;
    }
#endif
    return rc;
}

static long read_timeout(word addr, word units, word *ms)
{
    *ms = FOREVER;
    if (!addr) return 0;
    long ts[2];
    if (!user_ok(addr, sizeof ts)) return -14;
    memcpy(ts, (const void *)addr, sizeof ts);
    if (ts[0] < 0 || (word)ts[1] >= units) return -22;
    if ((word)ts[0] > (~0UL - 1000) / 1000) return -75;
    *ms = ts[0]*1000UL + (ts[1]*1000UL + units - 1) / units;
    return 0;
}

static long select_read(word n, word rd, word wr, word ex, word time, int nano)
{
    if (n > VFS_FD_LIMIT) return -22;
    word bytes = ((n+63)/64) * sizeof(word), timeout;
    int rc = read_timeout(time, nano ? 1000000000 : 1000000, &timeout);
    if (rc) return rc;
    word addr[3] = {rd, wr, ex}, result[3][(VFS_FD_LIMIT+63)/64] = {{0}};
    int masks[] = {1,4,2};
    for (int j = 0; j < 3; ++j)
        if (addr[j] && bytes && !user_writable(addr[j], bytes)) return -14;
    int ready = 0;
    for (unsigned fd = 0; fd < n; ++fd) {
        word bit = 1UL << (fd % 64);
        int events = 0;
        for (int j = 0; j < 3; ++j)
            if (addr[j] && (((word *)addr[j])[fd/64] & bit)) events |= masks[j];
        if (!events) continue;
        int state = vfs_poll(fd, events);
        if (state & 32) return -9;
        if (state & 16) state |= 1;
        if (state & 8) state |= 5;
        for (int j = 0; j < 3; ++j)
            if (state & events & masks[j]) {
                result[j][fd/64] |= bit;
                ++ready;
            }
    }
    long status = poll_result(ready, timeout);
    if (status >= 0)
        for (int j = 0; j < 3; ++j)
            if (addr[j] && bytes) memcpy((void *)addr[j], result[j], bytes);
    return status;
}

/* Match only the two installed interpreters, never an arbitrary path
 * supplied in an archive or a script. */
static const char *script_shell(const unsigned char *file, unsigned long bytes,
                                const char **declared)
{
    static const struct { const char *line, *program, *shell; } lines[] = {
        {"#!/bin/bash\n", "/bin/bash", "/bin/bash"},
        {"#!/usr/bin/bash\n", "/usr/bin/bash", "/bin/bash"},
        {"#!/usr/bin/env bash\n", "/usr/bin/env", "/bin/bash"},
        {"#!/bin/sh\n", "/bin/sh", "/bin/sh"},
        {"#!/usr/bin/sh\n", "/usr/bin/sh", "/bin/sh"},
        {"#!/usr/bin/env sh\n", "/usr/bin/env", "/bin/sh"}
    };
    if (!file || bytes < 2 || bytes > (1UL << 20) || file[0] != '#' || file[1] != '!')
        return NULL;
    for (unsigned i = 0; i < sizeof lines / sizeof lines[0]; ++i) {
        unsigned n = strlen(lines[i].line);
        if (bytes >= n && !memcmp(file, lines[i].line, n)) {
            *declared = lines[i].program;
            return lines[i].shell;
        }
    }
    return NULL;
}

static int exec_busy(void)
{
    if (active != current.leader) return 1;
#ifdef NATIVE_DESKTOP
    /* A vfork child may still share these pages. Do not clear sibling
       TIDs in a VM owned by another group. Single-threaded posix_spawn
       children detach from the parent's VM as usual. */
    return !runtime_private_vm() && has_siblings();
#else
    return has_siblings();
#endif
}

static int exec_arg(word base, unsigned index, size_t width, const char **arg)
{
    word offset = index * width;
    if (base > ~0UL - offset || !user_ok(base + offset, width)) return -14;
    word ptr = 0;
    memcpy(&ptr, (const void *)(base + offset), width);
    *arg = (const char *)ptr;
    return 0;
}

/* Both exec entry points copy vectors before replacing the address space.
 * A nonnegative fd is strictly a sealed image, never a package or script. */
static long exec_image(const char *path, int shell, int fd, word argv, word envp, size_t width)
{
    /* An ELF program replaces the current image. Preserve both argument vectors
       outside userspace until the new initial stack has been built. */
    const char *vec[2][MAX_ARGS] = {{0}};
#ifdef NATIVE_DESKTOP
    /* exec is non-preemptible. Retain the strings across image reset
       without consuming a second 128 KiB kernel stack. */
    char (*storage)[128 * 1024] = (void *)(505UL * MIB);
    char *values = *storage;
    const size_t capacity = sizeof *storage;
#else
    char values[8192];
    const size_t capacity = sizeof values;
#endif
    size_t used = 0;
    unsigned argc = 0;
    for (int v = 0; v < 2; v++) {
        unsigned long base = v ? envp : argv;
        if (!base) continue;
        for (unsigned i = 0; ; ++i) {
            const char *arg;
            if (exec_arg(base, i, width, &arg)) return -14;
            if (!arg) break;
            if (i == MAX_ARGS - 1 || !user_str((unsigned long)arg, capacity - used))
                return -7;
            vec[v][i] = strcpy(values + used, arg);
            used += strlen(arg) + 1;
            if (!v) ++argc;
        }
    }
    if (!argc || (fd >= 0 && !*vec[0][0])) return -22;
    const char *interpreter = NULL, *declared = NULL, *snapshot = NULL;
    if (!shell && fd < 0) {
        unsigned long bytes = 0;
        const unsigned char *file;
#ifdef NATIVE_DESKTOP
        /* A script may have no suffix. This read only selects a handler.
         * Both handlers recheck the complete pinned snapshot. */
        unsigned char tag[2];
        if (vfs_installed32(path) && home_read(path, 0, tag, sizeof tag) == 2 &&
            tag[0] == '#' && tag[1] == '!') {
            size_t length = strlen(path);
            /* The same UID, NX, execute-bit and snapshot policy used by
             * installed ELF, but with a separate script digest list. */
            int id = vfs_snapshot32(path, &file, &bytes);
            if (id < 0) return id;
            if (bytes > 64 * 1024) return -7;
            interpreter = script_shell(file, bytes, &declared);
            if (!interpreter) return -13;
            /* Keep argument and environment storage disjoint. Also check
             * launch_bash's complete stack string budget before exec. */
            size_t extra = sizeof("/bin/bash") + strlen(interpreter) + 1 +
                           sizeof("-c") + bytes + 1 + length + 1;
            if (argc + 3 >= MAX_ARGS || bytes + 1 > capacity - used ||
                used - (strlen(vec[0][0]) + 1) + extra > capacity) return -7;
            /* No allocations or scheduling between snapshot and copy.
             * The interpreter must never reopen a mutable script by name. */
            memcpy(values + used, file, bytes);
            values[used + bytes] = 0;
            snapshot = values + used;
            if (strlen(snapshot) != bytes) return -13;
        } else
#endif
        {
            file = pkg_lookup(path, &bytes);
            interpreter = script_shell(file, bytes, &declared);
        }
    }
    const char *program = path;
#ifdef NATIVE_DESKTOP
    char backing[512];
#endif
    if (interpreter) {
#ifdef NATIVE_DESKTOP
        /* Resolve both names under the active root. If /usr/bin is
           supplied by Valve, use that exact pinned interpreter rather
           than a boot module hidden under the mount. */
        if (process_mntns()) {
            if (vfs_resolve(declared, backing) ||
                (strcmp(backing, declared) && !vfs_runtime_shell(backing, declared))) return -2;
            if (strcmp(declared, interpreter) &&
                (vfs_resolve(interpreter, backing) ||
                 (strcmp(backing, interpreter) && !vfs_runtime_shell(backing, interpreter)))) return -2;
            if (strcmp(backing, interpreter)) program = backing;
        }
#endif
        /* Immutable packages retain normal script argv insertion. For
         * a guest snapshot use exactly its verified bytes as one argument,
         * followed by the original path ($0) and separate positional args.
         * No path or user argument is ever interpolated into shell code. */
        unsigned added = snapshot ? 3 : 1;
        if (argc + added >= MAX_ARGS) return -7;
        for (unsigned i = argc; i > 1; --i) vec[0][i + added - 1] = vec[0][i - 1];
        vec[0][0] = interpreter;
        if (snapshot) {
            vec[0][1] = "-c";
            vec[0][2] = snapshot;
        }
        vec[0][added] = path;
        argc += added;
        shell = program == path;
    } else if (shell && argc == 1) vec[0][argc++] = "--noediting";
    char previous[512];
    strcpy(previous, executable);
    strcpy(executable, interpreter && shell ? "/bin/bash" : program);
    int was_execed = current.execed;
    current.execed = 1;
    int rc;
#ifdef NATIVE_DESKTOP
    vfs_stage_exec_mount(fd < 0 ? executable : NULL);
    if (fd >= 0) rc = launch_memfd(fd, argc, vec[0], vec[1]);
    else
#endif
        rc = shell ? launch_bash(argc, vec[0], vec[1]) :
                     launch_program(program, argc, vec[0], vec[1]);
    current.execed = was_execed;
    strcpy(executable, previous); /* exec only returns on failure */
    return rc;
}

/* Dispatch small compiled user programs by their virtual filesystem paths.
 * Copy argv first so no pointers into the old image survive the replacement. */
static long exec_tool(struct regs *r)
{
    size_t width = sizeof(word);
#ifdef NATIVE_DESKTOP
    if (r->cs == USER32_CS) width = 4;
#endif
    static const char *const names[] = {
        "ls", "cat", "uname", "mkdir", "touch", "rm", "write", "clear",
        "reboot", "halt", "pkg", "apt", "pacman", "net", "netstatus", "fbtest", NULL
    };
    char path[512];
    if (!user_str(r->rdi, sizeof path)) return -14;
    if (vfs_resolve((const char *)r->rdi, path)) return -2;
#ifdef NATIVE_DESKTOP
    if (vfs_installed32(path))
        return exec_image(path, 0, -1, r->rsi, r->rdx, width);
#endif
    const char *cmd;
    if (!strncmp(path, "/bin/", 5)) cmd = path + 5;
    else if (!strncmp(path, "/usr/bin/", 9)) cmd = path + 9;
    else if (pkg_exec(path)) cmd = path; /* /etc/runit/[123], /sbin/runit */
    else return -2;
    int shell = !strcmp(cmd, "bash") || !strcmp(cmd, "sh");
    if (shell || pkg_exec(path))
        return exec_image(path, shell, -1, r->rsi, r->rdx, width);
    unsigned match = 0;
    while (names[match] && strcmp(names[match], cmd)) ++match;
    if (!names[match]) return -2;

    char strings[4096];
    unsigned offsets[MAX_ARGS], used = 0, argc = 0;
    for (; argc < MAX_ARGS; ++argc) {
        const char *arg;
        if (exec_arg(r->rsi, argc, width, &arg)) return -14;
        if (!arg) break;
        if (!argc) arg = cmd;
        else if (!user_str((unsigned long)arg, sizeof strings - used)) return -7;
        unsigned n = strlen(arg) + 1;
        if (n > sizeof strings - used) return -7;
        offsets[argc] = used;
        memcpy(strings + used, arg, n);
        used += n;
    }
    if (!argc || argc == MAX_ARGS) return -7;
    size_t length = (unsigned long)_binary_applets_bin_end -
                    (unsigned long)_binary_applets_bin_start;
    if (length > TOOL_ARG - TOOLS) return -8;
#ifdef NATIVE_DESKTOP
    if (!runtime_exec_room(TOOL_TOP - TOOLS)) return -12;
    vfs_stage_exec_mount(path);
#endif
    runtime_init();
    runtime_clear_user();
    current.execed = 1;
    vfs_exec();
    strcpy(executable, path);
    memcpy((void *)TOOLS, _binary_applets_bin_start, length);
    char **args = (char **)TOOL_ARG;
    char *text = (char *)(args + argc + 1);
    memcpy(text, strings, used);
    for (unsigned i = 0; i < argc; ++i) args[i] = text + offsets[i];
    args[argc] = NULL;
    *r = (struct regs){.rdi = argc, .rsi = TOOL_ARG, .rip = TOOLS,
                       .rsp = TOOL_TOP - 8, .flags = 0x202, .cs = 0x23, .ss = 0x1b};
    return 0;
}

/* Let PID 1 observe the completion of its stage and execute stage 3.
 * Drop the remaining sessions first, including orphaned background jobs. */
static void request_shutdown(int reboot)
{
    restarting = reboot;
    unsigned stage = current.leader;
    while (tasks[stage].parent) stage = tasks[stage].parent;
    unsigned resume = stage;
    for (unsigned i = 1; i < SLOTS; ++i) {
        if (!live(i)) continue;
        if (tasks[i].leader == stage) {
            resume = i;
        } else {
            activate(i);
            finish(9);
        }
    }
    for (unsigned i = 1; i < SLOTS; ++i)
        if (tasks[i].state == ZOMBIE) tasks[i].state = FREE;
    activate(resume);
    finish(0);
}

static long kill_local(int pid, unsigned sig)
{
    if (pid > 0) {
        pid = process_global_pid(pid);
        if (pid < 0) return -3;
    } else if (pid < -1) {
        if (pid == (-2147483647 - 1)) return -3;
        int group = process_global_pid(-pid);
        if (group < 0) return -3;
        pid = -group;
    }
    return send_signal(pid, sig);
}

static long thread_signal(int pid, int tid, unsigned sig)
{
    if (tid <= 0 || pid < 0 || sig > 64) return -22;
    pid = process_global_pid(pid);
    tid = process_global_pid(tid);
    if (pid < 0 || tid < 0) return -3;
    for (unsigned i = 0; i < SLOTS; ++i) {
        if (!live(i) || tasks[i].pid != tid) continue;
        int tgid = tasks[tasks[i].leader].pid;
        if (pid && pid != tgid) return -3;
        if (!process_permits(i)) return -1;
#ifdef NATIVE_DESKTOP
        /* NPTL's reserved SIGCANCEL must never become a group kill. */
        if (pid && sig == 32) return runtime_queue_cancel(i);
        int queued = runtime_queue_async(tasks[i].leader, i, sig);
        if (queued) return queued < 0 ? queued : 0;
#endif
        return sig ? send_signal(tgid, sig) : 0;
    }
    return -3;
}

#ifdef NATIVE_DESKTOP
#include "capability.inc"
#include "i386.inc"
#endif

static long invoke(struct regs *r)
{
#ifdef NATIVE_DESKTOP
    if (r->cs == USER32_CS) return invoke32(r); /* also on a blocked retry */
#endif
    long nr = r->rax;
    word a = r->rdi, b = r->rsi, c = r->rdx;
    word d = r->r10, e = r->r8, f = r->r9;
    long rc;
    switch (nr) {
#ifdef NATIVE_DESKTOP
    case 140: case 141: return priority_call(nr == 141, a, b, c);
    case 125: case 126: return cap_sets(nr == 126, a, b);
    case 157:
        return desktop_prctl(a, b, c, d, e);
    case 317: return sc_call(a, b, c, 0);
    case 272: return unshare_userns(a);
    case USHERB_PRIVATE_TMP:
        if (process_uid() != DESKTOP_UID || process_console_user() || process_mntns()) return -1;
        if (has_siblings()) return -16;
        /* A pre-existing unmarked path cannot become a session root. */
        rc = home_session_dir(profile_run(), 1);
        if (rc) return rc;
        if (!process_game()) desktop_user[current.leader] = process_steam() ? PRIVATE_STEAM : PRIVATE_APP;
        return 0;
    case USHERB_IS_STEAM: return process_steam();
    case USHERB_IS_GAME: return process_game();
    case USHERB_RUNTIME_STAGE: return play_stage(a, b, c);
    case USHERB_PLAY_APPROVE: return play_approve(a, b, 0, 0);
    case USHERB_PLAY_APPROVE_FOLDER: return play_approve(a, b, 1, 0);
    case USHERB_PLAY_APPROVE_NET: return play_approve(a, b, c, 1);
    case USHERB_PLAY_NETWORK: return play_network(a);
    case USHERB_PLAY_IS_FOLDER: return play_is_folder(a);
    case USHERB_PLAY_OFFER: return play_offer(a, b);
    case USHERB_PLAY_PENDING: return play_seat() ? play_ready() : -1;
    case USHERB_PLAY_PREVIEW: return play_preview();
    case USHERB_ENTER_PLAY_WINDOW: return play_claim(a, b, c);
    case USHERB_PLAY_STATUS: return play_status();
    case USHERB_ENTER_GAME: return enter_desktop(-1, -1, 0, DOMAIN_GAME, 0);
    case USHERB_STEAMRT_INSTALLED: {
        /* One bit for the F3 menu. No dirfd, arbitrary path or contents. */
        if (process_uid() && !process_console_user()) return -1;
        if (home_session_dir(STEAM_HOME, 0)) return 0;
        int id = home_ino(STEAM_PROFILE_TOOL);
        return id > 0 && !home_is_link(id) && (home_mode(id) & 0100) &&
               home_stat(STEAM_PROFILE_TOOL, NULL) == 0;
    }
    case USHERB_ENTER_DESKTOP: return enter_desktop(-1, -1, 0, 0, 0);
    case USHERB_ENTER_CONSOLE: return enter_desktop(-1, -1, 1, 0, 0);
    case USHERB_ENTER_STEAM: return enter_desktop(-1, -1, 0, DOMAIN_STEAM, 0);
    case USHERB_ENTER_GAME_WINDOW:
    case USHERB_ENTER_STEAM_WINDOW:
    case USHERB_ENTER_WINDOW:
        if (a < 3 || a >= VFS_FD_LIMIT || b < 3 || b >= VFS_FD_LIMIT) return -9;
        return enter_desktop((int)a, (int)b, 0,
                             nr == USHERB_ENTER_GAME_WINDOW ? DOMAIN_GAME :
                             nr == USHERB_ENTER_STEAM_WINDOW ? DOMAIN_STEAM : DOMAIN_USER, 0);
#endif
    case SYS_ONLINE:
#ifdef NATIVE_DESKTOP
        /* A logged-in console can inspect its current lease. Do not allow
           package operations, privileged network I/O or sandbox access. */
        if (process_netns()) return -1;
        if (a == NET_STATUS && process_console_user()) return online_call(a, b, c);
#endif
        return process_uid() ? -1 : online_call(a, b, c);
    case 7: return poll_read(a, b, (int)c < 0 ? FOREVER : (unsigned)c);
    case 23: return select_read(a, b, c, d, e, 0);
    case 24: return 0;
#ifdef NATIVE_DESKTOP
    case 65: /* semop waits on a set ID, never on a file descriptor. */
        return vfs_call(65, a, b, c, 0, 0, 0);
    case 220: { /* semtimedop: the time limit is relative, even after retry */
        if (d && !current.timed) {
            word limit;
            rc = read_timeout(d, 1000000000, &limit);
            if (rc) return rc;
            timer(limit);
        }
        rc = vfs_call(65, a, b, c, 0, 0, 0);
        if (rc != BLOCKED || !expired(&current)) return rc;
        vfs_release_send(active);
        return -11;
    }
#endif
#ifdef NATIVE_DESKTOP
    case 130: /* rt_sigsuspend */
        if (b != sizeof(word)) return -22;
        if (!a) return -14;
        rc = runtime_wait_mask(a, b, 0);
        return rc ? rc : BLOCKED;
#endif
    case 270: /* pselect6 */
#ifdef NATIVE_DESKTOP
        if ((rc = runtime_wait_mask(f, 0, 1))) return rc;
#else
        if (f && !user_ok(f, 16)) return -14;
        if (f && *(word *)f) return -38;
#endif
        return select_read(a, b, c, d, e, 1);
    case 271: { /* ppoll */
#ifdef NATIVE_DESKTOP
        if ((rc = runtime_wait_mask(d, e, 0))) return rc;
#else
        if (d) return e != 8 ? -22 : !user_ok(d, 8) ? -14 : -38;
#endif
        if (current.timed) return poll_read(a, b, current.timeout);
        word timeout;
        rc = read_timeout(c, 1000000000, &timeout);
        return rc ? rc : poll_read(a, b, timeout);
    }
    case 232: case 281: case 441: { /* epoll_wait, epoll_pwait, epoll_pwait2 */
#ifdef NATIVE_DESKTOP
        if (nr != 232 && (rc = runtime_wait_mask(e, f, 0))) return rc;
#else
        if (nr != 232 && e) return f != 8 ? -22 : !user_ok(e, 8) ? -14 : -38;
#endif
        word timeout = current.timed ? current.timeout : ((int)d < 0 ? FOREVER : (unsigned)d);
        if (nr == 441 && !current.timed && (rc = read_timeout(d, 1000000000, &timeout))) return rc;
        rc = poll_result(vfs_epoll((int)a, b, (int)c), timeout);
        if (rc == BLOCKED) current.wait_file = vfs_fd_token((int)a);
        return rc;
    }
    case 435: return -38; /* clone3: libc falls back to the x86-64 clone ABI */
    case 56: {
#ifdef NATIVE_DESKTOP
        if (a & (CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET)) return clone_userns(r, a, b, c, d);
#endif
        if (a & 0x10000) return clone_thread(r, a, b, c, d, e);
#ifdef NATIVE_DESKTOP
        /* Chromium uses a fresh TLS area for a small vfork helper with
           an independent FD table and a shared filesystem context. */
        const word fs_vfork = 0x100 | 0x200 | 0x4000 | 17;
        if ((a & ~0x80000UL) == fs_vfork) {
            if (has_siblings() || active != current.leader || !runtime_private_vm()) return -22;
            if (!b || ((a & 0x80000) && e && !user_ok(e, 1))) return -14;
            long child = fork_child(r, 0, 0, 1, b);
            if (child > 0) {
                shared_fs[current.held] = 1;
                if (a & 0x80000) runtime_child_tls(current.held, e);
            }
            return child;
        }
        /* glibc posix_spawn falls back here when clone3 is unavailable.
           Its supplied child stack and the parent's errno record must both
           remain live in the same VM until execve or _exit. */
        if (a == (0x100 | 0x4000 | 17)) /* CLONE_VM | CLONE_VFORK | SIGCHLD */
            return fork_child(r, 0, 0, 1, b);
#endif
        /* glibc fork uses clone with SIGCHLD. Both independent flags
         * refer to child_tid (r10), in the child's private address space. */
        const word set = 0x01000000, clear = 0x00200000;
#ifdef NATIVE_DESKTOP
        const word parent_set = 0x00100000;
        if ((a & ~(set | clear | parent_set)) != 17) return -22;
        if ((a & parent_set) && !user_writable(c, sizeof(int))) return -14;
#else
        if ((a & ~(set | clear)) != 17 || b) return -22;
#endif
        if ((a & (set | clear)) && !user_writable(d, sizeof(int))) return -14;
        long child = fork_child(r, (a & set) ? d : 0, (a & clear) ? d : 0, 0, b);
#ifdef NATIVE_DESKTOP
        if (child > 0 && (a & parent_set)) {
            int pid = child;
            memcpy((void *)c, &pid, sizeof pid);
        }
#endif
        return child;
    }
    case 57: case 58: return fork_child(r, 0, 0, nr == 58, 0);
#ifdef NATIVE_DESKTOP
    case 322: /* execveat: only a sealed memfd and the empty pathname */
        if (process_uid() != DESKTOP_UID) return -1;
        if (exec_busy()) return -16;
        if (e != 0x1000) return -22;
        if (!user_ok(b, 1)) return -14;
        if (*(const char *)b) return -22;
        if ((unsigned)a >= VFS_FD_LIMIT) return -9;
        /* /proc/PID/exe must not resolve to an unrelated reused fd. */
        return exec_image("/memfd:sealed (deleted)", 0, (int)a, c, d, sizeof(word));
#endif
    case 59:
        if (exec_busy()) return -16;
        return exec_tool(r);
    case 60: exit_thread((a & 255) << 8); return 0;
    case 231: finish((a & 255) << 8); return 0;
    case 61: return wait_child((int)a, b, (unsigned)c, d);
#ifdef NATIVE_DESKTOP
    case 131: return runtime_sigaltstack(a, b, r->rsp);
    case 247: return wait_id((unsigned)a, (int)b, c, (unsigned)d, e);
#endif
    case 62: return kill_local((int)a, (unsigned)b);
    case 200: return thread_signal(0, (int)a, (unsigned)b);
    case 234: return (int)a > 0 ? thread_signal((int)a, (int)b, (unsigned)c) : -22;
    case 162:
#ifdef NATIVE_DESKTOP
        return vfs_home_sync();
#else
        return 0;
#endif
    case 169: { /* Linux reboot, including runit's startup CAD_OFF */
        if (process_uid()) return -1;
        if ((unsigned)a != 0xfee1dead || ((unsigned)b != 672274793 &&
            (unsigned)b != 85072278 && (unsigned)b != 369367448 &&
            (unsigned)b != 537993216)) return -22;
        unsigned op = (unsigned)c;
        if (!op) return 0;
        if (op != 0x01234567 && op != 0xcdef0123 && op != 0x4321fedc)
            return -22;
        /* Upstream runit forks once more after stage 3 to issue reboot.
         * Its child inherits the PID 1 image and has not execed a stage.
         * Only other callers need to notify init and leave stage 2. */
        int init_helper = current.leader && !owner.parent && !owner.execed &&
                          !strcmp(executable, INIT_PATH);
        if (current.leader && !init_helper) {
            request_shutdown(op == 0x01234567);
            return 0;
        }
        if (op == 0x01234567 || restarting) machine_reboot();
        console_write("Usherb halted.\n");
        machine_halt();
    }
    default:
        rc = vfs_call(nr, a, b, c, d, e, f);
        if (rc == BLOCKED) current.wait_file = vfs_fd_token((int)a);
        return rc == -38 ? runtime_call(nr, a, b, c, d, e, f) : rc;
    }
}

#ifdef NATIVE_DESKTOP
/* Interrupt a syscall only if it still has no result. Linux always returns
   EINTR for poll/select; an SA_RESTART handler may instead retry blocking
   stream I/O and waits by re-entering the original two-byte SYSCALL. */
static void interrupt_call(struct task *t, int restart)
{
    word nr = t->frame.rax;
    int stream = nr <= 1 || nr == 19 || nr == 20;
    /* Restarting a timed socket syscall would reset its deadline. */
    if (restart == 2 && t->frame.rip >= 2 &&
        ((stream && (!t->timed || t->timeout == FOREVER)) ||
         nr == 61 || nr == 247 || (nr == 202 && t->timeout == FOREVER))) {
        t->frame.rip -= 2;
    } else {
        t->frame.rax = (word)-4;
        if (t->state == SLEEP) {
            word rem = nr == 35 ? t->frame.rsi : nr == 230 && !t->frame.rsi ? t->frame.r10 : 0;
            if (rem) {
                word elapsed = net_millis() - t->start;
                word ms = t->timeout > elapsed ? t->timeout - elapsed : 0;
                word remaining[] = {ms / 1000, (ms % 1000) * 1000000};
                if (user_writable(rem, sizeof remaining))
                    memcpy((void *)rem, remaining, sizeof remaining);
                else t->frame.rax = (word)-14;
            }
        }
    }
    t->state = RUN;
}
#endif

/* Only side-effect-free would-block results are retried. A short transfer
 * or delivered descriptor completes a syscall even if more data is due.
 * The saved frame belongs to the task, not to the scheduler's C stack. */
#ifdef NATIVE_DESKTOP
/* A wait4 or waitid blocked on a child needs neither page tables nor
 * a scan of user pointers until a report is available. Query the same
 * result with WNOWAIT, then let the actual call validate its buffers and
 * consume the event. Group filters must resolve in the caller's PID ns. */
static int sleeping_child(const struct task *t, unsigned nr, int compat)
{
    int code;
    if (compat ? nr == 7 || nr == 114 : nr == 61) {
        int id = (int)(compat ? t->frame.rbx : t->frame.rdi);
        if (!id || id < -1) return 0;
        unsigned flags = (unsigned)t->frame.rdx | EXITED | NOWAIT;
        return wait_event(t->leader, id == -1 ? ANY_CHILD : BY_PID, id, flags, &code, NULL) == BLOCKED;
    }
    if (!compat && nr == 247 && (unsigned)t->frame.rdi <= BY_PID) {
        unsigned flags = (unsigned)t->frame.r10 | NOWAIT;
        return wait_event(t->leader, (unsigned)t->frame.rdi, (int)t->frame.rsi,
                          flags, &code, NULL) == BLOCKED;
    }
    return 0;
}

/* Probe only calls which have already blocked without side effects.
 * PID 1 also consumes child_event on poll, so keep its normal retry. */
static int sleeping_call(unsigned slot)
{
    const struct task *t = &tasks[slot];
    if (!t->leader || expired(t) || runtime_signal_ready(slot)) return 0;
    unsigned nr = (unsigned)t->frame.rax;
    int compat = t->frame.cs == USER32_CS;
    int fd = (int)(compat ? t->frame.rbx : t->frame.rdi);
    int ep = nr == 441 || nr == (compat ? 256u : 232u) || nr == (compat ? 319u : 281u);
    int poll = compat ? nr == 168 || nr == 309 || nr == 414 : nr == 7 || nr == 271;
    /* EBX on legacy i386 socketcall is an operation, not a descriptor. */
    int readop = compat ? nr == 3 || nr == 145 || nr == 371 || nr == 372 :
                          nr == 0 || nr == 19 || nr == 45 || nr == 47;
    unsigned kind;
    if (ep && t->timed) {
        if (!vfs_epoll_idle(t->leader, fd, t->wait_file)) return 0;
        kind = 1;
    } else if (poll && t->timed) {
        kind = 0;
        word n = compat ? (uint32_t)t->frame.rcx : t->frame.rsi;
        if (n > SHORT_POLL) return 0;
        for (unsigned i = 0; i < n; ++i) {
            struct poll_fd *p = &poll_entries[slot][i];
            if (!vfs_poll_idle(t->leader, p->fd, p->events)) return 0;
        }
    } else if (readop) {
        if (!vfs_read_idle(t->leader, fd, t->wait_file)) return 0;
        kind = 2;
    } else {
        if (!sleeping_child(t, nr, compat)) return 0;
        kind = 3;
    }
    (void)kind;
#ifdef NATIVE_DIAGNOSTICS
    /* Log geometric milestones, not one I/O operation per scan. */
    static unsigned avoided[4];
    unsigned count = ++avoided[kind];
    if (count && !(count & (count - 1)))
        diagnostic(t->pid, 0x7f21, -(long)kind, __builtin_ctz(count));
#endif
    return 1;
}
#endif

static int ready(unsigned slot)
{
    struct task *t = &tasks[slot];
    if (!live(slot)) return 0;
    struct task *group = &tasks[t->leader];
    if (group->fatal) {
        activate(slot);
        finish(group->fatal);
        return 0;
    }
    if (group->stopped) return 0;
    if (t->state == VFORK) {
        if (group_live(t->held) && !tasks[t->held].execed) return 0;
        t->state = RUN;
    }
#ifdef NATIVE_DESKTOP
    if (t->state == RETRY && sleeping_call(slot)) return 0;
    if (t->state == LINGER_WAIT) {
        /* The descriptor has been closed. A signal ends the wait, it
           must never cause a restart against a reused descriptor. */
        if (!expired(t) && inet_linger_pending(t->key) &&
            !runtime_signal_ready(slot)) return 0;
        t->state = RUN;
        t->frame.rax = t->wait_file = 0;
    }
#endif
    if (t->state == SLEEP || t->state == FUTEX) {
        if (expired(t)) {
            t->frame.rax = t->state == SLEEP ? 0 : (word)-110;
            t->state = RUN;
        }
#ifdef NATIVE_DESKTOP
        else if (runtime_signal_ready(slot)) {
            activate(slot);
            interrupt_call(t, runtime_signal_ready(slot));
        }
#endif
        else return 0;
    }
    activate(slot);
    if (t->state == RETRY) {
        /* A sibling may have closed and reused this fd while we slept.
           Never redirect the pending transfer to a different file. */
        int fd = (int)t->frame.rdi;
#ifdef NATIVE_DESKTOP
        if (t->frame.cs == USER32_CS) fd = (int)t->frame.rbx;
#endif
        long rc = t->wait_file && vfs_fd_token(fd) != t->wait_file ?
                  -9 : invoke(&t->frame);
        if (rc == BLOCKED) {
#ifdef NATIVE_DESKTOP
            int restart = runtime_signal_ready(slot);
            if (!restart) return 0;
            interrupt_call(t, restart);
#else
            return 0;
#endif
        } else {
            t->frame.rax = rc;
            t->state = RUN;
        }
        vfs_release_send(slot); /* includes EBADF if the socket itself changed */
        t->wait_file = 0;
    }
    t->timed = 0;
    return 1;
}

#ifdef NATIVE_DIAGNOSTICS
void process_cpu_sample(unsigned pid, unsigned seconds)
{
    static unsigned samples;
    if (samples++ < 2048) diagnostic(pid, 0x7f22, 0, seconds);
}

/* Separate scheduler work, including display and network pumps, from idle
   HLT and billed execution. PID zero here is never an application. */
static void scheduler_sample(word start)
{
    static word ms;
    word previous = ms;
    ms += net_millis() - start;
    if (ms / 1000 != previous / 1000) process_cpu_sample(0, ms / 1000);
}
#endif

static void schedule(struct regs *r)
{
    runtime_cpu_pause();
    unsigned previous = active;
    if (live(active)) {
        current.frame = *r;
        save_fx(&current);
    }
    for (;;) {
#ifdef NATIVE_DIAGNOSTICS
        word dispatch = net_millis();
#endif
        /* Publish mmap writes on timer ticks even while every client sleeps. */
        display_refresh();
#ifdef NATIVE_DESKTOP
        /* The guest NIC has no interrupt worker. Keep TCP progressing even
           if every client is sleeping inside poll or a blocking read. */
        inet_pump();
#endif
        while (task_end > 1 && tasks[task_end - 1].state == FREE) --task_end;
#ifdef NATIVE_DESKTOP
        int retry_credit = 0;
more_credit:;
        int deferred = 0;
#endif
        unsigned next = previous;
        for (unsigned n = 0; n < task_end; ++n) {
            /* The previous thread itself may have freed the last slot. */
            if (++next >= task_end) next = 0;
#ifdef NATIVE_DESKTOP
            if (retry_credit && tasks[next].state != RUN) continue;
            if (postpone(next)) {
                deferred = 1;
                continue;
            }
#endif
            if (!ready(next)) continue;
            *r = current.frame;
            __asm__ volatile ("fxrstor64 %0" :: "m"(current.fx) : "memory");
#ifdef NATIVE_DESKTOP
            int delivered = runtime_deliver_signal(r);
            if (delivered < 0) {
                finish(-delivered);
                continue;
            }
#endif
#ifdef NATIVE_DIAGNOSTICS
            scheduler_sample(dispatch);
#endif
            runtime_cpu_resume();
            return;
        }
#ifdef NATIVE_DESKTOP
        /* If only background jobs can run, refill them without retrying
           blocked calls or idling. Even nice 19 needs at most 19 refills. */
        if (deferred) {
            retry_credit = 1;
            goto more_credit;
        }
#endif
#ifdef NATIVE_DIAGNOSTICS
        scheduler_sample(dispatch);
#endif
        /* Every process is blocked. An IRQ only wakes this loop in ring 0. */
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
    }
}

void task_tick(struct regs *r)
{
#ifdef NATIVE_DESKTOP
    if (extend_quantum()) {
        display_refresh();
        inet_pump();
        return;
    }
#endif
    schedule(r);
}

#ifdef NATIVE_DIAGNOSTICS
#ifdef NATIVE_DESKTOP
/* This VM contains no user profile. Resolve only a closed list of
   known startup components to numeric IDs. Never trace arbitrary paths. */
static unsigned name_scope(word addr)
{
    static const char *const roots[] = {
        STEAM_PROFILE_ROOT, STEAM_HOME, "/tmp", DESKTOP_RUN,
        "/dev/shm", "/dev", "/var/tmp", "/run/host", "/run", "/usr", "/proc", "/sys",
        "/etc", "/var", "/opt"
    };
    if (!user_str(addr, 512)) return 0;
    const char *p = (const char *)addr;
    for (unsigned i = 0; i < sizeof roots / sizeof roots[0]; ++i) {
        size_t n = strlen(roots[i]);
        if (!strncmp(p, roots[i], n) && (!p[n] || p[n] == '/')) return i + 1;
    }
    return *p == '/' ? 16 : 17;
}

static void launch_outcome(unsigned nr, word arg, long rc)
{
    static const char *const names[] = {
        "steam", "steamwebhelper", "steamwebhelper.sh", "steamsysinfo", "steam_monitor", "dirname",
        "bash", "sh", "pv-locale-gen", "env", "steamui.so", "steamclient.so", "libcef.so",
        "steam.pipe", "steam.pid", "steam.lock", "steamerrorreporter", "libX11.so.6", "libGL.so.1",
        "libGLX.so.0", "x86_64-linux-gnu-detect-lib", "x86_64-linux-gnu-detect-platform",
        "ld.so.cache", "machine-id", "steam-runtime-launch-client", "readlink",
        "steam-runtime-launcher-service", "steam-runtime-supervisor", "dash", "gldriverquery",
        "xdg-open", "steamerrorreporter64", "bootstrap_log.txt", "console-linux.txt", "logs",
        "package", "steam_client_steamrt64.installed", "steam_client_steamrt64.manifest", "root",
        "dumps", "steam_client_metrics.bin", "steam.token", "steam.pid.lock", "crashhandler.so",
        "steamrt64", "distro-info", "SingletonLock", "SingletonCookie", "SingletonSocket",
        "htmlcache", "Local State", "steam-runtime-system-info", "steam-runtime-check-requirements",
        "lsb_release", "xdg-settings", "xdg-mime", "uname", "cat", "which", "id", "gsettings",
        "systemctl", "zenity", "logger", "ldconfig.real", "x86_64-linux-gnu-exec",
        "steam-launch-wrapper", "steam-runtime-launcher-interface-0", "steam.sh",
        "steam-runtime-launcher-service-0", "steam-runtime-input-monitor",
        "steam-runtime-identify-library-abi", "steam-runtime-steam-remote", "steam-runtime-dialog-ui",
        "steam-runtime-tools", "x86_64-linux-gnu-wflinfo", "xdg-user-dir", "xdg-desktop-menu",
        "xdg-icon-resource", "xdg-screensaver", "steam-runtime-launcher-interface", "dbus-send",
        "dbus-launch", "busctl", "gdbus", "gio", "flatpak", "vulkaninfo", "glxinfo", "xrandr",
        "xprop", "lsb-release", "basename", "stat", "realpath", "getconf", "sed", "grep", "head",
        "tail", "mkdir", "hostname", "xdg-email", "steam-runtime-identify-architecture",
        "steam-runtime-check-abi", "gsettings-desktop-schemas", "update-desktop-database",
        "steam-runtime-tools-0", "x86_64-linux-gnu-check-va-api", "x86_64-linux-gnu-check-vdpau",
        "steam-runtime-check-abi-compat", "steam-runtime-check", "steam-runtime-inspect-library",
        "steam-runtime-system-info-0", "steam-runtime-check-requirements-0", "steam-runtime-dialog",
        "pidof", "ps", "osslsigncode", "lspci", "lsusb", "scout-on-soldier",
        "steam-runtime-identify-library", "bwrap", "steam-runtime-logger", "systemd-run", "ldconfig",
        "desktop-file-install", "steamdeps", "sleep", "timeout", "xset", "xdg-open-generic",
        "xdg-settings-generic", "steam-runtime-bwrap", "steam-runtime-launcher",
        "x86_64-linux-gnu-capsule-capture-libs", "lsof", "vulkandriverquery"
    };
    if (!user_str(arg, 512)) return;
    const char *base = (const char *)arg;
    for (const char *q = base; *q; ++q) if (*q == '/') base = q + 1;
    unsigned op = nr == 59 ? 1 : nr == 257 || nr == 2 ? 2 : nr == 21 ? 3 :
                  nr == 87 ? 5 : nr == 88 || nr == 266 ? 6 : nr == 90 ? 7 : 4;
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
        if (strcmp(names[i], base)) continue;
        diagnostic(current.pid, 0x7f03, rc, (op << 8) | (i + 1));
        return;
    }
    if (nr == 59) diagnostic(current.pid, 0x7f03, rc, op << 8);
}

static void record_clients(unsigned event);

void process_vm_large(unsigned ordinal, unsigned view)
{
    if (!process_mntns()) return;
    diagnostic(current.pid, 0x7f1b, -(long)view, ordinal);
    /* If the same producer allocates two pairs of large IPC regions
       before its peer attaches, examine the waiting tasks once, before
       the user-space timeout. No snapshots of the shared bytes. */
    static unsigned producer, streak;
    static int recorded;
    if (recorded || view != (128 | 13)) return;
    if (producer != (unsigned)owner.pid) {
        producer = owner.pid;
        streak = 0;
    }
    if (++streak == 4) {
        recorded = 1;
        record_clients(0x7f1f);
    }
}

void process_vm_reuse(unsigned units)
{
    if (process_mntns()) diagnostic(current.pid, 0x7f18, 0, units > 65535 ? 65535 : units);
}

void process_vm_packet(unsigned length, int sender, unsigned bad)
{
    diagnostic(current.pid, length == 12 ? 0x7f0c : length == 11 ? 0x7f10 : 0x7f0d,
               -(long)bad, sender);
}

void process_vm_shared(unsigned child, unsigned units)
{
    diagnostic(child, 0x7f0e, 0, units > 65535 ? 65535 : units);
}

/* CEF workers are forked after the updater has consumed the main
   trace. Keep a numeric history per task and emit it on a trap or
   unsuccessful group exit in a private mount namespace.
   Do not capture paths, addresses, I/O payloads, or arbitrary arguments. */
enum { RECENT_CALLS = 32 };
static struct call_tail {
    int pid;
    unsigned count;
    struct call_sample { uint16_t nr, error; } ring[RECENT_CALLS];
} call_tails[SLOTS];

static void remember_call(long nr, long rc, const struct regs *r)
{
    if (nr < 0 || nr >= 1024 || !process_mntns()) return;
    struct call_tail *h = &call_tails[active];
    if (h->pid != current.pid) {
        h->pid = current.pid;
        h->count = 0;
    }
    unsigned detail = 0;
    if (nr == 13 || nr == 157 || nr == 228 || nr == 229)
        detail = r->rdi < 63 ? r->rdi : 63;
    /* Only the ABI fields used to classify startup regions. Keep
       descriptors, offsets, pointers, filenames and payloads private. */
    if (nr == 72) detail = r->rsi == 3 && rc >= 0 ? 32 | ((unsigned)rc & 3) :
                           r->rsi < 32 ? r->rsi : 63;
    if (nr == 9) {
        word n = r->rsi;
        unsigned kind = n == 128 * 1024 ? 1 : n == 256 * 1024 ? 2 :
                        n == 512 * 1024 ? 3 : n == 2 * 1024 * 1024 ? 4 : 0;
        detail = (r->rdx & 3) | ((r->r10 & 1) << 2) | (kind << 3);
    }
    if (nr == 302) detail = r->rsi < 63 ? r->rsi : 63;
    if (nr == 257 && vfs_chrooted()) {
        /* Only classify known Chromium audit lookups after chroot.
           No raw argument, descriptor, path fragment or content escapes. */
        static const char *const ops[] = {
            ".", "./", "/proc", "/proc/", "self", "self/status", "self/task", "self/task/",
            "self/fd", "self/fd/", "/proc/self/fd", "/proc/self/fd/", "/proc/self/task/",
            "/proc/self/status", "/proc/self/maps", "/dev/urandom", "/dev/random",
            "self/maps", "/dev/shm", "/tmp", "/etc/localtime", "/proc/cpuinfo",
            "/proc/meminfo", "/dev/null", "self/oom_score_adj", "self/stat",
            "/proc/self/stat", "/proc/self/cmdline", "/proc/self/exe", "/proc/self/auxv"
        };
        detail = (int)r->rdi == -100 ? 32 : 0;
        if (user_str(r->rsi, 64)) {
            for (unsigned i = 0; i < sizeof ops / sizeof ops[0]; ++i)
                if (!strcmp((const char *)r->rsi, ops[i])) { detail |= i+1; break; }
        }
    }
    if (nr == 39 || nr == 110 || nr == 186)
        detail = rc == 0 ? 1 : rc == 1 ? 2 : 3;
    unsigned err = rc < 0 && rc >= -4096 ? (unsigned)-rc : 0;
    struct call_sample sample = {nr | (detail << 10), err};
    if (h->count) {
        struct call_sample prev = h->ring[(h->count - 1) % RECENT_CALLS];
        if (sample.nr == prev.nr && sample.error == prev.error) return;
    }
    h->ring[h->count++ % RECENT_CALLS] = sample;
}

/* A short thread history is useful even if the CEF child is still
   alive when the client reports an initialization error. Read only
   numeric scheduler state and the existing syscall classes here. */
static void record_shutdown(void)
{
    static int recorded;
    if (recorded) return;
    const char *name = executable;
    for (const char *q = name; *q; ++q) if (*q == '/') name = q + 1;
    if (strcmp(name, "steam")) return;
    recorded = 1;
    record_clients(0x7f19);
}

static void record_clients(unsigned event)
{
    for (unsigned i = 1; i < task_end; ++i) {
        const struct task *t = &tasks[i];
        const struct call_tail *h = &call_tails[i];
        if (!live(i) || h->pid != t->pid || !h->count || !t->leader) continue;
        const struct task *group = &tasks[t->leader];
        const char *base = group->path;
        for (const char *q = base; *q; ++q) if (*q == '/') base = q + 1;
        if (strcmp(base, "steamwebhelper") && strcmp(base, "steam")) continue;
        unsigned cls = !strcmp(base, "steam") ? 1 : 5;
        diagnostic(t->pid, event, -(long)(cls * 16 + t->state), group->pid);
        unsigned begin = h->count > 8 ? h->count - 8 : 0;
        for (unsigned j = begin; j < h->count; ++j) {
            struct call_sample s = h->ring[j % RECENT_CALLS];
            diagnostic(t->pid, event + 1, -(long)s.error, s.nr);
        }
    }
}

static void send_recent_calls(unsigned event)
{
    const struct call_tail *h = &call_tails[active];
    if (h->pid == current.pid && process_mntns()) {
        unsigned begin = h->count > RECENT_CALLS ? h->count - RECENT_CALLS : 0;
        for (unsigned i = begin; i < h->count; ++i) {
            struct call_sample s = h->ring[i % RECENT_CALLS];
            diagnostic(current.pid, event, -(long)s.error, s.nr);
        }
    }
}

void process_vm_trap(unsigned vector, unsigned error, unsigned address_class, unsigned library)
{
    send_recent_calls(0x7f0f);
    diagnostic(current.pid, 0x7f04, -(long)(vector + 1),
               (library << 8) | (address_class << 5) | (error & 31));
}
#endif

static void emit_diagnostic(unsigned pid, unsigned nr, long status, unsigned option)
{
    /* Seccomp records a fixed action class, which can be positive. The
     * normal syscall stream still omits all successful return values. */
    uint16_t result = status < 0 && status >= -4096 ? (int)status : 0;
    if (nr == 0x7f23 && (status == 3 || status == 5 || status == -32768))
        result = (uint16_t)status;
    uint16_t record[] = {pid, nr, result, option};
    for (unsigned i = 0; i < sizeof(record); ++i)
        __asm__ volatile ("outb %0,$0xe9" :: "a"(((const unsigned char *)record)[i]));
}

/* QEMU debugcon. No buffers, file names or addresses are exported. */
static void diagnostic(unsigned pid, unsigned nr, long status, unsigned option)
{
    static unsigned calls, launches, setup_errors, stages, exits, private_errors, details[4], components, exceptions;
    if (nr == 0x7ff7 && stages++ >= 512) return;
    if (nr == 0x7ff6 && exits++ >= 1024) return;
    if (nr == 0x7ff5 && private_errors++ >= 1024) return;
    int extra = nr >= 0x7c01 && nr <= 0x7f24;
    static unsigned controls, libraries, sockets, sandbox, waits, reserves, packets;
    static unsigned shares, recent, failed_calls, failures, peers;
    static unsigned paths, remaps, options;
    static unsigned reuse, large_views, allocations;
    if (nr == 0x7f23 || nr == 0x7f24) {
        static unsigned actions, installs;
        if (nr == 0x7f23 ? actions++ >= 160 : installs++ >= 128) return;
    } else if (nr == 0x7f22) {
        /* Already bounded in process_cpu_sample. */
    } else if (nr == 0x7f1e) {
        static unsigned reports;
        if (reports++ >= 384) return;
    } else if (nr == 0x7f1d) {
        static unsigned limits;
        if (limits++ >= 96) return;
    } else if (nr == 0x7f1c) {
        if (allocations++ >= 512) return;
    } else if (nr == 0x7f1b) {
        if (large_views++ >= 256) return;
    } else if (nr == 0x7f19 || nr == 0x7f1a || nr == 0x7f1f || nr == 0x7f20) {
        /* Two record_clients calls at most, each bounded by 9 * SLOTS. */
    } else if (nr == 0x7f18) {
        if (reuse++ >= 2048) return;
    } else if (nr == 0x7f17) {
        if (options++ >= 384) return;
    } else if (nr == 0x7f16) {
        if (remaps++ >= 256) return;
    } else if (nr == 0x7f15) {
        if (paths++ >= 1024) return;
    } else if (nr == 0x7f14) {
        if (peers++ >= 256) return;
    } else if (nr == 0x7f11) {
        if (failures++ >= 64) return;
    } else if (nr == 0x7f12) {
        if (failed_calls++ >= 2048) return;
    } else if (nr == 0x7f0f) {
        if (recent++ >= 512) return;
    } else if (nr == 0x7f0e) {
        if (shares++ >= 512) return;
    } else if (nr == 0x7f0c || nr == 0x7f0d || nr == 0x7f10) {
        if (packets++ >= 128) return;
    } else if (nr == 0x7f0a) {
        if (waits++ >= 128) return;
    } else if (nr == 0x7f0b) {
        if (reserves++ >= 128) return;
    } else if (nr == 0x7f08 || nr == 0x7f09) {
        if (sandbox++ >= 512) return;
    } else if (nr == 0x7f07) {
        if (sockets++ >= 256) return;
    } else if (nr == 0x7f06) {
        if (libraries++ >= 256) return;
    } else if (nr == 0x7f05) {
        if (controls++ >= 256) return;
    } else if (nr == 0x7f03) {
        if (components++ >= 1024) return;
    } else if (nr >= 0x7f01 && nr <= 0x7f04) {
        if (exceptions++ >= 512) return;
    } else if (extra && details[nr & 3]++ >= 768) return;
    int event = nr == 0x7ff7 || nr == 0x7ff6 || nr == 0x7ff5 || extra;
    if (calls < 300000) ++calls;
    else {
        /* Large downloads can fill the trace before the updater execs
         * its replacement. Keep a small, bounded tail for child startup,
         * failed allocation sizes and resource errors. No addresses. */
        int setup = status < 0 && status >= -4095 &&
                    (nr == 157 || nr == 317 || nr == 272 || nr == 308 ||
                     nr == 155 || nr == 165 || nr == 442 || nr == 166);
        if (!setup && !event && nr != 59 && nr != 322 && nr != 56 && nr != 435 &&
            nr != (0x8000 | 11) && nr != (0x8000 | 358) &&
            nr != (0x8000 | 120) && nr != (0x8000 | 435) &&
            nr != 0x7ff8 && nr != 0x7ff9 &&
            status != -12 && status != -28 && status != -24 && status != -23 &&
            !((nr == 285 || nr == 77 || nr == 25 || nr == 319 || nr == 9) &&
              status < 0 && status >= -4095))
            return;
        if (setup) {
            if (setup_errors++ >= 512) return;
        } else if (!event && launches++ >= 2048) return;
        if (!event && nr != 0x7ff8 && nr != 0x7ff9 && nr != 157) option = 0;
    }
    if (nr == 0x7ff7 || nr == 0x7ff6 || nr == 0x7f07 || nr == 0x7f10 ||
        nr == 0x7f0b || nr == 0x7f04 || nr == 0x7f1b || nr == 0x7f22)
        emit_diagnostic(pid, 0x7f13, 0, (net_millis() / 100) & 65535);
    emit_diagnostic(pid, nr, status, option);
}
#endif

#ifdef NATIVE_DESKTOP
/* Evaluate once on entry, before every syscall including rt_sigreturn.
 * Sleeping tasks retry their already-admitted kernel operation in schedule. */
static int filtered(struct regs *r)
{
    if (!sc_head[active]) return 0;
    uint32_t v = sc_result(r);
#ifdef NATIVE_DIAGNOSTICS
    /* Only the ABI, action class and syscall number. No user arguments. */
    if ((v & SC_ACTION) != SC_ALLOW)
        diagnostic(current.pid, 0x7f23, (int16_t)(v >> 16),
                   (r->cs == USER32_CS ? 32768u : 0u) | (r->rax & 32767));
#endif
    switch (v & SC_ACTION) {
    case SC_ALLOW: return 0;
    case SC_ERRNO: {
        long error = v & 0xffff;
        if (error > 4095) error = 4095;
        r->rax = r->cs == USER32_CS ? (uint32_t)-error : (word)-error;
        if (owner.stopped || owner.fatal) schedule(r);
        else if (r->cs != USER32_CS) {
            int delivered = runtime_deliver_signal(r);
            if (delivered < 0) {
                finish(-delivered);
                schedule(r);
            }
        }
        return 1;
    }
    case SC_TRAP:
        if (!runtime_seccomp_trap(r, v & 0xffff)) {
            finish(31);
            schedule(r);
        }
        return 1;
    case SC_THREAD: exit_thread(31); break;  /* SIGSYS */
    default: finish(31); break;
    }
    schedule(r);
    return 1;
}

void int80_dispatch(struct regs *r)
{
    if (r->cs != USER32_CS) {
        r->rax = (word)-38;
        return;
    }
    current.timed = 0;
    current.wait_file = 0;
    if (filtered(r)) return;
    unsigned nr = (unsigned)r->rax;
    long rc = invoke32(r);
#ifdef NATIVE_DIAGNOSTICS
    if ((nr == 172 && (r->rbx == 22 || r->rbx == 38)) || (nr == 354 && r->rbx == 1))
        diagnostic(current.pid, 0x7f24, rc, (nr == 172 ? r->rbx : 354) |
                   ((sc_nodes[sc_head[active]].depth & 63) << 10));
    /* High bit distinguishes int 0x80 records from native syscall numbers. */
    unsigned option = nr == 192 ? r->rsi : nr == 240 || nr == 422 ? r->rcx : 0;
    if (nr == 366 || nr == 365) option = ((r->rcx & 255) << 8) | (r->rdx & 255);
    if (nr == 102 && ((unsigned)r->rbx == 14 || (unsigned)r->rbx == 15)) {
        uint32_t opts[3];
        word addr = (uint32_t)r->rcx;
        if (user_ok(addr, sizeof opts)) {
            memcpy(opts, (const void *)addr, sizeof opts);
            option = ((opts[1] & 255) << 8) | (opts[2] & 255);
        }
    }
    if (nr == 192 && rc == -12)
        diagnostic(current.pid, 0x7ff8, rc, ((word)(uint32_t)r->rcx + (1UL << 20) - 1) >> 20);
    diagnostic(current.pid, 0x8000u | (nr & 0x7fffu), rc, option);
#endif
    if (rc == BLOCKED) {
        if (current.state == RUN) current.state = RETRY;
    } else {
        r->rax = (uint32_t)rc;
        current.timed = 0;
    }
    if (current.state != RUN || owner.stopped || owner.fatal || nr == 158 || nr == 37 ||
        (nr == 175 && runtime_signal_ready(active)))
        schedule(r);
    else if (nr == 309 || nr == 414 || nr == 319 || nr == 441) {
        /* Blocked waits pass through schedule. Restore a temporary mask
         * on immediate readiness, timeout and validation errors too. */
        int delivered = runtime_deliver_signal(r);
        if (delivered < 0) {
            finish(-delivered);
            schedule(r);
        }
    }
}
#endif

void syscall_dispatch(struct regs *r)
{
    long nr = r->rax;
    current.timed = 0;
    current.wait_file = 0;
#ifdef NATIVE_DESKTOP
    if (filtered(r)) return;
    /* rt_sigreturn restores RAX itself. Its original value might even equal
       the internal BLOCKED sentinel, so bypass the normal syscall epilogue. */
    if (nr == 15) {
        int restored = runtime_sigreturn(r);
        if (restored == -14) {
            finish(11);
            schedule(r);
            return;
        }
        if (restored < 0) r->rax = (word)-22;
        int delivered = runtime_deliver_signal(r);
        if (delivered < 0) {
            finish(-delivered);
            schedule(r);
        }
        return;
    }
#endif
    long rc = invoke(r);
#ifdef NATIVE_DIAGNOSTICS
#ifdef NATIVE_DESKTOP
    remember_call(nr, rc, r);
    if ((nr == 157 && (r->rdi == 22 || r->rdi == 38)) || (nr == 317 && r->rdi == 1))
        diagnostic(current.pid, 0x7f24, rc, (nr == 157 ? r->rdi : 317) |
                   ((sc_nodes[sc_head[active]].depth & 63) << 10));
    /* Result sizes only. A nonempty lsof report can be partial even
       when the child exits 0. Do not copy any bytes or arguments. */
    if ((nr == 1 || nr == 20) && (r->rdi == 1 || r->rdi == 2) &&
        inspector_pid[active] && inspector_pid[active] == (unsigned)current.pid &&
        rc != VFS_RETRY)
        diagnostic(current.pid, 0x7f1e, rc < 0 ? rc : 0,
                   (r->rdi == 2 ? 32768 : 0) | (rc < 0 ? 0 : rc > 32767 ? 32767 : rc));
    if (process_mntns() && (nr == 272 || nr == 161 || nr == 126 || nr == 317 ||
            (nr == 157 && (r->rdi == 22 || r->rdi == 38)) ||
            (nr == 56 && !(r->rdi & 0x10000) &&
             (r->rdi & (CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | 0x200))))) {
        unsigned mask = nr == 56 || nr == 272 ? ((r->rdi >> 28) & 7) |
            ((r->rdi & 0x200) ? 8 : 0) | ((r->rdi & 0x4000) ? 16 : 0) :
            nr == 157 || nr == 317 ? r->rdi & 63 : 0;
        diagnostic(current.pid, 0x7f08, rc, nr | (mask << 10));
        if (nr == 56 && rc > 0) diagnostic(current.pid, 0x7f09, 0, rc);
    }
    if (nr == 293 && process_mntns() && (rc < 0 || (r->rsi & 040000))) {
        /* Only the ABI flags, no pipe descriptors or payload. */
        diagnostic(current.pid, 0x7c04, rc, r->rsi & 0xffff);
        diagnostic(current.pid, 0x7d04, rc, (r->rsi >> 16) & 0xffff);
        diagnostic(current.pid, 0x7e04, rc, 0);
    }
    if (nr == 271 && r->r10 && process_mntns()) {
        static unsigned poller[SLOTS];
        if (poller[active] != (unsigned)current.pid) {
            poller[active] = current.pid;
            diagnostic(current.pid, 0x7f0a, rc, rc == BLOCKED);
        }
    }
    if (nr == 9 && (r->r10 & 0x20) && r->rsi >= (1UL << 30) && process_mntns()) {
        word gib = 1 + ((r->rsi - 1) >> 30);
        diagnostic(current.pid, 0x7f0b, rc, gib > 65535 ? 65535 : (unsigned)gib);
    }
    /* Fixed numeric errno/syscall pairs only, even after the large
       updater download has exhausted the general trace budget. */
    if (rc < 0 && rc >= -4095 && rc != -11 && rc != -4 && rc != -25 &&
        (rc != -2 || nr == 59 || nr == 322 || nr == 42) &&
        !(rc == -22 && (nr == 89 || nr == 267)) &&
        !(rc == -17 && (nr == 83 || nr == 258)) && process_mntns()) {
        /* ldconfig may issue thousands of identical probes. A flood
           from one child must not exhaust unrelated launch diagnostics. */
        /* Two loader children can alternate hundreds of identical opens.
           Count per task so they cannot erase each other's diagnostic budget. */
        struct burst { unsigned pid, repeats; long nr, rc; };
        static struct burst last[SLOTS];
        struct burst *b = last + active;
        if (b->pid != (unsigned)current.pid || b->nr != nr || b->rc != rc)
            *b = (struct burst){(unsigned)current.pid, 0, nr, rc};
        unsigned repeats = ++b->repeats;
        if (repeats <= 8) diagnostic(current.pid, 0x7ff5, rc, nr);
        if (nr == 25 && repeats <= 8) {
            extern unsigned runtime_remap_kind(word, word);
            unsigned cls = runtime_remap_kind(r->rdi, r->rsi);
            unsigned op = r->rdx < r->rsi ? 1 : r->rdx > r->rsi ? 2 : 0;
            diagnostic(current.pid, 0x7f16, rc, cls | (op << 8) | ((r->r10 & 7) << 10));
        }
        if ((nr == 54 || nr == 55) && repeats <= 8) {
            unsigned level = r->rsi < 127 ? r->rsi : 127;
            unsigned opt = r->rdx < 255 ? r->rdx : 255;
            diagnostic(current.pid, 0x7f17, rc, (nr == 54 ? 32768 : 0) | (level << 8) | opt);
        }
        if (repeats <= 3 && (nr == 257 || nr == 21 || nr == 90 || nr == 86 || nr == 254)) {
            unsigned op = nr == 257 ? 1 : nr == 21 ? 2 : nr == 90 ? 3 : nr == 86 ? 4 : 5;
            unsigned src = name_scope(nr == 257 || nr == 254 ? r->rsi : r->rdi);
            unsigned dst = nr == 86 ? name_scope(r->rsi) : 0;
            diagnostic(current.pid, 0x7f15, rc, (op << 10) | (src << 5) | dst);
        }
        /* Only ABI flags, object type and presence of a child stack.
           No raw pointers, fds, host names or command lines. */
        if ((nr == 9 || nr == 56 || nr == 285) && repeats <= 8) {
            unsigned kind = nr == 9 ? 1 : nr == 56 ? 2 : 3;
            unsigned flags = nr == 9 ? r->r10 : nr == 56 ? r->rdi : r->rsi;
            unsigned option = nr == 56 && r->rsi != 0;
            if (nr != 56 && !(nr == 9 && (flags & 0x20))) {
                int fd = nr == 9 ? r->r8 : r->rdi;
                unsigned type = vfs_is_package(fd) ? 1 : vfs_is_home(fd) ? 2 :
                                vfs_is_tmpfs(fd) ? 3 : vfs_shm_get(fd, NULL, NULL) >= 0 ? 4 : 0;
                option = type << 8;
            }
            if (nr == 9) option |= r->rdx & 7;
            diagnostic(current.pid, 0x7c00 + kind, rc, flags & 0xffff);
            diagnostic(current.pid, 0x7d00 + kind, rc, flags >> 16);
            diagnostic(current.pid, 0x7e00 + kind, rc, option);
        }
    }
    if ((nr == 59 || nr == 257 || nr == 2 || nr == 21 || nr == 259 || nr == 133 ||
         nr == 87 || nr == 88 || nr == 266 || nr == 90) &&
        rc < 0 && rc >= -4095 && rc != -11 && rc != -4 &&
        (process_mntns() || (nr == 59 && process_uid() == DESKTOP_UID)))
        launch_outcome(nr, nr == 266 ? r->rdx :
                       nr == 257 || nr == 259 || nr == 88 ? r->rsi : r->rdi, rc);
    if (nr == 9 && !(r->r10 & 0x20) && process_mntns()) {
        extern unsigned vfs_diag_library(int);
        unsigned library = vfs_diag_library((int)r->r8);
        if (library >= 21 && library <= 25) {
            unsigned mask = (r->rdx & 7) | ((r->r10 & 1) << 3) |
                            (r->r10 & 16) | ((r->rsi > (16UL << 20)) << 5);
            diagnostic(current.pid, 0x7f06, rc, library << 8 | mask);
        }
    }
    if ((nr == 49 || nr == 50 || nr == 42 || nr == 43 || nr == 288) && process_mntns()) {
        extern unsigned vfs_diag_ip_type(int);
        unsigned type = vfs_diag_ip_type((int)r->rdi);
        if (type && rc != BLOCKED) {
            unsigned target = 0, port = 0;
            if ((nr == 49 || nr == 42) && r->rdx >= 16 && user_ok(r->rsi, 16)) {
                /* Address class only. Never log the port or IP address. */
                unsigned char *p = (unsigned char *)r->rsi;
                if (p[0] == 2 && !p[1]) {
                    target = p[4] == 127 ? 1 : (p[4] | p[5] | p[6] | p[7]) ? 3 : 2;
                    if (target == 1) port = (p[2] << 8) | p[3];
                }
            }
            if (type == 1 && !rc && (nr == 49 || nr == 50)) {
                extern unsigned vfs_diag_listener_port(int);
                port = vfs_diag_listener_port((int)r->rdi);
            }
            if (type == 1 && port) {
                /* Match loopback requests to listeners using opaque,
                   boot-local ordinals. No address or port in the trace. */
                static unsigned ports[32];
                for (unsigned i = 0; i < 32; ++i) {
                    if (ports[i] && ports[i] != port) continue;
                    ports[i] = port;
                    diagnostic(current.pid, 0x7f14, rc, nr | ((i + 1) << 10));
                    break;
                }
            }
            diagnostic(current.pid, 0x7f07, rc, nr | (type << 10) | (target << 12));
        }
    }
    if (process_mntns() && rc != VFS_RETRY &&
        (nr == 29 || nr == 30 || nr == 64 || nr == 77 || nr == 285 ||
         nr == 319 || nr == 25 || (nr == 9 && (r->r10 & 1)))) {
        /* Batch sizes rather than offsets, identifiers, keys or contents.
           Capture failed small allocations as well as successful large ones. */
        if (nr == 77 && rc < 0) {
            /* Distinguish tmpfs quota from a regular-file size failure.
               No path, inode, argument bytes or user data in this record. */
            extern unsigned vfs_diag_backing(int);
            unsigned cls = vfs_diag_backing((int)r->rdi);
            unsigned mb = r->rsi > (4094UL << 20) ? 4095 :
                (unsigned)((r->rsi + (1UL << 20) - 1) >> 20);
            diagnostic(current.pid, 0x7f1d, rc, (cls << 12) | mb);
        }
        unsigned kind = nr == 29 ? 1 : nr == 30 ? 2 : nr == 64 ? 3 :
                        nr == 77 ? 4 : nr == 285 ? 5 : nr == 319 ? 6 :
                        nr == 25 ? 7 : 8;
        unsigned long bytes = nr == 285 ? r->r10 : nr == 25 ? r->rdx :
                              nr == 77 || nr == 9 || nr == 29 ? r->rsi : 0;
        if (rc < 0 || bytes >= (1UL << 20) || nr == 29 || nr == 30 || nr == 64) {
            unsigned mb = bytes > (62UL << 20) ? 63 :
                          (unsigned)((bytes + (1UL << 20) - 1) >> 20);
            unsigned used = (vfs_shm_used_bytes() + (8u << 20) - 1) >> 23;
            diagnostic(current.pid, 0x7f1c, rc, (kind << 12) | (mb << 6) | (used > 63 ? 63 : used));
        }
    }
    if ((nr == 66 || nr == 31) && process_mntns()) {
        unsigned cmd = (nr == 66 ? r->rdx : r->rsi) & 0x1ff;
        diagnostic(current.pid, 0x7f05, rc, cmd | (nr == 66 ? 0x200 : 0));
    }
    if (nr == 234 && !rc && r->rdx < 65 && process_mntns())
        diagnostic(current.pid, 0x7f02, 0, r->rdx);
#endif
    if (nr == 9 && rc == -12)
        diagnostic(current.pid, 0x7ff9, rc, (r->rsi + (1UL << 20) - 1) >> 20);
    diagnostic(current.pid, nr, rc, (nr == 16 || nr == 72 || nr == 202 || nr == 144) ?
               r->rsi : (nr == 54 || nr == 55 || nr == 46 || nr == 47 || nr == 234) ? r->rdx :
               (nr == 41 || nr == 157) ? r->rdi : nr == 9 ? r->r10 : 0);
#endif
    if (rc == BLOCKED) {
        if (current.state == RUN) current.state = RETRY;
    } else {
        r->rax = rc;
        current.timed = 0;
    }
    if (current.state != RUN || owner.stopped || owner.fatal || nr == 24 || nr == 62)
        schedule(r);
#ifdef NATIVE_DESKTOP
    else {
        int delivered = runtime_deliver_signal(r);
        if (delivered < 0) {
            finish(-delivered);
            schedule(r);
        }
    }
#endif
}

void process_fault(unsigned vector)
{
    if (!current.leader) return;
#ifdef NATIVE_DESKTOP
    if (compat_live) compat_save();
#endif
    unsigned signal;
    switch (vector) {
    case 0: case 16: case 19: signal = 8; break;
#ifdef NATIVE_DESKTOP
    /* User traps and segment faults in compatibility mode must terminate
       only the faulting program. Kernel faults never enter this path. */
    case 1: case 3: signal = 5; break;
    case 4: case 5: case 11: case 21: signal = 11; break;
#endif
    case 6: signal = 4; break;
    case 12: case 13: case 14: signal = 11; break;
    case 17: signal = 7; break;
    default: return;
    }
#ifdef NATIVE_DIAGNOSTICS
    diagnostic(current.pid, 0x7f01, -((long)signal), vector);
#endif
    console_write("\nUser program stopped: ");
    console_write(executable);
    console_write("\n");
    finish(signal);
    struct regs saved;
    schedule(&saved);
    resume_task(&saved);
}
