/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c. The i386 ABI aligns 64-bit fields to four bytes. */
struct stat64_32 {
    uint64_t dev;
    uint32_t pad0, legacy_ino, mode, links, uid, gid;
    uint64_t rdev;
    uint32_t pad1;
    int64_t size;
    uint32_t blksize;
    uint64_t blocks;
    uint32_t times[6];
    uint64_t ino;
} __attribute__((packed, aligned(4)));
_Static_assert(sizeof(struct stat64_32) == 96 && offsetof(struct stat64_32, size) == 44 &&
               offsetof(struct stat64_32, ino) == 88, "Linux i386 stat64");

long vfs_compat_stat(int at, unsigned long addr, unsigned long dst, unsigned flags)
{
    if (flags & ~(EMPTY_PATH | 0x100u | 0x800u)) return -EINVAL;
    char path[PATH];
    TRY(user_path(at, addr, flags, path, 0));
    if (!user_writable(dst, sizeof(struct stat64_32))) return -EFAULT;
    struct linux_stat s;
    TRY(file_info(path, &s, flags & 0x100));
    struct stat64_32 result = {
        .dev = s.dev, .legacy_ino = s.ino, .mode = s.mode, .links = s.links,
        .uid = s.uid, .gid = s.gid, .rdev = s.rdev, .size = s.size,
        .blksize = s.blksize, .blocks = s.blocks, .ino = s.ino
    };
    for (unsigned i = 0; i < 6; ++i) result.times[i] = s.times[i];
    memcpy((void *)dst, &result, sizeof result);
    return 0;
}

/* Validate all 8-byte iovecs before the first transfer, preserving atomic
 * pipe writes and the same descriptor lifetime as readv/writev on amd64. */
long vfs_compat_vec(int fd, unsigned long addr, unsigned count, int writing)
{
    struct file *f = get(fd);
    if (!f || (f->flags & 3) == (writing ? 0u : 1u)) return -EBADF;
    if (count > IOV_MAX) return -EINVAL;
    uint32_t pair[2];
    if (count && !user_ok(addr, count * sizeof pair)) return -EFAULT;
    size_t total = 0;
    for (unsigned i = 0; i < count; ++i) {
        memcpy(pair, (const void *)(addr + i * sizeof pair), sizeof pair);
        if (pair[1] > 0x7ffff000u - total) return -EINVAL;
        if (pair[1] && !(writing ? user_ok : user_writable)(pair[0], pair[1])) return -EFAULT;
        ipc->vectors[i] = (struct vector){pair[0], pair[1]};
        total += pair[1];
    }
    return transfer_vectors(fd, f, count, total, writing);
}
