/* SPDX-License-Identifier: GPL-2.0-only */
/* Single CPU, one foreground child. No simultaneous execution: fork snapshots
 * the parent, runs the child first and resumes the parent at child exit. */
#include "arch.h"
#include "packages.h"
#include "online.h"
#include "kernel.h"
#include "runtime.h"
#include "vfs.h"
#include "string.h"

#define MIB (1024UL * 1024)
#define TOOLS (82 * MIB)
#define TOOL_ARG (TOOLS + 0x10000)
#define TOOL_TOP (83 * MIB)
#define MAX_ARGS 64

static struct regs parent;
static unsigned char fx[512] __attribute__((aligned(16)));
static int child, pending, wait_status;
extern const unsigned char _binary_applets_bin_start[], _binary_applets_bin_end[];

int process_id(void) { return child ? 2 : 1; }

static char executable[512] = "/bin/bash", parent_exe[512];

const char *process_path(void) { return executable; }

static long fork_child(struct regs *r)
{
    if (child || pending) return -11;
    parent = *r;
    __asm__ volatile ("fxsave64 %0" : "=m"(fx));
    runtime_save();
    vfs_save();
    strcpy(parent_exe, executable);
    child = 1;
    return 0;
}

static void finish(struct regs *r, unsigned code)
{
    if (!child) {
        runtime_unmap_fb();
        vfs_close_all();
        console_write("\nBash exited. Usherb recovery console.\n");
        shell_run();
        machine_halt();
    }
    runtime_restore();
    vfs_restore();
    strcpy(executable, parent_exe);
    __asm__ volatile ("fxrstor64 %0" :: "m"(fx) : "memory");
    *r = parent;
    r->rax = 2;
    child = 0;
    pending = 1;
    wait_status = (code & 255) << 8;
}

/* Only a failed user child can be discarded. The saved Bash syscall
 * frame, address space and file table are restored exactly as on exit. */
void process_fault(unsigned vector)
{
    if (!child) return;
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
    finish(&saved, 0);
    wait_status = signal;
    resume_parent(&saved);
}

static long wait_child(long pid, unsigned long status, unsigned long usage)
{
    if (child || !pending || (pid > 0 && pid != 2)) return -10;
    if ((status && !user_writable(status, sizeof(int))) ||
        (usage && !user_writable(usage, 144))) return -14;
    if (status) *(int *)status = wait_status;
    if (usage) memset((void *)usage, 0, 144);
    pending = 0;
    return 2;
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
        if (shell && argc == 1) vec[0][argc++] = "--noediting";
        char previous[512];
        strcpy(previous, executable);
        strcpy(executable, path);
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
    case 56: /* glibc fork uses clone with SIGCHLD and child TID flags */
        if ((a & ~0x01200000UL) != 17 || b) { rc = -22; break; }
        if ((a & 0x01000000) && !user_writable(d, 4)) { rc = -14; break; }
        rc = fork_child(r);
        if (!rc && (a & 0x01000000)) *(int *)d = 2;
        break;
    case 57: case 58: rc = fork_child(r); break;
    case 59: rc = exec_tool(r); break;
    case 60: case 231: finish(r, a); return;
    case 61: rc = wait_child((int)a, b, d); break;
    case 169:
        if ((unsigned)a != 0xfee1dead || b != 672274793) { rc = -22; break; }
        if ((unsigned)c == 0x01234567) machine_reboot();
        if ((unsigned)c == 0xcdef0123) machine_halt();
        rc = -22;
        break;
    default:
        rc = vfs_call(nr, a, b, c, d, e, f);
        if (rc == -38) rc = runtime_call(nr, a, b, c, d, e, f);
    }
    r->rax = (unsigned long)rc;
}
