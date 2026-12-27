/* SPDX-License-Identifier: GPL-2.0-only */
/* VFS name transitions are serialized with all file and task operations.
   Never redirect an existing handle to a different file on replacement. */
static int beneath(const char *p, const char *prefix)
{
    size_t n = strlen(prefix);
    return !strncmp(p, prefix, n) && (!p[n] || p[n] == '/');
}

static int home_busy(const char *path)
{
    for (unsigned i = 0; i < NOPEN; ++i)
        if (files[i].refs && beneath(files[i].path, path)) return 1;
    for (unsigned i = 0; i < VFS_SLOTS; ++i)
        if (contexts[i].cwd[0] && beneath(contexts[i].cwd, path)) return 1;
    return 0;
}

static int home_remove(const char *path, int directory)
{
    if (home_busy(path)) return -EBUSY;
    return home_unlink(path, directory);
}

static int home_move(long nr, unsigned long a, unsigned long b, unsigned long c,
                     unsigned long d, unsigned long e)
{
    char old[PATH], dest[PATH];
    if (nr == 316 && (e & ~1UL)) return -EOPNOTSUPP;
    TRY(user_path(nr == 82 ? CWD : (int)a, nr == 82 ? a : b, 0, old, 0));
    TRY(user_path(nr == 82 ? CWD : (int)c, nr == 82 ? b : d, 0, dest, 0));
    if (!home_path(old) || !home_path(dest)) return -18; /* EXDEV */
    size_t length;
    int type = home_stat(old, &length);
    if (type < 0) return type;
    if (nr == 316 && e && home_stat(dest, &length) >= 0) return -EEXIST;
    if (EQ(old, dest)) return 0;
    if (bound_name(dest) || home_busy(dest) || (type && home_busy(old))) return -EBUSY;
    TRY(home_rename(old, dest));
    for (unsigned i = 0; i < NOPEN; ++i)
        if (files[i].refs && EQ(files[i].path, old)) strcpy(files[i].path, dest);
    return 0;
}

static int home_stats(const char *path, unsigned long dst)
{
    if (!home_path(path)) return -EOPNOTSUPP;
    unsigned long bytes;
    TRY(home_stat(path, &bytes));
    unsigned long avail = home_free() / 32768;
    /* x86-64 statfs. File slots remaining are not maintained as a counter. */
    unsigned long result[15] = {0x55534842, 32768, 2016*32, avail, avail,
                                9216, ~0UL, 8, 255, 32768, 0x26};
    if (!user_writable(dst, sizeof result)) return -EFAULT;
    memcpy((void *)dst, result, sizeof result);
    return 0;
}
