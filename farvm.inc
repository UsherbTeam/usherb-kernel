/* SPDX-License-Identifier: GPL-2.0-only */
/* Sparse x86-64 mappings. Browser allocators reserve aligned
 * regions much larger than physical RAM. A non-present entry, at ANY
 * level, describes a uniform range of untouched pages. A present page
 * directory only exists where we need finer permissions or real data.
 * PML4[0], including every physical alias, is outside this allocator. */
#define FAR_UNIT (1UL << 39)
#define FAR_BASE FAR_UNIT
#define FAR_END ((FAR_ROOTS + 1UL) * FAR_UNIT)
#define FAR_MODE (ANONYMOUS | ALLOCATED)
#define far_root (spaces[VM_SLOT].wide)
_Static_assert(FAR_ROOTS == 255 && FAR_END == (1UL << 47), "canonical user range");

static int wide_address(word addr)
{
    return !maps.compat && addr >= FAR_BASE && addr < FAR_END;
}

static word *wide_table(word entry)
{
    return (word *)frame_alias(entry & PHYSICAL);
}

/* Mirror only lower-half user slots. The CPU may also set the accessed
 * bit in the installed copy. We never use that bit for accounting. */
static void wide_install(void)
{
    word *root = (word *)(cr3() & PHYSICAL);
    memcpy(root + 1, far_root, sizeof far_root);
}

static word *wide_find(word addr, word *unit)
{
    *unit = FAR_UNIT;
    word *p = &far_root[addr / FAR_UNIT - 1];
    while (*unit > PAGE && (*p & PHYSICAL)) {
        *unit /= 512;
        p = &wide_table(*p)[(addr / *unit) & 511];
    }
    return p;
}

static word *wide_split(word *p)
{
    word frame = take_frame();
    word *table = (word *)frame_alias(frame);
    for (unsigned i = 0; i < 512; ++i) table[i] = *p;
    *p = frame | 7;
    ++maps.tables;
    return table;
}

/* Return a real leaf only when the requested access is allowed. No
 * table allocation for a guard page, a gap or a denied write. */
static volatile word *wide_touch(word addr, unsigned mask)
{
    word unit;
    word *p = wide_find(addr, &unit);
    if (!(MODE(*p) & mask)) return NULL;
    if (unit == PAGE) return p;
    unsigned required = 1; /* data frame */
    for (word n = unit; n > PAGE; n /= 512) ++required;
    if (required > available) return NULL;
    int root = unit == FAR_UNIT;
    do {
        unit /= 512;
        p = &wide_split(p)[(addr / unit) & 511];
    } while (unit > PAGE);
    if (root) wide_install();
    return p;
}

/* The shared pool is disjoint from every frame returned by take_frame.
   Use one VFS pin per leaf here, so middle holes and overlays do not
   need to split a separate VMA record. SHM is never a directory. */
static int wide_alias(word entry)
{
    word frame = entry & PHYSICAL;
    return frame >= SHM_BASE && frame < SHM_END;
}

/* MAP_PRIVATE memfd pages start as read-only aliases. Linux clients
   including Wine's user32 shared session rely on observing backing
   writes until a particular page is dirtied by this process. Bit 9 is
   software-only on x86. MODE retains the requested write permission. */
#define WIDE_PRIVATE (1UL << 9)

static word wide_entry(word old, unsigned mode)
{
    word entry = native_entry(old & PHYSICAL, mode);
    return old & WIDE_PRIVATE ? (entry & ~2UL) | WIDE_PRIVATE : entry;
}

static int wide_detach(volatile word *p, word address)
{
    word old = *p;
    if (!(old & WIDE_PRIVATE) || !(MODE(old) & WRITE) || !wide_alias(old) || !available)
        return 0;
    int id = vfs_shm_page_owner(old & PHYSICAL);
    if (id < 0) return 0;
    word frame = take_frame();
    copy_bytes(frame_alias(frame), old & PHYSICAL, PAGE);
    *p = native_entry(frame, MODE(old));
    __asm__ volatile ("invlpg (%0)" :: "r"(address) : "memory");
    --maps.wide_aliases;
    ++maps.resident;
    vfs_shm_put(id);
    return 1;
}

static void wide_free(word entry, word unit)
{
    if (!(entry & PHYSICAL)) return;
    if (unit == PAGE) {
        if (wide_alias(entry)) {
            vfs_shm_put(vfs_shm_page_owner(entry & PHYSICAL));
            --maps.wide_aliases;
            return;
        }
        --maps.resident;
    } else {
        const word *table = wide_table(entry);
        for (unsigned i = 0; i < 512; ++i)
            if (table[i] & PHYSICAL) wide_free(table[i], unit / 512);
        --maps.tables;
    }
    give_frame(entry & PHYSICAL);
}

