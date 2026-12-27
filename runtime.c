/* SPDX-License-Identifier: GPL-2.0-only */
#include "build/usherb_version.h"
#include "runtime.h"
#include "rtl8139.h"
#include "string.h"
#include "vfs.h"
#include "display.h"

typedef unsigned long word;
extern int process_id(void);
extern int process_parent_id(void);
extern int process_child(int pid);
extern long task_sleep(word milliseconds);
extern long task_futex_wait(word key, unsigned mask, word timeout_ms);
extern long task_futex_wake(word key, unsigned mask, unsigned limit);

enum {
    EPERM = 1, ESRCH = 3, EIO = 5, EBADF = 9, EAGAIN = 11, ENOMEM = 12,
    EFAULT = 14, EEXIST = 17, EINVAL = 22, ENOSYS = 38, EOVERFLOW = 75,
    PAGE = 4096, FIRST = 4 << 20, LAST = 196 << 20,
    HEAP = 16 << 20, MAP_START = 32 << 20, MAP_END = 180 << 20,
    PAGES = (LAST - FIRST) / PAGE, PTE_DIRTY = 1 << 6,
    SHM_USER = 324 << 20, SHM_BASE = 288 << 20,
    SHM_END = 304 << 20, SHM_SLOTS = 6, WINDOW = 4 << 20,
    READ = 1, WRITE = 2, EXEC = 4, ALLOCATED = 8, SHARED_RO = 16
};

#define FS_BASE 0xc0000100u
#define GS_BASE 0xc0000101u
#define CANT_MASK ((1UL << (9 - 1)) | (1UL << (19 - 1))) /* KILL, STOP */

struct action { word handler, flags, restorer, mask; };
struct usage { word peak_pages, switches; };
struct mapping { word physical, length, prot; int id; };
struct runtime {
    struct mapping shared[SHM_SLOTS];
    struct usage self, children;
    word heap, umask;
    int pid, pgid, sid;
    word fb_length, fb_prot;
    struct action actions[64];
    unsigned char pages[PAGES];
};

/* boot.S clears this supervisor-only region. Each slot owns its lower
   page tables, so switching tasks never copies the 192 MiB user image. */
struct space {
    struct runtime state;
    _Alignas(PAGE) volatile word user[PAGES];
    word pixels[FB_WINDOW / PAGE];
    word shared[SHM_SLOTS][WINDOW / PAGE];
};
#define spaces ((struct space *)(304UL << 20))
_Static_assert(sizeof(struct space) * RUNTIME_SLOTS <= (12UL << 20), "page table reserve");
_Static_assert(FB_MAX_BYTES <= FB_WINDOW && FB_USER % (2UL << 20) == 0 &&
               FB_WINDOW % (2UL << 20) == 0 &&
               (FB_USER >> 30) == ((FB_USER + FB_WINDOW - 1) >> 30), "framebuffer window");
_Static_assert(PAGES % 512 == 0 && WINDOW % (2UL << 20) == 0, "whole L2 slots");
_Static_assert((480UL << 20) + RUNTIME_SLOTS * (LAST - FIRST) <= FB_USER,
               "supervisor identity map");
/* Scheduler slots carry their own TLS and signal mask. Only leaders own
   page tables. The leader's address space outlives its initiating thread. */
static struct thread_state {
    word fs, gs, mask, clear_tid;
    unsigned owner;
    int tid;
} threads[RUNTIME_SLOTS];
static unsigned running, active;
#define local (threads[running])
#define current (spaces[active].state)
#define ptes (spaces[active].user)
static int initialized;
static word nx, timer_start, wall_origin;

static word msr(unsigned number)
{
    unsigned lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(number));
    return ((word)hi << 32) | lo;
}

static void set_base(unsigned reg, word base)
{
    __asm__ volatile ("wrmsr" :: "c"(reg), "a"((unsigned)base),
                      "d"((unsigned)(base >> 32)) : "memory");
}

static word cr3(void)
{
    word root;
    __asm__ volatile ("mov %%cr3,%0" : "=r"(root));
    return root;
}

static void flush(void)
{
    __asm__ volatile ("mov %0,%%cr3" :: "r"(cr3()) : "memory");
}

static word backing(unsigned slot)
{
    return (480UL << 20) + slot * (LAST - FIRST);
}

/* Linux tasks have identical virtual ranges but different physical frames.
   Keep supervisor writes possible even to read-only pages (CR0.WP clear). */
static word private_entry(word physical, unsigned mode, word dirty)
{
    word flags = 1;
    if (mode & (READ | WRITE | EXEC)) flags |= 4;
    if (mode & WRITE) flags |= 2;
    if (!(mode & EXEC)) flags |= nx;
    return physical | flags | (dirty & PTE_DIRTY);
}

static void update(word i, word dirty)
{
    ptes[i] = private_entry(backing(active) + i * PAGE, current.pages[i], dirty);
}

/* No user instruction or interrupt-driven switch occurs while the directory
   is being replaced. The kernel, GRUB modules and physical aliases stay put. */
