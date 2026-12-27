/* SPDX-License-Identifier: GPL-2.0-only */
/* Single CPU. Preempt only on a user timer frame. Blocking kernel calls
 * suspend a saved syscall, never a kernel stack or a borrowed user pointer. */
#include "arch.h"
#include "packages.h"
#include "online.h"
#include "kernel.h"
#include "runtime.h"
#include "rtl8139.h"
#include "vfs.h"
#include "string.h"

#define MIB (1024UL * 1024)
#define TOOLS (82 * MIB)
#define TOOL_ARG (TOOLS + 0x10000)
#define TOOL_TOP (83 * MIB)
#define MAX_ARGS 64
#define SLOTS RUNTIME_SLOTS
#define BLOCKED VFS_RETRY
#define FOREVER (~0UL)

typedef unsigned long word;
enum state { FREE, RUN, RETRY, SLEEP, FUTEX, VFORK, ZOMBIE };
struct task {
    struct regs frame;
    unsigned char fx[512] __attribute__((aligned(16)));
    char path[512];
    int pid, group, status, execed, stopped, changed, fatal;
    unsigned parent, held;
    enum state state;
    word start, timeout, key;
    unsigned mask;
    int timed;
};

_Static_assert(SLOTS == VFS_SLOTS, "one file table per address space");
static struct task tasks[SLOTS] = {
    [0] = { .pid = 1, .path = INIT_PATH, .state = RUN }
};
static unsigned active;
#define current (tasks[active])
#define executable (current.path)
static int next_pid = 2, restarting;
extern const unsigned char _binary_applets_bin_start[], _binary_applets_bin_end[];

static int live(unsigned s)
{
    return tasks[s].state != FREE && tasks[s].state != ZOMBIE;
}

int process_id(void) { return current.pid; }
int process_parent_id(void) { return active ? tasks[current.parent].pid : 0; }
const char *process_path(void) { return executable; }
const char *process_init_path(void) { return tasks[0].path; }
int process_wants_reboot(void) { return restarting; }
/* /proc enumerates a bounded table. The pointer is borrowed for this
 * syscall only. A zombie retains its PID and path until wait4 consumes it. */
int process_query(unsigned slot, int *ppid, char *state, const char **path)
{
    if (slot >= SLOTS || tasks[slot].state == FREE) return 0;
    const struct task *t = &tasks[slot];
    *ppid = slot ? tasks[t->parent].pid : 0;
    *state = t->state == ZOMBIE ? 'Z' : t->stopped ? 'T' : t->state == RUN ? 'R' : 'S';
    *path = t->path;
    return t->pid;
}