/* The privileged desktop handoff drops every shared object while
   preserving private pages. No table allocation is needed to revoke an
   existing leaf. Empty page tables are reclaimed on unmap or exec. */
static void wide_drop_aliases(word *table, unsigned n, word unit)
{
    for (unsigned i = 0; i < n && maps.wide_aliases; ++i) {
        word e = table[i];
        if (!(e & PHYSICAL)) continue;
        if (unit > PAGE) {
            wide_drop_aliases(wide_table(e), 512, unit / 512);
        } else if (wide_alias(e)) {
            if ((e & WIDE_PRIVATE) && (MODE(e) & WRITE)) maps.private_data -= PAGE;
            wide_free(e, PAGE);
            table[i] = 0;
        }
    }
}

/* runtime_fork reserves maps.tables + maps.resident frames first.
 * Only real directory pages and resident data are charged and copied. */
static word wide_copy(word entry, word unit)
{
    if (!(entry & PHYSICAL)) return entry;
    if (unit == PAGE && wide_alias(entry)) {
        vfs_shm_ref(vfs_shm_page_owner(entry & PHYSICAL));
        return wide_entry(entry, MODE(entry));
    }
    word frame = take_frame();
    if (unit == PAGE) {
        copy_bytes(frame_alias(frame), frame_alias(entry & PHYSICAL), PAGE);
        return native_entry(frame, MODE(entry));
    }
    const word *src = wide_table(entry);
    word *dst = (word *)frame_alias(frame);
    for (unsigned i = 0; i < 512; ++i)
        dst[i] = wide_copy(src[i], unit / 512);
    return frame | 7;
}

enum wide_op { WIDE_SET, WIDE_PROTECT, WIDE_DISCARD };

/* With need != NULL this is a read-only preflight, including virtual
 * splits of compressed entries. On failure the original map is intact.
 * Offsets are relative to one directory entry and page aligned. */
static int wide_edit(word *p, word unit, word from, word to, enum wide_op op,
                     word value, word *need)
{
    word e = *p;
    if (op != WIDE_SET && !e) return -ENOMEM;
    int uniform = unit == PAGE || !(e & PHYSICAL);
    if (op == WIDE_SET && e == value) return 0;
    if (op == WIDE_PROTECT && uniform) {
        unsigned old = MODE(e), prot = MODE(value) & 7;
        if (((old & SHARED_RO) && (prot & WRITE)) ||
            ((old & DENY_EXEC) && (prot & EXEC))) return -13;
        if ((old & 7) == prot) return 0;
    }
    if (op == WIDE_DISCARD && uniform && !(MODE(e) & ANONYMOUS)) return -EINVAL;
    if (op == WIDE_DISCARD && !(e & PHYSICAL)) return 0;
    if (!from && to == unit && (uniform || op == WIDE_SET)) {
        if (need) return 0;
        if (op == WIDE_PROTECT) {
            *p = wide_entry(e, (MODE(e) & ~7u) | (MODE(value) & 7));
        } else {
            wide_free(e, unit);
            *p = op == WIDE_DISCARD ? META(MODE(e)) : value;
        }
        return 0;
    }
    if (unit == PAGE) return -EINVAL;
    word *table = NULL;
    if (e & PHYSICAL) table = wide_table(e);
    else if (need) ++*need;
    else table = wide_split(p);
    word sub = unit / 512;
    for (word i = from / sub; i * sub < to; ++i) {
        word offset = i * sub;
        word left = from > offset ? from - offset : 0;
        word right = to - offset < sub ? to - offset : sub;
        int rc = wide_edit(table ? table + i : &e, sub, left, right, op, value, need);
        if (rc < 0) return rc;
    }
    /* Collapse identical absent children after a split is undone. This
     * also releases the final page-table page after a partial munmap. */
    if (!need && table && !(table[0] & PHYSICAL)) {
        unsigned i = 1;
        while (i < 512 && table[i] == table[0]) ++i;
        if (i == 512) {
            word frame = *p & PHYSICAL;
            *p = table[0];
            give_frame(frame);
            --maps.tables;
        }
    }
    return 0;
}