static void install_space(void)
{
    const word mask = 0x000ffffffffff000UL;
    word *l4 = (word *)(cr3() & mask);
    word *l3 = (word *)(l4[0] & mask);
    word *l2 = (word *)(l3[0] & mask);
    word *video = (word *)(l3[FB_USER >> 30] & mask);
    struct space *s = &spaces[active];
    for (word i = 0; i < PAGES; i += 512)
        l2[(FIRST >> 21) + i / 512] = (word)&s->user[i] | 7;
    for (word i = 0; i < FB_WINDOW / PAGE; i += 512)
        video[((FB_USER >> 21) & 511) + i / 512] = i * PAGE < current.fb_length ?
            ((word)&s->pixels[i] | 7) : 0;
    for (unsigned i = 0; i < SHM_SLOTS; ++i) {
        word index = (SHM_USER + i * WINDOW) >> 21;
        for (unsigned j = 0; j < WINDOW / PAGE / 512; ++j)
            l2[index + j] = current.shared[i].length ?
                ((word)&s->shared[i][j * 512] | 7) : 0;
    }
    flush();
}

static void install_fb_pages(void)
{
    word pages = (current.fb_length + PAGE - 1) / PAGE;
    word flags = 0x1d | nx; /* present, user, uncached, never executable */
    if (current.fb_prot & WRITE) flags |= 2;
    word base = display_physical();
    for (unsigned i = 0; i < FB_WINDOW / PAGE; ++i)
        spaces[active].pixels[i] = i < pages ? ((base + i * PAGE) | flags) : 0;
    install_space();
}

void runtime_unmap_fb(void)
{
    if (!current.fb_length) return;
    current.fb_length = current.fb_prot = 0;
    install_space();
    display_release();
}

static void unmap_shm(unsigned i)
{
    struct mapping *m = &current.shared[i];
    if (!m->length) return;
    int id = m->id;
    *m = (struct mapping){0};
    install_space();
    vfs_shm_put(id);
}

void runtime_unmap_shared(void)
{
    runtime_unmap_fb();
    for (unsigned i = 0; i < SHM_SLOTS; ++i) unmap_shm(i);
}

static long map_fb(word length, word prot, word flags, int fd, word offset)
{
    int access = vfs_framebuffer(fd);
    if (!access) return -ENOSYS;
    if (flags != 1 || offset || !length || length > display_bytes()) return -EINVAL;
    if (!(access & 1) || !prot || (prot & ~(word)(READ | WRITE)) ||
        ((prot & WRITE) && !(access & 2))) return -13; /* EACCES */
    if (current.fb_length) return -16; /* EBUSY */
    if (display_acquire() < 0) return -EIO;
    current.fb_length = length;
    current.fb_prot = prot;
    install_fb_pages();
    return FB_USER;
}

static void install_shm_pages(unsigned i)
{
    const struct mapping *m = &current.shared[i];
    word *table = spaces[active].shared[i];
    word flags = 1 | nx;
    if (m->prot) flags |= 4;
    if (m->prot & WRITE) flags |= 2;
    for (unsigned j = 0; j < WINDOW / PAGE; ++j)
        table[j] = j * PAGE < m->length ? ((m->physical + j * PAGE) | flags) : 0;
    install_space();
}

/* One retained object reference per mmap, independent of the originating
   descriptor. The VFS keeps mapped objects at a fixed physical address. */
static long map_shared(word length, word prot, word flags, int fd, word offset)
{
    word physical, bytes;
    int id = vfs_shm_get(fd, &physical, &bytes);
    if (id < 0) return map_fb(length, prot, flags, fd, offset);
    if (flags != 1 || !length || offset % PAGE || length > WINDOW ||
        offset > bytes || length > bytes - offset) return -EINVAL;
    if (prot & ~(word)(READ | WRITE)) return -13; /* EACCES */
    if ((prot & WRITE) && !vfs_shm_writable(id)) return -EPERM;
    if (physical < SHM_BASE || physical >= SHM_END || physical % PAGE ||
        bytes > WINDOW || bytes > SHM_END - physical) return -EIO;
    for (unsigned i = 0; i < SHM_SLOTS; ++i) {
        if (current.shared[i].length) continue;
        vfs_shm_ref(id);
        current.shared[i] = (struct mapping){physical + offset, length, prot, id};
        install_shm_pages(i);
        return SHM_USER + i * WINDOW;
    }
    return -ENOMEM;
}

static long change_shm(word addr, word length, word prot, int unmap)
{
    word i = (addr - SHM_USER) / WINDOW;
    if (i >= SHM_SLOTS || (addr - SHM_USER) % WINDOW) return -EINVAL;
    struct mapping *m = &current.shared[i];
    if (!m->length || (length != m->length &&
        length != ((m->length + PAGE - 1) & ~(word)(PAGE - 1)))) return -EINVAL;
    if (unmap) unmap_shm(i);
    else {
        if (prot & ~(word)(READ | WRITE)) return -13;
        if ((prot & WRITE) && !vfs_shm_writable(m->id)) return -EPERM;
        m->prot = prot;
        install_shm_pages(i);
    }
    return 0;
}

static const struct mapping *shared_range(word addr, word size)
{
    if (addr < SHM_USER) return NULL;
    word i = (addr - SHM_USER) / WINDOW;
    if (i >= SHM_SLOTS) return NULL;
    const struct mapping *m = &current.shared[i];
    word off = (addr - SHM_USER) % WINDOW;
    return off < m->length && size <= m->length - off ? m : NULL;
}

