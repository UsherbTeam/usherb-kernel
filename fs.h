/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_FS_H
#define USHERB_FS_H

#define FS_MAX_FILE 1024

/* Paths are absolute and normalized. Zero means success, negatives are errors. */
int fs_mount(void);
#ifdef NATIVE_DESKTOP
int fs_space(unsigned long *blocks, unsigned long *available, unsigned long *files,
             unsigned long *free_files);
#endif
int fs_ino(const char *path); /* positive ext2 inode number or a negative error */
int fs_is_dir(const char *path);
int fs_list(const char *path, void (*emit)(const char *name, int is_dir));
int fs_read(const char *path, char *out); /* needs FS_MAX_FILE + 1 bytes */
int fs_write(const char *path, const char *text);
int fs_touch(const char *path);
int fs_mkdir(const char *path);
int fs_remove(const char *path);
const char *fs_error(int code);

#endif