static long wide_change(word addr, word length, enum wide_op op, word value)
{
    if (addr % PAGE) return -EINVAL;
    if (!length) return op == WIDE_SET ? -EINVAL : 0;
    if (!wide_address(addr) || length > FAR_END - addr) return -ENOMEM;
    word end = addr + ((length + PAGE - 1) & ~(word)(PAGE - 1));
    word old_data = 0, new_data = 0, keep_shared = 0;
    if (op != WIDE_DISCARD) {
        /* Count whole compressed ranges. Even a TiB of PROT_NONE isn't
           visited one page at a time for a permission change. */
        for (word a = addr; a < end;) {
            word unit;
            word entry = *wide_find(a, &unit);
            word next = a - a % unit + unit;
            if (next > end) next = end;
            if (unit == PAGE && wide_alias(entry) && !(entry & WIDE_PRIVATE)) {
                if (op == WIDE_PROTECT) keep_shared += next - a;
            } else if (MODE(entry) & WRITE) old_data += next - a;
            a = next;
        }
        if (MODE(value) & WRITE) new_data = end - addr - keep_shared;
    }
    word need = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (word a = addr; a < end;) {
            word offset = a % FAR_UNIT;
            word next = a - offset + FAR_UNIT;
            if (next > end) next = end;
            int rc = wide_edit(&far_root[a / FAR_UNIT - 1], FAR_UNIT,
                               offset, offset + next - a, op, value, pass ? NULL : &need);
            if (rc < 0) return rc;
            a = next;
        }
        if (!pass && (need > available || !data_room(old_data, new_data))) return -ENOMEM;
    }
    maps.private_data = maps.private_data - old_data + new_data;
    wide_install();
    flush();
    return 0;
}

/* Search in compressed units and never scan a multi-TiB hole by page. */
static word wide_space(word start, word end, word span)
{
    word a = start;
    while (span <= end - start && a < end) {
        word unit;
        word entry = *wide_find(a, &unit);
        a = a - a % unit + unit;
        if (a > end) a = end;
        if (entry) start = a;
        if (a - start >= span) return start;
    }
    return 0;
}

static long wide_place(word hint, word length, word flags)
{
    if (length > FAR_END - FAR_BASE) return -ENOMEM;
    word span = (length + PAGE - 1) & ~(word)(PAGE - 1);
    word addr = hint - hint % PAGE;
    int fixed = flags & (MAP_FIXED | MAP_FIXED_NOREPLACE);
    if (fixed && addr != hint) return -EINVAL;
    if (!wide_address(addr) || span > FAR_END - addr) {
        if (fixed) return -ENOMEM;
        addr = 0;
    }
    if (flags & MAP_FIXED_NOREPLACE) {
        if (!wide_space(addr, addr + span, span)) return -EEXIST;
    } else if (!fixed && (!addr || !wide_space(addr, addr + span, span))) {
        addr = wide_space(FAR_BASE, FAR_END, span);
        if (!addr) return -ENOMEM;
    }
    return (long)addr;
}

static long wide_map(word hint, word length, word prot, word flags)
{
    long choice = wide_place(hint, length, flags);
    if (choice < 0) return choice;
    word addr = choice;
    long rc = wide_change(addr, length, WIDE_SET, META(FAR_MODE | prot));
    return rc < 0 ? rc : (long)addr;
}

/* During growth of a memfd, runtime_move_shared first accounts for
   every pin and only then moves the extent. Visit present tables only.
   This runs on the one kernel CPU, with no user access between passes. */
static unsigned wide_relocate(word *table, unsigned n, word unit,
                              word from, word bytes, word to)
{
    unsigned count = 0;
    for (unsigned i = 0; i < n; ++i) {
        word e = table[i], frame = e & PHYSICAL;
        if (!frame) continue;
        if (unit > PAGE) {
            count += wide_relocate(wide_table(e), 512, unit / 512, from, bytes, to);
        } else if (frame - from < bytes) {
            ++count;
            if (to) table[i] = (e & ~PHYSICAL) | (to + (frame - from));
        }
    }
    return count;
}

/* Table allocation bound for fixed private overlays and shared aliases.
   WIDE_SET splits at most two edges at each level, then each intersected
   512 GiB, 1 GiB and 2 MiB block costs at most one more table. */
static word wide_table_bound(word addr, word bytes)
{
    word need = 6;
    if (bytes)
        for (word u = FAR_UNIT; u > PAGE; u /= 512)
            need += (addr + bytes - 1) / u - addr / u + 1;
    return need;
}

