/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_PACKAGES_H
#define USHERB_PACKAGES_H

int pkg_init(void);
int pkg_mount(void);
int pkg_installed(const char *name);
unsigned char *pkg_buffer(unsigned *limit);
int pkg_store(unsigned length, const char *name);
const unsigned char *pkg_lookup(const char *path, unsigned long *size);
int pkg_is_dir(const char *path);
int pkg_exec(const char *path);
void pkg_list(const char *dir, void (*emit)(const char *, int));

#endif
