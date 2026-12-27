/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_VFS_H
#define USHERB_VFS_H

#define VFS_MAX_PARENTS 5

int vfs_init(void);
void vfs_save(void);
void vfs_exec(void);
void vfs_restore(void);
void vfs_close_all(void);
const char *vfs_cwd(void);
int vfs_resolve(const char *arg, char *out); /* out must hold 512 bytes */
int vfs_list(const char *path, void (*emit)(const char *name, int is_dir));
void vfs_output(int fd, const char *text);
const unsigned char *vfs_mapping(int fd, unsigned long *size);
/* Access bits for a framebuffer fd: read = 1, write = 2, other fd = 0. */
int vfs_framebuffer(int fd);
/* Poll without consuming input events. Return 1 for data or EOF, 0 for idle,
 * or a negative errno for a closed fd or unavailable device. */
int vfs_readable(int fd);
short vfs_poll(int fd, short events);
long vfs_call(long nr, unsigned long a, unsigned long b, unsigned long c,
              unsigned long d, unsigned long e, unsigned long f);

#endif