static word *wide_leaf(word addr)
{
    word unit;
    word *p = wide_find(addr, &unit);
    while (unit > PAGE) {
        unit /= 512;
        p = &wide_split(p)[(addr / unit) & 511];
    }
    return p;
}

/* MAP_SHARED | MAP_FIXED inside a large address reservation. Keep the
   fd's write ceiling (including seals), file offset and non-exec rule
   on all aliases. Screen devices and writable Home have distinct APIs. */
static long wide_shared(word addr, word length, word prot, word flags, int fd, word offset)
{
    if (!length || offset % PAGE || addr % PAGE || length > MAX_SHARED ||
        (flags & ~(word)(MAP_FIXED | MAP_FIXED_NOREPLACE | MAP_NORESERVE | MAP_POPULATE))
        != MAP_SHARED) return -EINVAL;
    if (!nx || (prot & ~(word)(READ | WRITE))) return -13;
    long choice = wide_place(addr, length, flags);
    if (choice < 0) return choice;
    word physical, size;
    int id = vfs_shm_get(fd, &physical, &size);
    if (id < 0) return -EBADF;
    if (size > MAX_SHARED || offset >= size || length > shm_span(size) - offset ||
        physical % PAGE || physical < SHM_BASE || physical > SHM_END - size)
        return -EINVAL;
    unsigned mode = ALLOCATED | DENY_EXEC;
    if (vfs_shm_readonly(fd)) {
        if (prot & WRITE) return -13;
        mode |= SHARED_RO;
    }
    if (!vfs_shm_new_writer(id)) {
        if (prot & WRITE) return -EPERM;
        mode |= SHARED_RO;
    }
    word span = (length + PAGE - 1) & ~(word)(PAGE - 1);
    if (wide_table_bound(addr, span) > available) return -ENOMEM;
    /* Use an uncharged mode during replacement. All leaves below are
       backed by shared storage, including the final partial file page. */
    long rc = wide_change(addr, span, WIDE_SET, META(mode));
    if (rc < 0) return rc;
    for (word i = 0; i < span; i += PAGE) {
        vfs_shm_ref(id);
        *wide_leaf(addr + i) = native_entry(physical + offset + i, mode | prot);
    }
    maps.wide_aliases += span / PAGE;
    wide_install();
    flush();
    return addr;
}

/* A private view never upgrades the memfd to a shared writer. The first
   user store or kernel copy-out makes an ordinary process-owned page.
   Only entire pages are aliased. The existing bounded copy path handles
   partial tails and ranges beyond EOF. */
static long wide_private_memfd(word addr, word span, unsigned mode, int id, word from)
{
    if (from % PAGE || from < SHM_BASE || span > SHM_END - SHM_BASE ||
        from > SHM_END - span) return -EINVAL;
    if (wide_table_bound(addr, span) > available) return -ENOMEM;
    /* Hold the underlying fd through replacement, including an alias
       at the target. Charge writable private data just like wide_file. */
    long rc = wide_change(addr, span, WIDE_SET, META(mode));
    if (rc < 0) return rc;
    for (word i = 0; i < span; i += PAGE) {
        vfs_shm_ref(id);
        *wide_leaf(addr + i) = wide_entry((from + i) | WIDE_PRIVATE, mode);
    }
    maps.wide_aliases += span / PAGE;
    wide_install();
    flush();
    return addr;
}

/* Wine first chooses a distant address, then replaces portions with
 * PE headers and sections via fixed private file mappings. Stage mutable
 * Home pages exactly as for the ordinary arena. Immutable package data
 * and memfds have a stable supervisor alias throughout this syscall. */
static long wide_file(word addr, word span, unsigned mode, const unsigned char *src,
                      word bytes, const word *staged)
{
    word count = (bytes + PAGE - 1) / PAGE;
    word need = wide_table_bound(addr, bytes) + (staged ? 0 : count);
    if (need > available) return -ENOMEM;
    long rc = wide_change(addr, span, WIDE_SET, META(mode));
    if (rc < 0) return rc;
    for (word i = 0; i < count; ++i) {
        word *p = wide_leaf(addr + i * PAGE);
        word frame = staged ? staged[i] : take_frame();
        if (!staged) {
            word n = bytes - i * PAGE;
            if (n > PAGE) n = PAGE;
            copy_bytes(frame_alias(frame), (word)(src + i * PAGE), n);
            if (n < PAGE) clear_bytes(frame_alias(frame) + n, PAGE - n);
        }
        *p = native_entry(frame, mode);
    }
    maps.resident += count;
    wide_install();
    flush();
    return addr;
}