static int user_access(word addr, word size, unsigned mask)
{
    if (addr >= FB_USER) {
        word offset = addr - FB_USER;
        return offset < current.fb_length && size <= current.fb_length - offset &&
               (current.fb_prot & mask);
    }
    if (addr >= SHM_USER) {
        const struct mapping *m = shared_range(addr, size);
        return m && (m->prot & mask);
    }
    if (addr < FIRST || addr >= LAST || size > LAST - addr) return 0;
    if (!size) return 1;
    for (word i = (addr - FIRST) / PAGE; i * PAGE < addr - FIRST + size; ++i)
        if (!(current.pages[i] & mask)) return 0;
    return 1;
}

int user_ok(word addr, word size)
{
    return user_access(addr, size, READ | WRITE | EXEC);
}

int user_str(word addr, word max)
{
    for (word n = 0; n < max; ++n, ++addr) {
        if ((!n || addr >= SHM_USER || !(addr % PAGE)) && !user_ok(addr, 1)) return 0;
        if (!*(const char *)addr) return 1;
    }
    return 0;
}

int user_writable(word addr, word size)
{
    return user_access(addr, size, WRITE);
}

static long put(word addr, const void *value, word size)
{
    if (!user_writable(addr, size)) return -EFAULT;
    memcpy((void *)addr, value, size);
    return 0;
}

/* RAM is mapped eagerly. Use the private pages actually materialized by
   loading files or writing memory as an RSS estimate. Sample before losing
   dirty bits (exec, munmap, fixed overlays), on fork, exit and on request. */
static word private_pages(void)
{
    word n = 0;
    for (word i = 0; i < PAGES; ++i)
        if (ptes[i] & PTE_DIRTY) ++n;
    return n;
}

static void record_peak(word pages)
{
    if (pages > current.self.peak_pages) current.self.peak_pages = pages;
}

static void merge_usage(struct usage *total, const struct usage *child)
{
    if (child->peak_pages > total->peak_pages) total->peak_pages = child->peak_pages;
    total->switches += child->switches;
}

static long put_usage(word addr, const struct usage *usage)
{
    /* x86-64 struct rusage. No CPU accounting: do not bill console waits
       or time asleep as user CPU time. Unmeasured counters remain zero. */
    word record[18] = {0};
    record[4] = usage->peak_pages * (PAGE / 1024); /* ru_maxrss in KiB */
    record[16] = usage->switches;                 /* ru_nvcsw */
    return put(addr, record, sizeof record);
}

/* Copy full machine words for page-sized transfers, then the short EOF tail. */
static void copy_bytes(word dst, word src, word count)
{
    word qwords = count / 8;
    __asm__ volatile ("cld; rep movsq" : "+D"(dst), "+S"(src), "+c"(qwords)
                      :: "memory", "cc");
    if (count % 8) memcpy((void *)dst, (const void *)src, count % 8);
}

static void clear_bytes(word dst, word count)
{
    word qwords = count / 8;
    __asm__ volatile ("cld; rep stosq" : "+D"(dst), "+c"(qwords)
                      : "a"(0UL) : "memory", "cc");
    if (count % 8) memset((void *)dst, 0, count % 8);
}

enum {
    MAP_PRIVATE = 0x02, MAP_FIXED = 0x10, MAP_ANONYMOUS = 0x20,
    MAP_32BIT = 0x40, MAP_DENYWRITE = 0x800, MAP_EXECUTABLE = 0x1000,
    MAP_NORESERVE = 0x4000, MAP_POPULATE = 0x8000, MAP_STACK = 0x20000,
    MAP_FIXED_NOREPLACE = 0x100000
};

static int vacant(word addr, word count)
{
    word first = (addr - FIRST) / PAGE;
    for (word i = first; i < first + count; ++i)
        if (current.pages[i]) return 0;
    return 1;
}

static long placement(word hint, word count, word flags)
{
    word last = MAP_END - count * PAGE;
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        if (hint % PAGE) return -EINVAL;
        if (hint < MAP_START || hint > last) return -ENOMEM;
        if ((flags & MAP_FIXED_NOREPLACE) && !vacant(hint, count)) return -EEXIST;
        return hint;
    }
    hint -= hint % PAGE;
    if (hint >= MAP_START && hint <= last && vacant(hint, count)) return hint;
    word run = 0;
    for (word i = (MAP_START - FIRST) / PAGE; i < (MAP_END - FIRST) / PAGE; ++i) {
        run = current.pages[i] ? 0 : run + 1;
        if (run == count) return FIRST + (i + 1 - count) * PAGE;
    }
    return -ENOMEM;
}

/* Eager private mappings. ld.so first reserves the object's complete span,
   then overlays its PT_LOAD segments and anonymous BSS with MAP_FIXED.
   No file storage or supervisor mapping is ever exposed directly to ring 3. */
