/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_RUNTIME_H
#define USHERB_RUNTIME_H
#include "desktop.h"

#ifdef NATIVE_DESKTOP
int process_uid(void);
enum { PID_MAX_DEPTH = 32 };
unsigned process_pid_serial(unsigned slot);
unsigned process_ns_pids(unsigned slot, unsigned ids[PID_MAX_DEPTH + 1]);
unsigned process_netns(void);
unsigned process_net_serial_at(unsigned slot);
const char *process_exec_path_at(unsigned slot);
int process_pid_for(unsigned viewer, int pid);
int process_local_pid(int pid);
int process_global_pid(int pid);
int process_private_tmp(void);
int process_console_user(void);
enum desktop_domain { DOMAIN_USER, DOMAIN_STEAM, DOMAIN_GAME };
int process_domain(void);
/* Nonzero only within a confirmed, app-specific game session. */
unsigned process_game_app(void);
static inline int process_steam(void) { return process_domain() == DOMAIN_STEAM; }
static inline int process_game(void) { return process_domain() == DOMAIN_GAME; }
int process_permits(unsigned slot);
int process_peer(unsigned slot);
/* Internal keys only. Never return one as a Unix UID. */
static inline int process_ipc_owner(void)
{
    return process_game() ? GAME_IPC_OWNER : process_steam() ? STEAM_IPC_OWNER : process_uid();
}
static inline int ipc_linux_uid(int owner)
{
    return owner == STEAM_IPC_OWNER || owner == GAME_IPC_OWNER ? DESKTOP_UID : owner;
}
static inline const char *profile_home(void)
{
    return process_game() ? GAME_HOME : process_steam() ? STEAM_HOME : DESKTOP_HOME;
}
static inline const char *profile_tmp(void)
{
    return process_game() ? GAME_TMP : process_steam() ? STEAM_TMP : DESKTOP_TMP;
}
static inline const char *profile_run(void)
{
    return process_game() ? GAME_RUN_STORE : process_steam() ? STEAM_RUN_STORE : DESKTOP_RUN_STORE;
}
enum userns_field { NS_UID_MAP = 1, NS_GID_MAP, NS_SETGROUPS };
unsigned long process_userns(unsigned slot);
unsigned process_mntns(void);
int process_mnt_admin(void);
int process_chroot_admin(void);
void runtime_child_tls(unsigned slot, unsigned long tls);
void runtime_share_umask(unsigned parent);
unsigned long process_mnt_serial(void);
unsigned long process_mnt_serial_at(unsigned slot);
int userns_can_write(unsigned slot);
unsigned userns_read_field(unsigned slot, enum userns_field field);
unsigned userns_read_parent(unsigned slot, enum userns_field field);
int userns_write_field(unsigned slot, enum userns_field field, unsigned inside,
                       unsigned parent, unsigned count);
void process_userns_exec(void);
int process_nice(unsigned slot);
void process_filter_status(unsigned slot, unsigned *nnp, unsigned *depth);
unsigned process_map_id(unsigned kernel_id, int group);
int process_id_matches(unsigned id, int group);
#else
static inline int process_local_pid(int pid) { return pid; }
static inline int process_global_pid(int pid) { return pid; }
static inline unsigned process_netns(void) { return 0; }
static inline int process_uid(void) { return 0; }
static inline int process_permits(unsigned slot) { (void)slot; return 1; }
static inline int process_peer(unsigned slot) { (void)slot; return 1; }
static inline int process_ipc_owner(void) { return 0; }
static inline int process_steam(void) { return 0; }
static inline unsigned process_map_id(unsigned id, int group) { (void)group; return id; }
static inline int process_id_matches(unsigned id, int group) { (void)group; return !id; }
static inline int process_uid_at(unsigned slot) { (void)slot; return 0; }
#endif

#ifdef NATIVE_DESKTOP
#define RUNTIME_SLOTS 384
unsigned runtime_umask(void);
unsigned long runtime_realtime_ms(void);
void runtime_memory(unsigned long *total, unsigned long *free_bytes);
long runtime_sysinfo32(unsigned long addr);

struct regs;
/* Real, effective, saved and filesystem IDs all share the same value.
 * The desktop session has one primary group and no supplementary groups. */
int process_uid_at(unsigned slot);
int runtime_private_vm(void);
int runtime_dumpable(unsigned leader);
void runtime_set_dumpable(int enabled);
/* Retarget every shared mapping of an object before its old extent is freed. */
int runtime_move_shared(int id, unsigned aliases, unsigned long from,
                        unsigned long to, unsigned long bytes);
