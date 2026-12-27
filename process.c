/* SPDX-License-Identifier: GPL-2.0-only */
/* A single foreground chain. Each parent resumes only after its child
 * finishes. PID 1 and every nested shell retain independent snapshots. */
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

_Static_assert(VFS_MAX_PARENTS == RUNTIME_MAX_PARENTS, "fork stack sizes");
static struct suspended {
    struct regs frame;
    unsigned char fx[512] __attribute__((aligned(16)));
    char path[512];
    int pid;
} parents[RUNTIME_MAX_PARENTS];
static unsigned depth;
static int pid = 1, next_pid = 2;
/* A shell may fork every member of a pipeline before waiting for any.
 * Keep completed children separate from live address-space snapshots. */
enum { MAX_EXITED = 32 };
struct result { int pid, group, status; };
static struct exits {
    unsigned count;
    struct result item[MAX_EXITED];
} exited[RUNTIME_MAX_PARENTS + 1];
static int restarting;
static char executable[512] = INIT_PATH;
extern const unsigned char _binary_applets_bin_start[], _binary_applets_bin_end[];

int process_id(void) { return pid; }
int process_parent_id(void) { return depth ? parents[depth - 1].pid : 0; }
const char *process_path(void) { return executable; }
const char *process_init_path(void) { return depth ? parents[0].path : executable; }
int process_wants_reboot(void) { return restarting; }

static int new_pid(void)
{
    for (;;) {
        int candidate = next_pid++;
        if (next_pid > 32767) next_pid = 2;
        if (candidate == pid) continue;
        unsigned i = 0;
        while (i < depth && parents[i].pid != candidate) ++i;
        if (i < depth) continue;
        int taken = 0;
        for (i = 0; i <= depth; ++i)
            for (unsigned j = 0; j < exited[i].count; ++j)
                if (exited[i].item[j].pid == candidate) taken = 1;
        if (!taken) return candidate;
    }
}

static long fork_child(struct regs *r)
{
    if (depth == RUNTIME_MAX_PARENTS || exited[depth].count == MAX_EXITED) return -11;
    int rc = runtime_save();
    if (rc < 0) return rc;
    vfs_save();
    struct suspended *p = &parents[depth];
    p->frame = *r;
    __asm__ volatile ("fxsave64 %0" : "=m"(p->fx));
    strcpy(p->path, executable);
    p->pid = pid;
    pid = new_pid();
    exited[++depth].count = 0;
    return 0;
}

static void finish(struct regs *r, int status)
{
    if (!depth) {
        runtime_unmap_fb();
        vfs_close_all();
        console_write("\nPID 1 exited. Usherb recovery console.\n");
        shell_run();
        machine_halt();
    }
    int group = runtime_pgid();
    runtime_restore();
    vfs_restore();
    struct suspended *p = &parents[--depth];
    strcpy(executable, p->path);
    __asm__ volatile ("fxrstor64 %0" :: "m"(p->fx) : "memory");
    *r = p->frame;
    struct exits *q = &exited[depth];
    q->item[q->count++] = (struct result){ pid, group, status };
    r->rax = pid;
    pid = p->pid;
}

/* Only a failed user child can be discarded. The saved parent syscall
 * frame, address space and file table are restored exactly as on exit. */
void process_fault(unsigned vector)
{
    if (!depth) return;
    unsigned signal;
    switch (vector) {
    case 0: case 16: case 19: signal = 8; break; /* SIGFPE */
    case 6: signal = 4; break;                   /* SIGILL */
    case 12: case 13: case 14: signal = 11; break;
    case 17: signal = 7; break;
    default: return;
    }
    struct regs saved;
    console_write("\nUser program stopped: ");
    console_write(executable);
    console_write("\n");
    finish(&saved, signal);
    resume_parent(&saved);
}

static long wait_child(long pid, unsigned long status, unsigned long usage)
{
    struct exits *q = &exited[depth];
    for (unsigned i = 0; i < q->count; ++i) {
        struct result child = q->item[i];
        if ((pid > 0 && child.pid != pid) ||
            (!pid && child.group != runtime_pgid()) ||
            (pid < -1 && child.group != -pid)) continue;
        if ((status && !user_writable(status, sizeof(int))) ||
            (usage && !user_writable(usage, 144))) return -14;
        if (status) *(int *)status = child.status;
        if (usage) memset((void *)usage, 0, 144);
        for (++i; i < q->count; ++i) q->item[i - 1] = q->item[i];
        --q->count;
        return child.pid;
    }
    return -10; /* ECHILD */
}

/* runit polls a nonblocking self-pipe before waitpid(WNOHANG). A child
 * that has already exited interrupts the wait, without a 14 second delay.
 * No general sleeping scheduler or asynchronous signal injection yet. */