static long map_private(word hint, word length, word prot, word flags,
                        int fd, word offset)
{
    const word supported = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED |
        MAP_FIXED_NOREPLACE | MAP_32BIT | MAP_DENYWRITE | MAP_EXECUTABLE |
        MAP_STACK | MAP_NORESERVE | MAP_POPULATE;
    /* Package file bytes are immutable, so a private copy has identical
       read semantics to MAP_SHARED. Never upgrade such a copy to writable. */
    unsigned shared = 0;
    if ((flags & 3) == 1 && !(flags & MAP_ANONYMOUS) && vfs_is_package(fd)) {
        if (prot & WRITE) return -13;
        shared = SHARED_RO;
        flags = (flags & ~1UL) | MAP_PRIVATE;
    }
    if (!(flags & MAP_PRIVATE) || (flags & ~supported)) return -ENOSYS;
    if (!length || (prot & ~7UL) || offset % PAGE) return -EINVAL;
    if (length > MAP_END - MAP_START) return -ENOMEM;
    word pages = (length + PAGE - 1) / PAGE;
    word span = pages * PAGE;
    long result = placement(hint, pages, flags);
    if (result < 0) return result;

    word addr = (word)result, bytes = 0;
    if (flags & MAP_FIXED) record_peak(private_pages());
    if (!(flags & MAP_ANONYMOUS)) {
        word size;
        const unsigned char *file = vfs_mapping(fd, &size);
        if (!file) return -EBADF;
        if (offset >= size) return -EINVAL;
        bytes = size - offset < span ? size - offset : span;
        copy_bytes(addr, (word)(file + offset), bytes);
    }
    /* Include the final page's available file bytes. A reservation extending
       beyond EOF is zero-filled, as this kernel has no SIGBUS delivery. */
    clear_bytes(addr + bytes, span - bytes);
    word first = (addr - FIRST) / PAGE;
    for (word j = 0; j < pages; ++j) {
        current.pages[first + j] = ALLOCATED | shared | prot;
        update(first + j, j * PAGE < bytes ? PTE_DIRTY : 0);
    }
    flush();
    return result;
}

static long change_pages(word addr, word length, word prot, int unmap)
{
    if (addr % PAGE || (prot & ~7UL)) return -EINVAL;
    if (unmap && (!length || addr < MAP_START || addr >= MAP_END ||
                  length > MAP_END - addr)) return -EINVAL;
    if (addr < FIRST || addr >= LAST || length > LAST - addr) return -ENOMEM;
    word start = (addr - FIRST) / PAGE;
    word end = start + (length + PAGE - 1) / PAGE;
    if (unmap) record_peak(private_pages());
    if (!unmap)
        for (word i = start; i < end; ++i) {
            if (!current.pages[i]) return -ENOMEM;
            if ((prot & WRITE) && (current.pages[i] & SHARED_RO)) return -13;
        }
    word base = backing(active);
    for (word i = start; i < end; ++i) {
        word dirty = ptes[i] & PTE_DIRTY;
        if (unmap && dirty) clear_bytes(base + i * PAGE, PAGE);
        current.pages[i] = unmap ? 0 : ALLOCATED | prot | (current.pages[i] & SHARED_RO);
        update(i, unmap ? 0 : dirty);
    }
    flush();
    return 0;
}

static long signal_action(word sig, word action, word old, word size)
{
    if (size != 8 || sig < 1 || sig > 64 ||
        (action && (sig == 9 || sig == 19))) return -EINVAL;
    struct action *slot = &current.actions[sig - 1], next;
    if (action) {
        if (!user_ok(action, sizeof next)) return -EFAULT;
        memcpy(&next, (void *)action, sizeof next);
        next.mask &= ~CANT_MASK;
    }
    if (old && put(old, slot, sizeof *slot)) return -EFAULT;
    if (action) *slot = next;
    return 0;
}

static long signal_mask(word how, word set, word old, word size)
{
    if (size != 8) return -EINVAL;
    word mask = local.mask, bits;
    if (set) {
        if (!user_ok(set, sizeof bits)) return -EFAULT;
        memcpy(&bits, (void *)set, sizeof bits);
        if (how == 0) mask |= bits;
        else if (how == 1) mask &= ~bits;
        else if (how == 2) mask = bits;
        else return -EINVAL;
    }
    if (old && put(old, &local.mask, 8)) return -EFAULT;
    local.mask = mask & ~CANT_MASK;
    return 0;
}

int runtime_no_zombie(unsigned parent)
{
    if (parent >= RUNTIME_SLOTS) return 0;
    const struct action *a = &spaces[parent].state.actions[17-1]; /* SIGCHLD */
    return a->handler == 1 || (a->flags & 2); /* SIG_IGN or SA_NOCLDWAIT */
}

/* Return 1 for an ignored signal, 0 for immediate default disposition.
 * Do not substitute termination for a blocked or caught user signal. */
int runtime_disposition(unsigned slot, unsigned sig)
{
    if (slot >= RUNTIME_SLOTS || !sig || sig > 64) return -EINVAL;
    const struct runtime *p = &spaces[slot].state;
    word handler = p->actions[sig-1].handler;
    if (handler == 1) return 1;
    if (handler) return -ENOSYS;
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i)
        if (threads[i].tid && threads[i].owner == slot &&
            !(threads[i].mask & (1UL << (sig - 1)))) return 0;
    return -ENOSYS; /* all threads block this signal */
}

int runtime_pgid(void) { return current.pgid; }
int runtime_sid(void) { return current.sid; }