int runtime_is_compat(void);
int task_socket_expired(unsigned long ms);
long task_linger(unsigned long key, unsigned long ms);
int vfs_clear_profile_ipc(int domain);
int vfs_enter_desktop(int surface, int input, int console, int domain, unsigned app,
                      int transfer_fd);
int vfs_play_image(int fd, const unsigned char **bytes, unsigned long *size);
int vfs_play_pin(int fd);
void vfs_play_drop(void);
void vfs_play_claim(void);
/* Linux x86-64 siginfo_t. SI_TKILL shares the PID/UID prefix with SIGCHLD. */
struct child_info {
    int signo, error, code, padding;
    int pid, uid, status, reserved;
    unsigned long user_time, system_time, unused[10];
};
_Static_assert(sizeof(struct child_info) == 128, "x86-64 siginfo");
void runtime_queue_child(unsigned parent, const struct child_info *info);
int runtime_queue_cancel(unsigned slot);
int runtime_queue_async(unsigned group, unsigned thread, unsigned sig);
int runtime_signalfd(unsigned long mask, struct child_info *out);
int runtime_signal_ready(unsigned slot);
int runtime_wait_mask(unsigned long set, unsigned long bytes, int packed);
int runtime_deliver_signal(struct regs *frame);
int runtime_sigreturn(struct regs *frame);
int runtime_seccomp_trap(struct regs *frame, unsigned data);
/* Called from the page-fault gate. Return 1 only for a valid demand page. */
int runtime_fault(unsigned long addr, unsigned long error);
int runtime_exec_room(unsigned long bytes);
int runtime_has_nx(void);
/* Native i386: private DSO mappings, interpreter, program and heap must
   fit below the existing user stack. Static executables retain their
   original full image range and do not get a dynamic mmap arena. */
#define ELF32_MAP_LOW      (4UL << 20)
#define ELF32_LD_LOW       (80UL << 20)
#define ELF32_LD_END       (88UL << 20)
#define ELF32_APP_LOW      (96UL << 20)
#define ELF32_APP_END      (152UL << 20)
#define ELF32_HEAP_END     (172UL << 20)
#define ELF32_STACK_BOTTOM (180UL << 20)
long runtime_getrlimit32(unsigned long resource, unsigned long addr, int legacy);
long runtime_sigaltstack(unsigned long set, unsigned long get, unsigned long sp);
int runtime_stack_map(unsigned long *start, unsigned long *end);
void process_exec_commit(void);
void runtime_init32(void);
void runtime_finish32(unsigned long heap_start, int direct_loader);
#else
#define RUNTIME_SLOTS 8
#endif

/* Linux x86-64 register order. Negative results are Linux error numbers. */
long runtime_call(long nr, unsigned long a, unsigned long b, unsigned long c,
                  unsigned long d, unsigned long e, unsigned long f);
void runtime_init(void);
void runtime_unmap_fb(void);
void runtime_fb_damage(void);
void runtime_unmap_shared(void);
/* After runtime_init, clear memory before installing ELF images or stack.
   If a caller already zeroed the full region use runtime_user_zeroed instead. */
void runtime_clear_user(void);
void runtime_user_zeroed(void);
/* Slot zero starts on first init. Fork keeps the parent active. Drop the
   active slot only on exit, then switch to a live task before user return.
   Pass RUNTIME_SLOTS for a task with no live parent. */
/* Native vfork shares only memory. The caller stays suspended until the
   child releases that reference by exec or exit. */
int runtime_fork(unsigned slot, int child_pid, unsigned long clear_tid, int share_vm);
/* Each thread has a scheduler slot. Sharing the owner's memory does not
   allocate a second set of pages. Use ~0UL for inherited FS. */
void runtime_clone_thread(unsigned slot, int tid, unsigned long tls, unsigned long clear_tid);
void runtime_thread_exit(void);
void runtime_switch(unsigned slot);
void runtime_cpu_pause(void);
void runtime_cpu_resume(void);
void runtime_drop(unsigned parent_slot);
int runtime_no_zombie(unsigned parent);
int runtime_disposition(unsigned slot, unsigned sig);
int runtime_pgid(void);
int runtime_group(unsigned slot, int session);
int runtime_sid(void);
int user_ok(unsigned long addr, unsigned long size);
int user_writable(unsigned long addr, unsigned long size);
int user_str(unsigned long addr, unsigned long max);

#endif
