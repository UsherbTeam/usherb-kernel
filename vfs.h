/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_VFS_H
#define USHERB_VFS_H

#ifdef NATIVE_DESKTOP
#include "arch.h"
#define VFS_SLOTS 384
#define VFS_FD_LIMIT 512
/* Slot zero is the permanent initial mount tree. Clone prepares a private
   tree before publication, leaving dst unused on error. Destroy also
   handles a prepared tree when a later step in fork fails. */
#define VFS_MNT_LIMIT 8
int vfs_mount_clone(unsigned dst, unsigned src, int lock_inherited);
void vfs_mount_destroy(unsigned slot);
/* Supervisor identity map after the E820 and high RAM alias tables.
   IPC queues occupy [512,544), file tables [544,551), the expanded
   Home inode pages [551,568) and indexes [568,570) MiB. */
#define VFS_IPC_START   (512UL << 20)
#define VFS_FILES_START (544UL << 20)
#define VFS_HOME_START  (551UL << 20)
#define VFS_IPC_END     (NATIVE_IPC_END_MIB * (1UL << 20))
/* Physical backing shared by memfd and SysV, before the private frame pool. */
#define VFS_SHM_END   (VFS_IPC_END + NATIVE_SHM_SIZE_MIB * (1UL << 20))
#define VFS_SHM_OFFSET_BITS 27
#define VFS_SHM_OBJECT_MAX (1U << VFS_SHM_OFFSET_BITS)
unsigned long vfs_shm_used_bytes(void);
int vfs_is_home(int fd);
int vfs_is_tmpfs(int fd);
int vfs_mount_noexec(int fd);
unsigned long vfs_shm_key(int id, unsigned long physical);
#if defined(NATIVE_DESKTOP) && defined(NATIVE_DIAGNOSTICS)
unsigned vfs_shm_category(int id);
#endif
int vfs_shm_page_owner(unsigned long frame);
/* A private copy must retain this restriction independently of its fd. */
int vfs_memfd_noexec(int fd);
/* Borrowed until close. Pin the returned SHM ID before replacing the VM. */
int vfs_exec_memfd(int fd, const unsigned char **image, unsigned long *bytes);
int vfs_installed32(const char *path);
/* Capture the successful executable lookup before PT_INTERP changes
   the last resolved mount. Publish only at vfs_exec(). */
void vfs_stage_exec_mount(const char *path);
int vfs_interp_snapshot(const char *requested, unsigned elf_class, int *slot,
                        const unsigned char **image, unsigned long *bytes);
int vfs_runtime_shell(const char *path, const char *requested);
int vfs_snapshot32(const char *path, const unsigned char **image, unsigned long *bytes);
/* Borrowed during one non-preemptible syscall only. No scheduling,
   unmapping or resizing of the overlay until the last read completes. */
struct home_view {
    unsigned inode;
    int writer;
    unsigned long key;
};
int vfs_home_view(int fd, int reuse, struct home_view *view);
long vfs_read_view(const struct home_view *view, unsigned long offset,
                   void *target, unsigned long length);
#else
#define VFS_SLOTS 8
#define VFS_FD_LIMIT 256
#endif
/* Internal scheduler sentinel. Never return this value to userspace. */
#define VFS_RETRY (-4096)

int vfs_init(void);
/* Clone into an unused slot without switching away from the caller. */
void vfs_fork(unsigned slot);
#ifdef NATIVE_DESKTOP
int vfs_chrooted(void);
void vfs_copy_fs(unsigned parent);
#endif
/* Threads share their leader's descriptor and cwd context. Initialize
 * only the new TID's proc metadata, then switch using the leader slot. */
void vfs_thread(unsigned slot);
void vfs_switch(unsigned leader_slot);
/* A blocking retry must still refer to the same open description. */
unsigned long vfs_fd_token(int fd);
/* Clear any held SCM_RIGHTS, FIFO open or queued SysV semaphore wait
 * on completion, timeout, interruption or task exit.
 * Use the calling thread's scheduler slot, not its shared fd-table slot. */
void vfs_release_send(unsigned slot);
void vfs_exec(void);
void vfs_close_all(void);
const char *vfs_cwd(void);
int vfs_resolve(const char *arg, char *out); /* out must hold 512 bytes */
int vfs_list(const char *path, void (*emit)(const char *name, int is_dir));
void vfs_output(int fd, const char *text);
/* Borrowed source for an immediate MAP_PRIVATE copy. */
int vfs_is_package(int fd);
const unsigned char *vfs_mapping(int fd, unsigned long *size);
/* Access bits for a framebuffer fd: read = 1, write = 2, other fd = 0. */
int vfs_framebuffer(int fd);
/* A borrowed ID is valid while fd is open. Pin each mapping separately
 * (including inherited mappings) until munmap, exec or exit. */
int vfs_shm_get(int fd, unsigned long *physical, unsigned long *length);
#ifdef NATIVE_DESKTOP
int vfs_is_segment(unsigned slot);
int vfs_shm_anonymous(unsigned long length, unsigned long *physical);
int vfs_shm_home(int fd, unsigned long needed, unsigned long *physical, unsigned long *bytes);
int vfs_home_writer(int id, int fd);
int vfs_home_remap(int id, unsigned long physical, unsigned long length, int writable);
void vfs_home_writer_ref(int id);
void vfs_home_writer_put(int id, int flushed);
int vfs_home_flush(int id);
int vfs_home_sync(void);
#endif
/* Store this access restriction with the mapping. It survives close(fd)
 * and is independent of the object-wide seals checked below. */
int vfs_shm_readonly(int fd);
int vfs_shm_writable(int id);
/* An existing writable mapping can survive F_SEAL_FUTURE_WRITE. */
int vfs_shm_new_writer(int id);
/* Test a proposed mapping against the pinned object's current file size,
 * even after the creating descriptor has been closed or reused. */
int vfs_shm_range(int id, unsigned long physical, unsigned long length);
void vfs_shm_ref(int id);
void vfs_shm_put(int id);
/* Poll without consuming input events. Return 1 for data or EOF, 0 for idle,
 * or a negative errno for a closed fd or unavailable device. */
int vfs_readable(int fd);
short vfs_poll(int fd, short events);
/* Nonblocking readiness scan. The scheduler handles the timeout. */
int vfs_epoll(int fd, unsigned long dst, int maxevents);
#ifdef NATIVE_DESKTOP
int vfs_read_idle(unsigned leader, int fd, unsigned long token);
int vfs_epoll_idle(unsigned leader, int fd, unsigned long token);
int vfs_poll_idle(unsigned leader, int fd, short events);
#endif
long vfs_call(long nr, unsigned long a, unsigned long b, unsigned long c,
              unsigned long d, unsigned long e, unsigned long f);

#endif