static struct runtime *process_state(int pid)
{
    if (!pid) return &current;
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i) {
        if (spaces[i].state.pid == pid) return &spaces[i].state;
        if (threads[i].tid == pid) return &spaces[threads[i].owner].state;
    }
    return NULL;
}

static int group_exists(long group, int same_session)
{
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i) {
        const struct runtime *p = &spaces[i].state;
        if (p->pid && p->pgid == group && (!same_session || p->sid == current.sid))
            return 1;
    }
    return 0;
}

static long set_group(int pid, int group)
{
    if (group < 0) return -EINVAL;
    if (!pid) pid = current.pid;
    if (!group) group = pid;
    if (pid != current.pid) {
        int child = process_child(pid);
        if (child < 0) return child;
        if (!child) return -ESRCH;
    }
    struct runtime *p = process_state(pid);
    if (!p) return -ESRCH;
    if (p->sid != current.sid || p->sid == pid ||
        (group != pid && !group_exists(group, 1))) return -EPERM;
    p->pgid = group;
    return 0;
}

static long limits(int pid, word resource, word next, word old)
{
    static const word maximum[16] = {
        ~0UL, ~0UL, MAP_START - HEAP, LAST - MAP_END, 0, LAST - FIRST,
        RUNTIME_SLOTS, 256, 0, LAST - FIRST, 0, 0, 0, 0, 0, ~0UL
    };
    if (!process_state(pid)) return -ESRCH;
    if (resource >= 16) return -EINVAL;
    word pair[2] = {maximum[resource], maximum[resource]};
    if (next) {
        if (!user_ok(next, sizeof pair)) return -EFAULT;
        if (memcmp((void *)next, pair, sizeof pair)) return -EPERM;
    }
    return old ? put(old, pair, sizeof pair) : 0;
}

static unsigned char cmos(unsigned char reg)
{
    unsigned char result;
    __asm__ volatile ("outb %0,$0x70" :: "a"(reg));
    __asm__ volatile ("inb $0x71,%0" : "=a"(result));
    return result;
}

/* QEMU PC's UTC RTC. Handle 12-hour and BCD modes, including the update window.
   The machine profile assumes the two-digit year denotes 2000 through 2099. */
static word rtc(void)
{
    static const unsigned short days[12] =
        {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    static const unsigned char regs[6] = {0, 2, 4, 7, 8, 9};
    unsigned v[6];
    for (unsigned retry = 0; retry < 10000; ++retry) {
        if (cmos(10) & 128) continue;
        unsigned flags = cmos(11);
        for (unsigned i = 0; i < 6; ++i) v[i] = cmos(regs[i]);
        if ((cmos(10) & 128) || v[0] != cmos(0)) continue;
        unsigned pm = v[2] & 128;
        v[2] &= 127;
        if (!(flags & 4))
            for (unsigned i = 0; i < 6; ++i)
                v[i] = (v[i] >> 4) * 10 + (v[i] & 15);
        if (!(flags & 2)) v[2] = v[2] % 12 + (pm ? 12 : 0);
        unsigned y = v[5], m = v[4];
        if (m < 1 || m > 12 || y > 99 || v[3] < 1 || v[3] > 31 ||
            v[2] >= 24 || v[1] >= 60 || v[0] >= 60) return 0;
        word d = y * 365 + (y + 3) / 4 + days[m - 1] + v[3] - 1;
        if (m > 2 && !(y % 4)) ++d;
        return 946684800UL + d * 86400 + v[2] * 3600 + v[1] * 60 + v[0];
    }
    return 0;
}

/* QEMU's PIT-calibrated counter runs even with the NIC absent and IRQs
   masked. The RTC supplies the UTC epoch once, never a monotonic delta. */
static word uptime_ms(void)
{
    return net_millis() - timer_start;
}

static int read_clock(int id, word *ms)
{
    word now = uptime_ms();
    if (id == 0 || id == 5) {           /* REALTIME and REALTIME_COARSE */
        if (!wall_origin) {
            word seconds = rtc();
            if (!seconds) return -EIO;
            wall_origin = seconds * 1000 - now;
        }
        now += wall_origin;
    }
    *ms = now;
    return 0;
}

static long clock_value(int id, word addr, int resolution, int timeval)
{
    /* REALTIME, MONOTONIC, MONOTONIC_RAW, both COARSE clocks, BOOTTIME. */
    if (id != 0 && id != 1 && id != 4 && id != 5 && id != 6 && id != 7)
        return -EINVAL;
    if (resolution && !addr) return 0;
    word ms = 1;
    if (!resolution && read_clock(id, &ms)) return -EIO;
    word pair[2] = {ms / 1000, (ms % 1000) * (timeval ? 1000 : 1000000)};
    return put(addr, pair, sizeof pair);
}

/* Copy and validate all user arguments before the scheduler may change
   the active address space. Relative durations round past a partial tick. */
static long delay_ms(int id, int absolute, word request, word *delay)
{
    long ts[2];
    if (!user_ok(request, sizeof ts)) return -EFAULT;
    memcpy(ts, (const void *)request, sizeof ts);
    if (ts[0] < 0 || (word)ts[1] >= 1000000000) return -EINVAL;
    if ((word)ts[0] > (~0UL - 1000) / 1000) return -EOVERFLOW;
    word ms = (word)ts[0] * 1000 + (ts[1] + 999999) / 1000000;
    if (absolute) {
        word now;
        if (read_clock(id, &now)) return -EIO;
        ms = ms > now ? ms - now : 0;
    } else if (ms) {
        ++ms;
    }
    *delay = ms;
    return 0;
}

static long sleep_until(int id, unsigned flags, word request)
{
    if (id != 0 && id != 1 && id != 7) return -EINVAL;
    if (flags & ~1u) return -EINVAL; /* TIMER_ABSTIME */
    word delay;
    long err = delay_ms(id, flags, request, &delay);
    if (err || !delay) return err;
    ++current.self.switches;
    return task_sleep(delay);
}

/* Private keys combine the process slot and virtual address. Shared memfd
   aliases rendezvous on the physical backing word across address spaces. */
static word futex_key(word addr, int private)
{
    const struct mapping *m = private ? NULL : shared_range(addr, 4);
    if (m) return m->physical + (addr - SHM_USER) % WINDOW;
    return (1UL << 63) | ((word)active << 32) | addr;
}

static long futex(word addr, unsigned op, unsigned val, word timeout, unsigned mask)
{
    enum { WAIT = 0, WAKE = 1, WAIT_BITSET = 9, WAKE_BITSET = 10,
           PRIVATE = 128, REALTIME = 256 };
    unsigned cmd = op & ~(PRIVATE | REALTIME);
    if (cmd != WAIT && cmd != WAKE && cmd != WAIT_BITSET && cmd != WAKE_BITSET)
        return -ENOSYS;
    if ((op & REALTIME) && cmd != WAIT_BITSET) return -ENOSYS;
    if (cmd == WAIT || cmd == WAKE) mask = ~0u;
    if (!mask || (addr & 3)) return -EINVAL;
    if (!user_ok(addr, 4)) return -EFAULT;

    word key = futex_key(addr, op & PRIVATE);
    if (cmd == WAKE || cmd == WAKE_BITSET) {
        if ((int)val < 0) return -EINVAL;
        return val ? task_futex_wake(key, mask, val) : 0;
    }
    if (*(const volatile unsigned *)addr != val) return -EAGAIN;
    word delay = ~0UL;
    if (timeout) {
        long err = delay_ms((op & REALTIME) ? 0 : 1, cmd == WAIT_BITSET, timeout, &delay);
        if (err) return err;
        if (!delay) return -110; /* ETIMEDOUT */
    }
    ++current.self.switches;
    return task_futex_wait(key, mask, delay);
}

static long sys_info(word addr)
{
    /* Offsets in x86-64 struct sysinfo, including the two alignment gaps. */
    word info[14] = {0};
    info[0] = uptime_ms() / 1000;
    info[4] = LAST - FIRST;
    info[5] = MAP_START - current.heap;
    for (word i = (MAP_START - FIRST) / PAGE; i < (MAP_END - FIRST) / PAGE; ++i)
        if (!current.pages[i]) info[5] += PAGE;
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i)
        if (threads[i].tid) ++info[10];
    info[13] = 1;
    return put(addr, info, sizeof info);
}

