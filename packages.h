/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_PACKAGES_H
#define USHERB_PACKAGES_H

#define PKG_CACHE_DIR "/var/cache/usherb/"
#define PKG_DEB_SUFFIX ".deb"
#define PKG_ARCH_SUFFIX ".pkg.tar.zst"

int pkg_valid_name(const char *name, unsigned length);
int pkg_init(void);
int pkg_mount(void);
#ifdef NATIVE_DESKTOP
/* Optional IDE 1:1, after mapping [2048, 2880) MiB supervisor-only.
   Positive file count, zero for absent hardware, -1 for an invalid image. */
int pkg_native_mount(void);
void pkg_native_space(unsigned long *blocks, unsigned long *files);
int pkg_approved_interpreter(unsigned elf_class, const unsigned char digest[32]);
int pkg_approved_tool(const char *tool, const unsigned char digest[32]);
int pkg_approved_elf(unsigned elf_class, const unsigned char digest[32]);
unsigned pkg_native_ino(const char *path);
unsigned pkg_native_listing_ino(void);
void pkg_desktop_list(void);
#endif
int pkg_installed(const char *name);
unsigned char *pkg_buffer(unsigned *limit);
int pkg_store(unsigned length, const char *name);
int pkg_store_cache(unsigned length, const char *path);

/* The read-only VFS view includes BusyBox fallbacks when the boot image
 * supplies BusyBox. They are never installed packages or catalog entries. */
const unsigned char *pkg_lookup(const char *path, unsigned long *size);
int pkg_is_dir(const char *path);
/* File presence and size without pulling large objects into the cache. */
int pkg_stat(const char *path, unsigned long *size);
int pkg_exec(const char *path);
void pkg_list(const char *dir, void (*emit)(const char *, int));

#endif
