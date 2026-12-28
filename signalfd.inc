/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c for native x86-64/i386.
 * Adapted from Linux v6.12 fs/signalfd.c (GPL-2.0)
 * Copyright (C) 2003 Linus Torvalds, changes by Davide Libenzi in 2007.
 * Wire layout from include/uapi/linux/signalfd.h (GPL-2.0 WITH Linux-syscall-note)
 * Copyright (C) 2007 Davide Libenzi <davidel@xmailserver.org>.
 * https://github.com/torvalds/linux/blob/v6.12/fs/signalfd.c
 * https://github.com/torvalds/linux/blob/v6.12/include/uapi/linux/signalfd.h
 */
struct sfd_info {
    uint32_t signo;
    int32_t error, code;
    uint32_t pid, uid;
    int32_t fd;
    uint32_t tid, band, overrun, trapno;
    int32_t status, value;
    uint64_t ptr, utime, stime, addr;
    uint16_t addr_lsb, pad2;
    int32_t syscall;
    uint64_t call_addr;
    uint32_t arch;
    unsigned char pad[28];
};
_Static_assert(sizeof(struct sfd_info) == 128 && offsetof(struct sfd_info, status) == 40 &&
               offsetof(struct sfd_info, utime) == 56, "Linux signalfd_siginfo");

/* A signalfd holds only a filter, never the creating task or a signal.
 * dup/fork share this file description. Normal last-close removes watches
 * and frees the description without consuming any pending signal. */
static long signal_fd(int fd, unsigned long address, size_t size, unsigned flags)
{
    uint64_t mask;
    if (size != sizeof mask || (flags & ~(CLOEXEC | NONBLOCK))) return -EINVAL;
    if (!user_ok(address, sizeof mask)) return -EFAULT;
    memcpy(&mask, (const void *)address, sizeof mask);
    mask &= ~((1UL << 8) | (1UL << 18)); /* SIGKILL and SIGSTOP */
    if (fd != -1) {
        struct file *f = get(fd);
        if (!f) return -EBADF;
        if (f->kind != SIGNAL_NODE) return -EINVAL;
        f->signal_mask = mask;
        ++ipc->file_wakes[f - files].input;
        return fd;
    }
    fd = free_fd(0);
    struct file *f = free_file();
    if (fd < 0 || !f) return -EMFILE;
    *f = (struct file){ .kind = SIGNAL_NODE, .refs = 1, .flags = 2 | (flags & NONBLOCK),
                        .signal_mask = mask };
    strcpy(f->path, "anon_inode:[signalfd]");
    current.fd[fd] = (struct descriptor){ f, !!(flags & CLOEXEC) };
    return fd;
}

/* The caller has validated the entire destination, including split iovecs.
 * Wait only for the first record. Limit work per syscall on a busy queue. */
static long signal_io(struct file *f, const struct vector *iov, size_t count,
                      size_t bytes, int writing)
{
    if (writing || bytes < sizeof(struct sfd_info)) return -EINVAL;
    size_t done = 0, index = 0, offset = 0;
    while (bytes - done >= sizeof(struct sfd_info) && done < 64 * sizeof(struct sfd_info)) {
        struct child_info info = {0};
        if (!runtime_signalfd(f->signal_mask, &info)) break;
        struct sfd_info out = {
            .signo = info.signo, .error = info.error, .code = info.code,
            .pid = info.pid, .uid = info.uid, .status = info.status,
            .utime = info.user_time, .stime = info.system_time
        };
        size_t pos = 0;
        while (pos < sizeof out) {
            while (index < count && offset == iov[index].len) ++index, offset = 0;
            if (index == count) return -EFAULT;
            size_t n = iov[index].len - offset;
            if (n > sizeof out - pos) n = sizeof out - pos;
            memcpy((void *)(iov[index].base + offset), (char *)&out + pos, n);
            offset += n;
            pos += n;
        }
        done += sizeof out;
    }
    return ep_after_io(f, done ? (long)done : would_block(f, 0), 0);
}
