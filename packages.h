/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_PACKAGES_H
#define USHERB_PACKAGES_H

int pkg_init(void);
const unsigned char *pkg_lookup(const char *path, unsigned long *size);
int pkg_is_dir(const char *path);
int pkg_exec(const char *path);
void pkg_list(const char *dir, void (*emit)(const char *, int));

#endif
