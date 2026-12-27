/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_HOME_H
#define USHERB_HOME_H

/* 1 mounted, 0 absent, -1 bad volume. Paths are absolute and normalized. */
int home_mount(void);
unsigned home_block_size(void);
/* Linux st_blocks counts allocated 512-byte sectors, excluding sparse holes. */
unsigned home_sectors(unsigned id);
int home_path(const char *p);
/* All other operations return negative Linux errno on failure.
   stat returns 1 for directories, 0 for regular files. */
int home_stat(const char *p, unsigned long *size);
int home_ino(const char *p);
unsigned home_mode(unsigned id);
/* 0 for a marked session directory, -EEXIST for any unmarked entry.
   Only create a missing directory on an explicit first session request. */
int home_session_dir(const char *p, int create);
int home_chmod(const char *p, unsigned mode);
int home_create(const char *p, int directory, unsigned mode);
int home_unlink(const char *p, int directory);
int home_rename(const char *old, const char *to);
int home_truncate(const char *p, unsigned long size);
long home_read(const char *p, unsigned long offset, void *data, unsigned long bytes);
long home_write(const char *p, unsigned long offset, const void *data, unsigned long bytes);
int home_list(const char *p, void (*emit)(const char *, int));
unsigned long home_free(void);
#endif
