/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_HOME_H
#define USHERB_HOME_H

/* 1 mounted, 0 absent, -1 bad volume. Paths are absolute and normalized. */
int home_mount(void);
unsigned home_block_size(void);
unsigned home_capacity(void);
unsigned home_free_inodes(void);
unsigned home_listing_id(void);
int home_is_link(unsigned id);
int home_extended(void); /* M3 and M4 have persisted links, timestamps and short blocks. */
int home_symlink(const char *p, const char *target);
int home_readlink(const char *p, char target[512]);
long home_seek(const char *p, long pos, int whence);
void home_times(unsigned id, unsigned long times[6]);
int home_utimes(const char *p, const unsigned long times[4], unsigned mask);
/* Linux st_blocks counts allocated 512-byte sectors, excluding sparse holes. */
unsigned home_sectors(unsigned id);
int home_path(const char *p);
/* Physical paths for the trusted session setup, never supplied by a game. */
int home_game_path(char *dest, unsigned cap, const char *path, unsigned app);
/* All other operations return negative Linux errno on failure.
   stat returns 1 for directories, 0 for regular files. */
int home_stat(const char *p, unsigned long *size);
/* home_ino and home_listing_id identify the shared inode, never a hardlink
   name slot. M3 and M4 support hardlinks to regular files. */
int home_ino(const char *p);
/* Nonzero only for a live M3/M4 regular file. Never persisted. */
unsigned long home_image_key(unsigned id);
unsigned home_nlink(unsigned id);
int home_link(const char *old, const char *to);
unsigned home_mode(unsigned id);
/* 0 for a marked session directory, -EEXIST for any unmarked entry.
   Only create a missing directory on an explicit first session request. */
int home_session_dir(const char *p, int create);
int home_chmod(const char *p, unsigned mode);
int home_create(const char *p, int directory, unsigned mode);
int home_unlink(const char *p, int directory);
/* Count independent open descriptions, not dup/fork references. */
int home_detach_dir(const char *p, unsigned id, unsigned opens);
void home_put_dir(unsigned id);
int home_rename(const char *old, const char *to);
int home_truncate(const char *p, unsigned long size);
int home_allocate(const char *p, unsigned long offset, unsigned long length);
long home_read(const char *p, unsigned long offset, void *data, unsigned long bytes);
/* Kernel-only. The caller must own a live inode pin from a Home mapping. */
long home_pinned_size(unsigned id);
long home_pinned_read(unsigned id, unsigned long offset, void *data, unsigned long bytes);
long home_write(const char *p, unsigned long offset, const void *data, unsigned long bytes);
int home_list(const char *p, void (*emit)(const char *, int));
unsigned long home_free(void);
#endif