static long random_bytes(word addr, word count, word flags)
{
    if (flags & ~3UL) return -EINVAL;
    if (!count) return 0;
    unsigned a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
    if (!(c & (1u << 30))) return -ENOSYS;
    if (count > 256) count = 256;
    if (!user_writable(addr, count)) return -EFAULT;
    word pos = 0;
    while (pos < count) {
        word sample;
        unsigned char valid;
        for (int attempt = 0; attempt < 10; ++attempt) {
            __asm__ volatile ("rdrand %0; setc %1"
                              : "=r"(sample), "=qm"(valid) :: "cc");
            if (valid) break;
        }
        if (!valid) return pos ? (long)pos : -EAGAIN;
        word n = count - pos < 8 ? count - pos : 8;
        memcpy((void *)(addr + pos), &sample, n);
        pos += n;
    }
    return (long)pos;
}

void runtime_init(void)
{
    runtime_unmap_shared();
    /* PID 1 starts in the bootstrap group (0) and calls setsid(). exec
       preserves group, session, umask and signal mask. Discard old user
       handler addresses, keeping only ignored dispositions (SIG_IGN). */
    if (!initialized) {
        /* First use, also on a warm reboot: GRUB scratch and old images
           cannot leak to a new task. Unused slots consume no boot time. */
        clear_bytes(backing(0), LAST - FIRST);
        current.pid = process_id();
        local.tid = current.pid;
        current.umask = 0022;
        timer_start = net_millis();
        wall_origin = rtc() * 1000;
        initialized = 1;
    } else {
        record_peak(private_pages());
    }
    for (unsigned i = 0; i < 64; ++i) {
        word ignored = current.actions[i].handler == 1;
        current.actions[i] = (struct action){ .handler = ignored };
    }
    memset(current.pages, 0, sizeof current.pages);
    current.heap = HEAP;
    local.fs = local.gs = local.clear_tid = 0;
    set_base(FS_BASE, 0);
    set_base(GS_BASE, 0);
    nx = (msr(0xc0000080u) & (1u << 11)) ? 1UL << 63 : 0;
    for (word i = 0; i < PAGES; ++i) {
        word addr = FIRST + i * PAGE;
        if (addr < MAP_START || addr >= MAP_END)
            current.pages[i] = ALLOCATED | READ | WRITE | EXEC;
        update(i, ptes[i]);
    }
    install_space();
}

