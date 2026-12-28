/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/* Adapted from Linux v6.8 include/uapi/linux/un.h. Usherb provides the
 * 16-bit x86 family field itself and does not implement SIOCUNIXFILE.
 * https://github.com/torvalds/linux/blob/v6.8/include/uapi/linux/un.h */
#ifndef USHERB_UNIX_ABI_H
#define USHERB_UNIX_ABI_H
#define UNIX_PATH_MAX 108
struct sockaddr_un {
    uint16_t sun_family;
    char sun_path[UNIX_PATH_MAX];
};
#endif