static long poll_read(unsigned long addr, unsigned long n, unsigned long timeout)
{
    struct poll_fd { int fd; short events, revents; } *fds = (void *)addr;
    if (n > 256) return -22;
    if (n && !user_writable(addr, n * sizeof(*fds))) return -14;
    unsigned long start = timeout ? net_millis() : 0;
    for (;;) {
        int ready = 0;
        for (unsigned i = 0; i < n; ++i) {
            struct poll_fd *p = &fds[i];
            p->revents = p->fd < 0 ? 0 : vfs_poll(p->fd, p->events);
            if (p->revents) ++ready;
        }
        if (ready || !timeout) return ready;
        if (exited[depth].count) return -4; /* EINTR */
        /* One extra tick accounts for the fractional first millisecond. */
        unsigned long elapsed = net_millis() - start;
        if (elapsed > timeout) return 0;
        if (timeout - elapsed > 55)
            __asm__ volatile ("sti; hlt; cli" ::: "memory");
        else
            __asm__ volatile ("pause");
    }
}

static long ppoll_read(unsigned long addr, unsigned long n, unsigned long ts,
                       unsigned long mask, unsigned long mask_size)
{
    if (mask) {
        if (mask_size != sizeof(unsigned long)) return -22;
        if (!user_ok(mask, mask_size)) return -14;
        /* Cannot atomically replace a signal mask in the synchronous runtime. */
        return -38;
    }
    if (!ts) return poll_read(addr, n, ~0UL);
    long time[2];
    if (!user_ok(ts, sizeof time)) return -14;
    memcpy(time, (const void *)ts, sizeof time);
    if (time[0] < 0 || (unsigned long)time[1] >= 1000000000) return -22;
    if ((unsigned long)time[0] > (~0UL - 1000) / 1000) return -75;
    return poll_read(addr, n, time[0] * 1000UL + (time[1] + 999999) / 1000000);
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
        int rc = shell ? launch_bash(argc, vec[0], vec[1]) :
                        launch_program(path, argc, vec[0], vec[1]);
        strcpy(executable, previous); /* exec only returns on failure */
        return rc;
    }
    unsigned match = 0;
    while (names[match] && strcmp(names[match], cmd)) ++match;
    if (!names[match]) return -8;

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
    runtime_unmap_fb();
    vfs_exec();
    strcpy(executable, path);
    memcpy((void *)TOOLS, _binary_applets_bin_start, length);
    char **args = (char **)TOOL_ARG;
    char *text = (char *)(args + argc + 1);
    memcpy(text, strings, used);
    for (unsigned i = 0; i < argc; ++i) args[i] = text + offsets[i];
    args[argc] = NULL;
    *r = (struct regs){.rdi = argc, .rsi = TOOL_ARG, .rcx = TOOLS,
                       .rsp = TOOL_TOP - 8, .r11 = 2};
    return 0;
}

void syscall_dispatch(struct regs *r)
{
    long nr = r->rax;
    unsigned long a = r->rdi, b = r->rsi, c = r->rdx;
    unsigned long d = r->r10, e = r->r8, f = r->r9;
    long rc;
    switch (nr) {
    case SYS_ONLINE: rc = online_call(a, b, c); break;
    case 7: rc = poll_read(a, b, (int)c < 0 ? ~0UL : (unsigned)c); break;
    case 271: rc = ppoll_read(a, b, c, d, e); break;
    case 56: /* glibc fork uses clone with SIGCHLD and child TID flags */
        if ((a & ~0x01200000UL) != 17 || b) { rc = -22; break; }
        if ((a & 0x01000000) && !user_writable(d, 4)) { rc = -14; break; }
        rc = fork_child(r);
        if (!rc && (a & 0x01000000)) *(int *)d = pid;
        break;
    case 57: case 58: rc = fork_child(r); break;
    case 59: rc = exec_tool(r); break;
    case 60: case 231: finish(r, (a & 255) << 8); return;
    case 61: rc = wait_child((int)a, b, d); break;
    case 162: rc = 0; break; /* sync: block writes already flushed */
    case 169: { /* Linux reboot, including runit's startup CAD_OFF */
        if ((unsigned)a != 0xfee1dead || ((unsigned)b != 672274793 &&
            (unsigned)b != 85072278 && (unsigned)b != 369367448 &&
            (unsigned)b != 537993216)) { rc = -22; break; }
        unsigned op = (unsigned)c;
        if (!op) { rc = 0; break; }
        if (op != 0x01234567 && op != 0xcdef0123 && op != 0x4321fedc) {
            rc = -22; break;
        }
        if (depth && strcmp(executable, INIT_PATH)) {
            /* With synchronous fork the only running subtree is the
               foreground stage. Return its completion to PID 1 so that
               runit executes stage 3 before its final reboot syscall. */
            restarting = op == 0x01234567;
            while (depth) finish(r, 0);
            return;
        }
        if (op == 0x01234567 || restarting) machine_reboot();
        console_write("Usherb halted.\n");
        machine_halt();
    }
    default:
        rc = vfs_call(nr, a, b, c, d, e, f);
        if (rc == -38) rc = runtime_call(nr, a, b, c, d, e, f);
    }
    r->rax = (unsigned long)rc;
}