/* A clean PTE denotes a page known to contain only zeroes. A dirty page
   may contain any data, including an ELF segment that is now read-only.
   Changing permissions never discards this history. CR3 reloads invalidate
   stale TLB entries after clearing hardware-maintained dirty bits. */
void runtime_user_zeroed(void)
{
    for (word i = 0; i < PAGES; ++i) ptes[i] &= ~(word)PTE_DIRTY;
    flush();
}

void runtime_clear_user(void)
{
    word base = backing(active);
    for (word i = 0; i < PAGES; ++i) {
        if (!(ptes[i] & PTE_DIRTY)) continue;
        clear_bytes(base + i * PAGE, PAGE);
        ptes[i] &= ~(word)PTE_DIRTY;
    }
    flush();
}

int runtime_fork(unsigned slot, int child_pid, word clear_tid)
{
    if (slot == active || slot >= RUNTIME_SLOTS || spaces[slot].state.pid || child_pid <= 0 ||
        process_state(child_pid)) return -EAGAIN;
    if (current.fb_length && display_acquire() < 0) return -EIO;

    struct space *child = &spaces[slot];
    const struct space *parent = &spaces[active];
    child->state = current;
    child->state.pid = child_pid;
    threads[slot] = (struct thread_state){
        .fs = msr(FS_BASE), .gs = msr(GS_BASE), .mask = local.mask,
        .owner = slot, .tid = child_pid, .clear_tid = clear_tid
    };
    child->state.children = (struct usage){0};
    if (current.fb_length) memcpy(child->pixels, parent->pixels, sizeof child->pixels);
    for (unsigned i = 0; i < SHM_SLOTS; ++i) {
        if (!current.shared[i].length) continue;
        vfs_shm_ref(current.shared[i].id);
        memcpy(child->shared[i], parent->shared[i], sizeof child->shared[i]);
    }

    /* Every initialized private PTE is present, even for supervisor-only
       holes. Scrub a slot once, then only its previous dirty pages need
       clearing when the new parent has zeroes in those positions. */
    word base = backing(slot), source = backing(active), copied = 0;
    if (!child->user[0]) clear_bytes(base, LAST - FIRST);
    for (word i = 0; i < PAGES; ++i) {
        word addr = base + i * PAGE;
        word dirty = ptes[i] & PTE_DIRTY;
        if (dirty) {
            copy_bytes(addr, source + i * PAGE, PAGE);
            ++copied;
        } else if (child->user[i] & PTE_DIRTY) {
            clear_bytes(addr, PAGE);
        }
        child->user[i] = private_entry(addr, current.pages[i], dirty);
    }
    record_peak(copied);
    child->state.self = (struct usage){ .peak_pages = copied };
    return 0;
}

void runtime_clone_thread(unsigned slot, int tid, word tls, word clear_tid)
{
    /* clone() has already validated the TLS pointer, TID and stack. */
    threads[slot] = (struct thread_state){
        .fs = tls == ~0UL ? msr(FS_BASE) : tls, .gs = msr(GS_BASE),
        .mask = local.mask, .owner = active, .tid = tid, .clear_tid = clear_tid
    };
}

void runtime_thread_exit(void)
{
    /* Recheck the address at exit: a sibling could have unmapped the
       stack. Store zero before waking the waiter in pthread_join(). */
    word addr = local.clear_tid;
    if (addr && user_writable(addr, sizeof(int))) {
        int zero = 0;
        memcpy((void *)addr, &zero, sizeof zero);
        task_futex_wake(futex_key(addr, 0), ~0u, 1);
    }
    local = (struct thread_state){0};
}

void runtime_switch(unsigned slot)
{
    if (slot == running || slot >= RUNTIME_SLOTS || !threads[slot].tid) return;
    if (local.tid) {
        local.fs = msr(FS_BASE);
        local.gs = msr(GS_BASE);
    }
    running = slot;
    if (active != local.owner) {
        active = local.owner;
        install_space();
    }
    set_base(FS_BASE, local.fs);
    set_base(GS_BASE, local.gs);
}

void runtime_drop(unsigned parent_slot)
{
    runtime_unmap_shared();
    if (parent_slot < RUNTIME_SLOTS && parent_slot != active) {
        struct runtime *parent = &spaces[parent_slot].state;
        if (parent->pid) {
            record_peak(private_pages());
            merge_usage(&parent->children, &current.self);
            merge_usage(&parent->children, &current.children);
        }
    }
    /* Leave PTE dirty history intact for the next occupant. The scheduler
       must switch to a live slot before returning to user mode. */
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i)
        if (threads[i].owner == active) threads[i] = (struct thread_state){0};
    current.pid = 0;
}

/* Signal dispositions and masks support libc queries and inheritance.
   The process layer handles signal delivery and scheduling. */
