/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_SESSION_FILTER_H
#define USHERB_SESSION_FILTER_H
/* Applied in the unprivileged client/game launcher before running any
 * vendor code. Preserve the normal IPC, namespace and mount calls used by
 * Bubblewrap and Wine. Redundant with the kernel's profile boundary for
 * direct console/administrative access. Never silently continue on error.
 *
 * Linux v6.12 arch/x86/entry/syscalls/syscall_{64,32}.tbl. A 64-bit
 * supervisor can run a 32-bit updater and restart into a 64-bit client.
 * Always dispatch on the actual syscall architecture first. */
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "../desktop.h"

static inline int session_filter(void)
{
#define DENY(n) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (n), 0, 1), \
                BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)
#define FIELD(member) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, member))
#define END BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
    static const struct sock_filter rules_x64[] = {
        FIELD(nr),
        DENY(101), DENY(310), DENY(311), DENY(312), DENY(438), /* process inspection */
        DENY(169), DENY(172), DENY(173), /* reboot, I/O privilege, I/O permissions */
        DENY(175), DENY(176), DENY(313), DENY(246), DENY(320), /* modules, kexec */
        DENY(298), DENY(304), DENY(321), /* perf, open_by_handle_at, bpf */
        DENY(USHERB_ENTER_CONSOLE), DENY(USHERB_ENTER_WINDOW),
        DENY(USHERB_ENTER_STEAM_WINDOW), DENY(USHERB_ENTER_GAME_WINDOW),
        DENY(USHERB_ENTER_PLAY_WINDOW), DENY(USHERB_PLAY_APPROVE),
        DENY(USHERB_RUNTIME_STAGE),
        DENY(USHERB_PLAY_APPROVE_FOLDER), DENY(USHERB_PLAY_APPROVE_NET),
        END
    };
    static const struct sock_filter rules_ia32[] = {
        FIELD(nr),
        DENY(26), DENY(347), DENY(348), DENY(349), DENY(438),
        DENY(88), DENY(110), DENY(101),
        DENY(128), DENY(129), DENY(350), DENY(283),
        DENY(336), DENY(342), DENY(357),
        END
    };
#define COUNT_FILTER(tab) (sizeof(tab) / sizeof((tab)[0]))
    _Static_assert(COUNT_FILTER(rules_x64) < 255, "compat jump");
    struct sock_filter code[4 + COUNT_FILTER(rules_x64) + COUNT_FILTER(rules_ia32)] = {
        FIELD(arch),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 2, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_I386, 1 + COUNT_FILTER(rules_x64), 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS)
    };
    for (unsigned i = 0; i < COUNT_FILTER(rules_x64); ++i) code[4 + i] = rules_x64[i];
    for (unsigned i = 0; i < COUNT_FILTER(rules_ia32); ++i)
        code[4 + COUNT_FILTER(rules_x64) + i] = rules_ia32[i];
    struct sock_fprog program = {COUNT_FILTER(code), code};
#undef COUNT_FILTER
#undef END
#undef FIELD
#undef DENY
    return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
           syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program) ||
           prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1 ||
           prctl(PR_GET_SECCOMP, 0, 0, 0, 0) != SECCOMP_MODE_FILTER;
}
#endif