int process_child(int pid)
{
    for (unsigned i = 1; i < SLOTS; ++i)
        if (live(i) && tasks[i].parent == active && tasks[i].pid == pid)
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

static long fork_child(struct regs *r, word child_tid, int wait_exec)
{
    unsigned slot;
    for (slot = 1; slot < SLOTS && tasks[slot].state != FREE; ++slot) {}
    if (slot == SLOTS) return -11;
    int id = new_pid();
    int rc = runtime_fork(slot, id);
    if (rc < 0) return rc;
    vfs_fork(slot);
    struct task *t = &tasks[slot];
    memset(t, 0, sizeof *t);
    t->pid = id;
    t->parent = active;
    t->state = RUN;
    t->frame = *r;
    t->frame.rax = 0;
    save_fx(t);
    strcpy(t->path, current.path);
    /* CLONE_CHILD_SETTID is a write to the child's private memory only. */
    if (child_tid) {
        runtime_switch(slot);
        *(int *)child_tid = id;
        runtime_switch(active);
    }
    if (wait_exec) {
        current.state = VFORK;
        current.held = slot;
    }
    return id;
}

static void activate(unsigned slot)
{
    if (slot == active) return;
    runtime_switch(slot);
    vfs_switch(slot);
    active = slot;
}

static void finish(int status)
{
    if (!active) {
        runtime_unmap_shared();
        vfs_close_all();
        console_write("\nPID 1 exited. Usherb recovery console.\n");
        shell_run();
        machine_halt();
    }
    for (unsigned i = 1; i < SLOTS; ++i)
        if (tasks[i].state != FREE && tasks[i].parent == active) tasks[i].parent = 0;
    current.group = runtime_pgid();
    current.status = status;
    current.stopped = current.fatal = 0;
    current.changed = 1;
    vfs_close_all();
    runtime_drop(current.parent);
    current.state = runtime_no_zombie(current.parent) ? FREE : ZOMBIE;
}

static int child_event(void)
{
    /* PID 1 uses a self-pipe for SIGCHLD. Interrupt it at most once per
     * child. An unreaped zombie must not turn every poll into EINTR. */
    if (active) return 0;
    for (unsigned i = 1; i < SLOTS; ++i) {
        struct task *t = &tasks[i];
        if (!t->parent && t->state == ZOMBIE && t->changed) {
            t->changed = 0;
            return 1;
        }
    }
    return 0;
}

static long wait_child(int target, word status, unsigned options, word usage)
{
    if (options & ~(1u | 2u | 8u)) return -22;
    if ((status && !user_writable(status, 4)) ||
        (usage && !user_writable(usage, 144))) return -14;
    int found = 0;
    for (unsigned i = 1; i < SLOTS; ++i) {
        struct task *t = &tasks[i];
        if (t->state == FREE || t->parent != active) continue;
        if (target > 0 && target != t->pid) continue;
        if (target <= 0 && target != -1) {
            long pgid = t->state == ZOMBIE ? t->group :
                runtime_call(121, t->pid, 0, 0, 0, 0, 0);
            if (pgid != (target ? -(long)target : runtime_pgid())) continue;
        }
        found = 1;
        int code;
        if (t->state == ZOMBIE) {
            code = t->status;
            t->state = FREE;
        } else if (t->changed && (options & (t->stopped ? 2 : 8))) {
            code = t->stopped ? (19 << 8) | 127 : 0xffff;
            t->changed = 0;
        } else continue;
        if (status) *(int *)status = code;
        if (usage) memset((void *)usage, 0, 144);
        return t->pid;
    }
    return !found ? -10 : (options & 1) ? 0 : BLOCKED;
}

static long send_signal(int target, unsigned sig)
{
    if (!sig || sig > 64) return runtime_call(62, target, sig, 0, 0, 0, 0);
    if (sig != 9 && sig != 19 && sig != 18 && sig != 15) return -38;
    if (target == 1) return -1; /* PID 1 owns system shutdown. */
    unsigned hits = 0;
    int failure = -3;
    for (unsigned i = 1; i < SLOTS; ++i) {
        struct task *t = &tasks[i];
        if (!live(i) || (target > 0 && t->pid != target)) continue;
        if (target == -1 && active == i) continue;
        if (target <= 0 && target != -1) {
            long group = runtime_call(121, t->pid, 0, 0, 0, 0, 0);
            if (group != (target ? -(long)target : runtime_pgid())) continue;
        }
        if (sig == 15) {
            int disposition = runtime_disposition(i, sig);
            if (disposition < 0) { failure = disposition; continue; }
            if (!disposition) t->fatal = sig;
        } else if (sig == 9) t->fatal = sig;
        else if (t->stopped != (sig == 19)) {
            t->stopped = sig == 19;
            t->changed = 1;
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
    for (unsigned i = 0; i < SLOTS && count < limit; ++i) {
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

static long poll_read(word addr, word n, word timeout)
{
    struct poll_fd { int fd; short events, revents; } *fds = (void *)addr;
    if (n > 256) return -22;
    if (n && !user_writable(addr, n * sizeof(*fds))) return -14;
    int ready = 0;
    for (unsigned i = 0; i < n; ++i) {
        struct poll_fd *p = &fds[i];
        p->revents = p->fd < 0 ? 0 : vfs_poll(p->fd, p->events);
        if (p->revents) ++ready;
    }
    return poll_result(ready, timeout);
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
    if (n > 256) return -22;
    word bytes = ((n+63)/64) * sizeof(word), timeout;
    int rc = read_timeout(time, nano ? 1000000000 : 1000000, &timeout);
    if (rc) return rc;
    word addr[3] = {rd, wr, ex}, result[3][4] = {{0}};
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

/* Linux-style argv insertion for the two interpreters in this image.
 * Never pass a script through -c or trust a path from the archive. */
static const char *script_shell(const char *path)
{
    static const char *const lines[] = {
        "#!/bin/bash\n", "#!/usr/bin/bash\n", "#!/usr/bin/env bash\n",
        "#!/bin/sh\n", "#!/usr/bin/sh\n", "#!/usr/bin/env sh\n"
    };
    unsigned long bytes;
    const unsigned char *file = pkg_lookup(path, &bytes);
    if (!file || bytes < 2 || bytes > (1UL << 20) || file[0] != '#' || file[1] != '!')
        return NULL;
    for (unsigned i = 0; i < sizeof lines / sizeof lines[0]; ++i) {
        unsigned n = strlen(lines[i]);
        if (bytes >= n && !memcmp(file, lines[i], n)) return i < 3 ? "/bin/bash" : "/bin/sh";
    }
    return NULL;
}

/* Dispatch small compiled user programs by their virtual filesystem paths.
 * Copy argv first so no pointers into the old image survive the replacement. */
static long exec_tool(struct regs *r)
{
    static const char *const names[] = {
        "ls", "cat", "uname", "mkdir", "touch", "rm", "write", "clear",
        "reboot", "halt", "pkg", "apt", "pacman", "net", "fbtest", NULL
    };
    char path[512];
    if (!user_str(r->rdi, sizeof path)) return -14;
    if (vfs_resolve((const char *)r->rdi, path)) return -2;
    const char *cmd;
    if (!strncmp(path, "/bin/", 5)) cmd = path + 5;
    else if (!strncmp(path, "/usr/bin/", 9)) cmd = path + 9;
    else if (pkg_exec(path)) cmd = path; /* /etc/runit/[123], /sbin/runit */
    else return -2;
    int shell = !strcmp(cmd, "bash") || !strcmp(cmd, "sh");
    if (shell || pkg_exec(path)) {
        /* An ELF program replaces the current image. Preserve both argument vectors
           outside userspace until the new initial stack has been built. */
        const char *vec[2][MAX_ARGS] = {{0}};
        char values[8192];
        size_t used = 0;
        unsigned argc = 0;
        for (int v = 0; v < 2; v++) {
            unsigned long base = v ? r->rdx : r->rsi;
            if (!base) continue;
            for (unsigned i = 0; ; ++i) {
                unsigned long addr = base + i * sizeof(char *);
                if (!user_ok(addr, sizeof(char *))) return -14;
                const char *arg = *(char *const *)addr;
                if (!arg) break;
                if (i == MAX_ARGS - 1 || !user_str((unsigned long)arg, sizeof values - used))
                    return -7;
                vec[v][i] = strcpy(values + used, arg);
                used += strlen(arg) + 1;
                if (!v) ++argc;
            }
        }
        if (!argc) return -22;
        const char *interpreter = shell ? NULL : script_shell(path);
        if (interpreter) {
            if (argc + 1 >= MAX_ARGS) return -7;
            for (unsigned i = argc; i > 1; --i) vec[0][i] = vec[0][i - 1];
            vec[0][0] = interpreter;
            vec[0][1] = path;
            ++argc;
            shell = 1;
        } else if (shell && argc == 1) vec[0][argc++] = "--noediting";
        char previous[512];
        strcpy(previous, executable);
        strcpy(executable, interpreter ? "/bin/bash" : path);
        int was_execed = current.execed;
        current.execed = 1;
        int rc = shell ? launch_bash(argc, vec[0], vec[1]) :
                        launch_program(path, argc, vec[0], vec[1]);
        current.execed = was_execed;
        strcpy(executable, previous); /* exec only returns on failure */
        return rc;
    }
    unsigned match = 0;
    while (names[match] && strcmp(names[match], cmd)) ++match;
    if (!names[match]) return -2;

    char strings[4096];
    unsigned offsets[MAX_ARGS], used = 0, argc = 0;
    for (; argc < MAX_ARGS; ++argc) {
        unsigned long addr = r->rsi + argc * sizeof(char *);
        if (!user_ok(addr, sizeof(char *))) return -14;
        const char *arg = *(char *const *)addr;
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
    unsigned stage = active;
    while (tasks[stage].parent) stage = tasks[stage].parent;
    for (unsigned i = 1; i < SLOTS; ++i) {
        if (i == stage) continue;
        if (live(i)) {
            activate(i);
            finish(9);
        }
        tasks[i].state = FREE;
    }
    activate(stage);
    finish(0);
}

static long invoke(struct regs *r)
{
    long nr = r->rax;
    word a = r->rdi, b = r->rsi, c = r->rdx;
    word d = r->r10, e = r->r8, f = r->r9;
    long rc;
    switch (nr) {
    case SYS_ONLINE: return online_call(a, b, c);
    case 7: return poll_read(a, b, (int)c < 0 ? FOREVER : (unsigned)c);
    case 23: return select_read(a, b, c, d, e, 0);
    case 24: return 0;
    case 270: /* pselect6 */
        if (f && !user_ok(f, 16)) return -14;
        if (f && *(word *)f) return -38;
        return select_read(a, b, c, d, e, 1);
    case 271: { /* ppoll */
        if (d) return e != 8 ? -22 : !user_ok(d, 8) ? -14 : -38;
        word timeout;
        rc = read_timeout(c, 1000000000, &timeout);
        return rc ? rc : poll_read(a, b, timeout);
    }
    case 232: case 281: case 441: { /* epoll_wait, epoll_pwait, epoll_pwait2 */
        if (nr != 232 && e) return f != 8 ? -22 : !user_ok(e, 8) ? -14 : -38;
        word timeout = (int)d < 0 ? FOREVER : (unsigned)d;
        if (nr == 441 && (rc = read_timeout(d, 1000000000, &timeout))) return rc;
        return poll_result(vfs_epoll((int)a, b, (int)c), timeout);
    }
    case 56: /* glibc fork uses clone with SIGCHLD and child TID flags */
        if ((a & ~0x01200000UL) != 17 || b) return -22;
        if ((a & 0x01000000) && !user_writable(d, 4)) return -14;
        return fork_child(r, (a & 0x01000000) ? d : 0, 0);
    case 57: case 58: return fork_child(r, 0, nr == 58);
    case 59: return exec_tool(r);
    case 60: case 231: finish((a & 255) << 8); return 0;
    case 61: return wait_child((int)a, b, (unsigned)c, d);
    case 62: return send_signal((int)a, (unsigned)b);
    case 162: return 0; /* sync: block writes already flushed */
    case 169: { /* Linux reboot, including runit's startup CAD_OFF */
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
        int init_helper = active && !current.parent && !current.execed &&
                          !strcmp(executable, INIT_PATH);
        if (active && !init_helper) {
            request_shutdown(op == 0x01234567);
            return 0;
        }
        if (op == 0x01234567 || restarting) machine_reboot();
        console_write("Usherb halted.\n");
        machine_halt();
    }
    default:
        rc = vfs_call(nr, a, b, c, d, e, f);
        return rc == -38 ? runtime_call(nr, a, b, c, d, e, f) : rc;
    }
}

/* Only side-effect-free would-block results are retried. A short transfer
 * or delivered descriptor completes a syscall even if more data is due.
 * The saved frame belongs to the task, not to the scheduler's C stack. */
static int ready(unsigned slot)
{
    struct task *t = &tasks[slot];
    if (!live(slot)) return 0;
    if (t->fatal) {
        activate(slot);
        finish(t->fatal);
        return 0;
    }
    if (t->stopped) return 0;
    if (t->state == VFORK) {
        if (live(t->held) && !tasks[t->held].execed) return 0;
        t->state = RUN;
    }
    if (t->state == SLEEP || t->state == FUTEX) {
        if (!expired(t)) return 0;
        t->frame.rax = t->state == SLEEP ? 0 : (word)-110;
        t->state = RUN;
    }
    activate(slot);
    if (t->state == RETRY) {
        long rc = invoke(&t->frame);
        if (rc == BLOCKED) return 0;
        t->frame.rax = rc;
        t->state = RUN;
    }
    t->timed = 0;
    return 1;
}

static void schedule(struct regs *r)
{
    unsigned previous = active;
    if (live(active)) {
        current.frame = *r;
        save_fx(&current);
    }
    for (;;) {
        for (unsigned n = 1; n <= SLOTS; ++n) {
            unsigned next = (previous + n) % SLOTS;
            if (!ready(next)) continue;
            *r = current.frame;
            __asm__ volatile ("fxrstor64 %0" :: "m"(current.fx) : "memory");
            return;
        }
        /* Every process is blocked. An IRQ only wakes this loop in ring 0. */
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
    }
}

void task_tick(struct regs *r)
{
    schedule(r);
}

void syscall_dispatch(struct regs *r)
{
    long nr = r->rax;
    current.timed = 0;
    long rc = invoke(r);
    if (rc == BLOCKED) {
        if (current.state == RUN) current.state = RETRY;
    } else {
        r->rax = rc;
        current.timed = 0;
    }
    if (current.state != RUN || current.stopped || current.fatal || nr == 24 || nr == 62)
        schedule(r);
}

void process_fault(unsigned vector)
{
    if (!active) return;
    unsigned signal;
    switch (vector) {
    case 0: case 16: case 19: signal = 8; break;
    case 6: signal = 4; break;
    case 12: case 13: case 14: signal = 11; break;
    case 17: signal = 7; break;
    default: return;
    }
    console_write("\nUser program stopped: ");
    console_write(executable);
    console_write("\n");
    finish(signal);
    struct regs saved;
    schedule(&saved);
    resume_task(&saved);
}