long runtime_call(long nr, word a, word b, word c, word d, word e, word f)
{
    int pid = process_id();
    unsigned id_zero = 0;
    word zero = 0;
    switch (nr) {
    case 9:
        if ((d & 1) && !(d & MAP_ANONYMOUS) && !vfs_is_package((int)e))
            return map_shared(b, c, d, (int)e, f);
        return map_private(a, b, c, d, (int)e, f);
    case 10:
        if (a >= SHM_USER) return change_shm(a, b, c, 0);
        return change_pages(a, b, c, 0);
    case 11:
        if (a == FB_USER && current.fb_length) {
            if (b != current.fb_length &&
                b != ((current.fb_length + PAGE - 1) & ~(word)(PAGE - 1))) return -EINVAL;
            runtime_unmap_fb();
            return 0;
        }
        if (a >= SHM_USER) return change_shm(a, b, 0, 1);
        return change_pages(a, b, 0, 1);
    case 12: /* brk returns the unchanged break on failure */
        if (a >= HEAP && a <= MAP_START) {
            if (a > current.heap)
                clear_bytes(current.heap, a - current.heap);
            current.heap = a;
        }
        return current.heap;
    case 13: return signal_action(a, b, c, d);
    case 14: return signal_mask(a, b, c, d);
    case 35: return sleep_until(1, 0, a); /* nanosleep */
    case 39: return pid;
    case 186: return local.tid;
    case 62: /* kill */
        if (b > 64) return -EINVAL;
        if ((int)a > 0 && !process_state((int)a)) return -ESRCH;
        if ((int)a < -1 && !group_exists(-(long)(int)a, 0)) return -ESRCH;
        return b ? -ENOSYS : 0;
    case 63: {
        static const char name[6][65] = {
            "Usherb", "usherb", USHERB_VERSION, "Usherb Kernel", "x86_64", "(none)"
        };
        return put(a, name, sizeof name);
    }
    case 95: {
        word old = current.umask;
        current.umask = a & 0777;
        return old;
    }
    case 96: /* gettimeofday */
        if (b && put(b, &zero, 8)) return -EFAULT;
        return a ? clock_value(0, a, 0, 1) : 0;
    case 97: return limits(0, a, 0, b);
    case 98: /* rusage memory counters cover the whole address space */
        if ((int)a == -1) return put_usage(b, &current.children);
        if ((int)a != 0 && (int)a != 1) return -EINVAL;
        record_peak(private_pages());
        return put_usage(b, &current.self);
    case 99: return sys_info(a);
    case 102: case 104: case 107: case 108: return 0; /* root */
    case 109: return set_group((int)a, (int)b);
    case 110: return process_parent_id();
    case 111: return runtime_pgid();
    case 112: /* setsid */
        if (group_exists(pid, 0)) return -EPERM;
        current.sid = current.pgid = pid;
        return pid;
    case 115: return (int)a < 0 ? -EINVAL : 0; /* no supplementary groups */
    case 118: case 120: /* getresuid/getresgid */
        if (put(a, &id_zero, 4) || put(b, &id_zero, 4)) return -EFAULT;
        return put(c, &id_zero, 4);
    case 121: case 124: { /* getpgid/getsid */
        const struct runtime *p = process_state((int)a);
        if (!p) return -ESRCH;
        return nr == 124 ? p->sid : p->pgid;
    }
    case 127: return b == 8 ? put(a, &zero, 8) : -EINVAL; /* rt_sigpending */
    case 143: case 145: /* sched_getparam / sched_getscheduler */
        if (!process_state((int)a)) return -ESRCH;
        return nr == 145 ? 0 : put(b, &id_zero, sizeof id_zero); /* SCHED_OTHER */
    case 146: case 147: return a ? -EINVAL : 0;
    case 158: /* arch_prctl */
        if (a == 0x1001 || a == 0x1002) {
            if (b && !user_ok(b, 1)) return -EPERM;
            set_base(a == 0x1002 ? FS_BASE : GS_BASE, b);
            return 0;
        }
        if (a == 0x1003 || a == 0x1004) {
            word base = msr(a == 0x1003 ? FS_BASE : GS_BASE);
            return put(b, &base, 8);
        }
        return -EINVAL;
    case 160: return limits(0, a, b, 0);
    case 201: { /* time */
        word now;
        if (read_clock(0, &now)) return -EIO;
        now /= 1000;
        if (a && put(a, &now, 8)) return -EFAULT;
        return now;
    }
    case 202: return futex(a, (unsigned)b, (unsigned)c, d, (unsigned)f);
    case 204: { /* sched_getaffinity: raw syscall returns mask byte count */
        if (b < sizeof(word) || b % sizeof(word)) return -EINVAL;
        if (!process_state((int)a)) return -ESRCH;
        word mask = 1;
        if (put(c, &mask, sizeof mask)) return -EFAULT;
        return sizeof mask;
    }
    case 218: /* set_tid_address */
        if (a && !user_writable(a, sizeof(int))) return -EFAULT;
        local.clear_tid = a;
        return local.tid;
    case 228: case 229: return clock_value((int)a, b, nr == 229, 0);
    case 230: return sleep_until((int)a, (unsigned)b, c); /* clock_nanosleep */
    case 302: return limits((int)a, b, c, d);
    case 309: /* getcpu: CPU 0, NUMA node 0, obsolete cache ignored */
        if (a && put(a, &id_zero, sizeof id_zero)) return -EFAULT;
        return b ? put(b, &id_zero, sizeof id_zero) : 0;
    case 318: return random_bytes(a, b, c);
    default: return -ENOSYS;
    }
}
