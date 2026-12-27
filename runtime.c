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

enum {
    EPERM = 1, ESRCH = 3, EIO = 5, EBADF = 9, EAGAIN = 11, ENOMEM = 12,
    EFAULT = 14, EEXIST = 17, EINVAL = 22, ENOSYS = 38, EOVERFLOW = 75,
    PAGE = 4096, FIRST = 4 << 20, LAST = 96 << 20,
    HEAP = 16 << 20, MAP_START = 32 << 20, MAP_END = 80 << 20,
    PAGES = (LAST - FIRST) / PAGE, SNAPSHOT = 128 << 20,
    POOL_PAGES = ((220 << 20) - SNAPSHOT) / PAGE, PTE_DIRTY = 1 << 6,
    READ = 1, WRITE = 2, EXEC = 4, ALLOCATED = 8
};

#define FS_BASE 0xc0000100u
#define CANT_MASK ((1UL << (9 - 1)) | (1UL << (19 - 1))) /* KILL, STOP */

struct action { word handler, flags, restorer, mask; };
struct usage { word peak_pages, switches; };
struct runtime {
    struct usage self, children;
    word fs, heap, mask, umask;
    int pgid, sid;
    word fb_length, fb_prot;
    struct action actions[64];
    unsigned char pages[PAGES];
};

/* Packed data pages live in the supervisor-only 128..220 MiB pool. Reuse
   a spare bit in each suspended page's mode byte for its dirty flag. */
_Static_assert(POOL_PAGES == PAGES, "one full address space must fit");
_Static_assert(!(PTE_DIRTY & (READ | WRITE | EXEC | ALLOCATED)), "page flags overlap");
struct snapshot {
    struct runtime state;
    word first;
    int pid, baseline;
};
static struct runtime current;
static struct snapshot parents[RUNTIME_MAX_PARENTS];
static unsigned depth;
static word used_pages;
/* The CPU updates dirty bits even when Usherb itself writes guest memory. */
static volatile word ptes[PAGES] __attribute__((aligned(PAGE)));
static int zero_baseline, initialized;
static word nx, timer_start, wall_origin;

static word msr(unsigned number)
{
    unsigned lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(number));
    return ((word)hi << 32) | lo;
}

static void set_fs(word base)
{
    __asm__ volatile ("wrmsr" :: "c"(FS_BASE), "a"((unsigned)base),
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

/* Supervisor can still snapshot the whole guest, including PROT_NONE,
   with CR0.WP clear. User access is controlled independently for each page. */
static void update(word i, word dirty)
{
    unsigned mode = current.pages[i];
    word flags = 1;
    if (mode & (READ | WRITE | EXEC)) flags |= 4;
    if (mode & WRITE) flags |= 2;
    if (!(mode & EXEC)) flags |= nx;
    ptes[i] = (FIRST + i * PAGE) | flags | (dirty & PTE_DIRTY);
}

/* Dedicated virtual aperture outside guest RAM and fork snapshots. Only
   actual pixel pages are user-accessible, never the entire PCI BAR. */
enum { FB_USER = 322UL << 20 };
_Static_assert(FB_BYTES <= (2UL << 20), "one L2 slot for the display");
static volatile word pixel_pt[512] __attribute__((aligned(PAGE)));

static void install_fb_pages(void)
{
    const word mask = 0x000ffffffffff000UL;
    word *l4 = (word *)(cr3() & mask);
    word *l3 = (word *)(l4[0] & mask);
    word *l2 = (word *)(l3[0] & mask);
    word pages = (current.fb_length + PAGE - 1) / PAGE;
    word flags = 0x1d | nx; /* present, user, uncached, never executable */
    if (current.fb_prot & WRITE) flags |= 2;
    word base = display_physical();
    for (unsigned i = 0; i < 512; ++i)
        pixel_pt[i] = i < pages ? ((base + i * PAGE) | flags) : 0;
    l2[FB_USER >> 21] = pages ? ((word)pixel_pt | 7) : 0;
    flush();
}

void runtime_unmap_fb(void)
{
    if (!current.fb_length) return;
    current.fb_length = current.fb_prot = 0;
    install_fb_pages();
    display_release();
}

static long map_fb(word length, word prot, word flags, int fd, word offset)
{
    int access = vfs_framebuffer(fd);
    if (!access) return -ENOSYS;
    if (flags != 1 || offset || !length || length > FB_BYTES) return -EINVAL;
    if (!(access & 1) || !prot || (prot & ~(word)(READ | WRITE)) ||
        ((prot & WRITE) && !(access & 2))) return -13; /* EACCES */
    if (current.fb_length) return -16; /* EBUSY */
    if (display_acquire() < 0) return -EIO;
    current.fb_length = length;
    current.fb_prot = prot;
    install_fb_pages();
    return FB_USER;
}

int user_ok(word addr, word size)
{
    if (addr >= FB_USER) {
        word offset = addr - FB_USER;
        return offset < current.fb_length && size <= current.fb_length - offset;
    }
    if (addr < FIRST || addr >= LAST || size > LAST - addr) return 0;
    if (!size) return 1;
    for (word i = (addr - FIRST) / PAGE; i * PAGE < addr - FIRST + size; ++i)
        if (!(current.pages[i] & 7)) return 0;
    return 1;
}

int user_str(word addr, word max)
{
    for (word n = 0; n < max; ++n, ++addr) {
        if ((!n || !(addr % PAGE)) && !user_ok(addr, 1)) return 0;
        if (!*(const char *)addr) return 1;
    }
    return 0;
}

int user_writable(word addr, word size)
{
    if (!user_ok(addr, size)) return 0;
    if (addr >= FB_USER) return (current.fb_prot & WRITE) != 0;
    if (!size) return 1;
    for (word i = (addr - FIRST) / PAGE; i * PAGE < addr - FIRST + size; ++i)
        if (!(current.pages[i] & WRITE)) return 0;
    return 1;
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
    if (!zero_baseline) return PAGES;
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
        current.pages[first + j] = ALLOCATED | prot;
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
        for (word i = start; i < end; ++i)
            if (!current.pages[i]) return -ENOMEM;
    for (word i = start; i < end; ++i) {
        current.pages[i] = unmap ? 0 : ALLOCATED | prot;
        update(i, ptes[i]);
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
    word mask = current.mask, bits;
    if (set) {
        if (!user_ok(set, sizeof bits)) return -EFAULT;
        memcpy(&bits, (void *)set, sizeof bits);
        if (how == 0) mask |= bits;
        else if (how == 1) mask &= ~bits;
        else if (how == 2) mask = bits;
        else return -EINVAL;
    }
    if (old && put(old, &current.mask, 8)) return -EFAULT;
    current.mask = mask & ~CANT_MASK;
    return 0;
}

int runtime_pgid(void) { return current.pgid; }
int runtime_sid(void) { return current.sid; }

/* All live processes other than the caller are suspended ancestors. */
static const struct runtime *process_state(int pid)
{
    if (!pid || pid == process_id()) return &current;
    for (unsigned i = 0; i < depth; ++i)
        if (parents[i].pid == pid) return &parents[i].state;
    return NULL;
}

static int group_exists(long group, int same_session)
{
    if (current.pgid == group) return 1;
    for (unsigned i = 0; i < depth; ++i) {
        const struct runtime *p = &parents[i].state;
        if (p->pgid == group && (!same_session || p->sid == current.sid))
            return 1;
    }
    return 0;
}

static long limits(int pid, word resource, word next, word old)
{
    static const word maximum[16] = {
        ~0UL, ~0UL, MAP_START - HEAP, LAST - MAP_END, 0, LAST - FIRST,
        RUNTIME_MAX_PARENTS + 1, 256, 0, LAST - FIRST, 0, 0, 0, 0, 0, ~0UL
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

static long sleep_until(int id, unsigned flags, word request)
{
    if (id != 0 && id != 1 && id != 7) return -EINVAL;
    if (flags & ~1u) return -EINVAL; /* TIMER_ABSTIME */
    long ts[2];
    if (!user_ok(request, sizeof ts)) return -EFAULT;
    memcpy(ts, (const void *)request, sizeof ts);
    if (ts[0] < 0 || (word)ts[1] >= 1000000000) return -EINVAL;
    if ((word)ts[0] > (~0UL - 1000) / 1000) return -EOVERFLOW;
    word delay = (word)ts[0] * 1000 + (ts[1] + 999999) / 1000000;
    if (!delay) return 0;

    /* For relative waits, allow one extra tick for the unknown fraction
       of the first millisecond. Absolute deadlines are rounded up once. */
    if (flags) {
        word now;
        if (read_clock(id, &now)) return -EIO;
        if (delay <= now) return 0;
        delay -= now;
    } else {
        ++delay;
    }
    word begin = uptime_ms();
    for (;;) {
        word passed = uptime_ms() - begin;
        if (passed >= delay) return 0;
        /* Same wakeups as console_getc: IRQ0 at ~18 Hz, keyboard, UART.
           No asynchronous signals, so remaining-time pointers are unused. */
        if (delay - passed > 55)
            __asm__ volatile ("sti; hlt; cli" ::: "memory");
        else
            __asm__ volatile ("pause");
    }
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
    info[10] = depth + 1;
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
    runtime_unmap_fb();
    /* PID 1 starts in the bootstrap group (0) and calls setsid(). exec
       preserves group, session, umask and signal mask. Discard old user
       handler addresses, keeping only ignored dispositions (SIG_IGN). */
    if (!initialized) {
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
    current.fs = 0;
    set_fs(0);
    nx = (msr(0xc0000080u) & (1u << 11)) ? 1UL << 63 : 0;
    for (word i = 0; i < PAGES; ++i) {
        word addr = FIRST + i * PAGE;
        if (addr < MAP_START || addr >= MAP_END)
            current.pages[i] = ALLOCATED | READ | WRITE | EXEC;
        update(i, ptes[i]);
    }
    /* Boot has already set U/S in the two upper levels. All table pages
       and this array are identity-mapped, below the guest region. */
    const word address = 0x000ffffffffff000UL;
    word *l4 = (word *)(cr3() & address);
    word *l3 = (word *)(l4[0] & address);
    word *l2 = (word *)(l3[0] & address);
    for (word i = 0; i < PAGES; i += 512)
        l2[(FIRST >> 21) + i / 512] = (word)&ptes[i] | 7;
    flush();
}

/* A clean PTE denotes a page known to contain only zeroes. A dirty page
   may contain any data, including an ELF segment that is now read-only.
   Changing permissions never discards this history. CR3 reloads invalidate
   stale TLB entries after clearing hardware-maintained dirty bits. */
void runtime_user_zeroed(void)
{
    for (word i = 0; i < PAGES; ++i) ptes[i] &= ~(word)PTE_DIRTY;
    flush();
    zero_baseline = 1;
}

void runtime_clear_user(void)
{
    if (!zero_baseline) {
        clear_bytes(FIRST, LAST - FIRST);
    } else {
        for (word i = 0; i < PAGES; ++i)
            if (ptes[i] & PTE_DIRTY) clear_bytes(FIRST + i * PAGE, PAGE);
    }
    runtime_user_zeroed();
}

/* The guest is stopped on the only CPU. No user pages can become dirty
   between the capacity check and the copy. Neither pass clears child PTEs:
   a subsequent exec still has to zero every byte inherited from the parent. */
int runtime_save(void)
{
    if (depth == RUNTIME_MAX_PARENTS) return -EAGAIN;
    word needed = private_pages();
    if (needed > POOL_PAGES - used_pages) return -ENOMEM;

    /* The child and suspended parent each own a mapping reference. */
    if (current.fb_length && display_acquire() < 0) return -EIO;
    struct snapshot *saved = &parents[depth];
    saved->pid = process_id();
    saved->first = used_pages;
    saved->baseline = zero_baseline;
    record_peak(needed);
    ++current.self.switches; /* Parent yields to the synchronous child. */
    saved->state = current;
    current.self = (struct usage){ .peak_pages = needed };
    current.children = (struct usage){0};
    saved->state.fs = msr(FS_BASE);
    for (word i = 0; i < PAGES; ++i) {
        if (zero_baseline && !(ptes[i] & PTE_DIRTY)) continue;
        saved->state.pages[i] |= PTE_DIRTY;
        copy_bytes(SNAPSHOT + used_pages * PAGE, FIRST + i * PAGE, PAGE);
        ++used_pages;
    }
    ++depth;
    return 0;
}

void runtime_restore(void)
{
    if (!depth) return;
    runtime_unmap_fb();
    const struct snapshot *saved = &parents[depth - 1];
    record_peak(private_pages());
    /* Account completed children here, including pending wait statuses. */
    struct usage child = current.self;
    merge_usage(&child, &current.children);
    current = saved->state;
    merge_usage(&current.children, &child);
    if (current.fb_length) install_fb_pages();
    set_fs(current.fs);

    /* Replay packed pages in virtual address order. Pages that were
       clean in the parent but dirtied by its child must become zero again. */
    word next = saved->first;
    for (word i = 0; i < PAGES; ++i) {
        word addr = FIRST + i * PAGE;
        unsigned dirty = current.pages[i] & PTE_DIRTY;
        current.pages[i] &= ~PTE_DIRTY;
        if (dirty) {
            copy_bytes(addr, SNAPSHOT + next * PAGE, PAGE);
            ++next;
        } else if (ptes[i] & PTE_DIRTY) {
            clear_bytes(addr, PAGE);
        }
        update(i, dirty);
    }
    flush();
    zero_baseline = saved->baseline;
    used_pages = saved->first;
    --depth;
}

/* Signal dispositions/masks support libc queries and inheritance. There is
   no asynchronous delivery, so kill only supports existence tests. */
long runtime_call(long nr, word a, word b, word c, word d, word e, word f)
{
    int pid = process_id();
    unsigned id_zero = 0;
    word zero = 0;
    switch (nr) {
    case 9:
        if ((d & 1) && !(d & MAP_ANONYMOUS))
            return map_fb(b, c, d, (int)e, f);
        return map_private(a, b, c, d, (int)e, f);
    case 10: return change_pages(a, b, c, 0);
    case 11:
        if (a == FB_USER && current.fb_length) {
            if (b != current.fb_length &&
                b != ((current.fb_length + PAGE - 1) & ~(word)(PAGE - 1))) return -EINVAL;
            runtime_unmap_fb();
            return 0;
        }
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
    case 24: return 0; /* sched_yield: no other runnable thread */
    case 35: return sleep_until(1, 0, a); /* nanosleep */
    case 39: case 186: return pid; /* getpid, gettid */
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
    case 98: /* getrusage: process and thread coincide on a single thread */
        if ((int)a == -1) return put_usage(b, &current.children);
        if ((int)a != 0 && (int)a != 1) return -EINVAL;
        record_peak(private_pages());
        return put_usage(b, &current.self);
    case 99: return sys_info(a);
    case 102: case 104: case 107: case 108: return 0; /* root */
    case 109: { /* setpgid: the only runnable process has no live children */
        int group = (int)b ? (int)b : pid;
        if (group < 0) return -EINVAL;
        if ((int)a && (int)a != pid) return -ESRCH;
        if (current.sid == pid || (group != pid && !group_exists(group, 1)))
            return -EPERM;
        current.pgid = group;
        return 0;
    }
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
    case 158: /* arch_prctl */
        if (a == 0x1002) {
            if (b && !user_ok(b, 1)) return -EPERM;
            set_fs(b);
            return 0;
        }
        if (a == 0x1003) {
            word base = msr(FS_BASE);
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
    case 202: { /* futex: single runnable thread, no sleeping peers */
        unsigned op = (unsigned)b & ~128u; /* FUTEX_PRIVATE_FLAG */
        if (op != 0 && op != 1 && op != 9 && op != 10) return -ENOSYS;
        if ((a & 3) || ((op == 9 || op == 10) && !(unsigned)f)) return -EINVAL;
        if (!user_ok(a, 4)) return -EFAULT;
        if (op == 1 || op == 10) return 0; /* WAKE / WAKE_BITSET */
        if (*(const unsigned *)a != (unsigned)c) return -EAGAIN;
        if (d) {
            if (!user_ok(d, 16)) return -EFAULT;
            const long *ts = (const long *)d;
            if (ts[0] < 0 || (word)ts[1] >= 1000000000) return -EINVAL;
            if (!ts[0] && !ts[1]) return -110; /* ETIMEDOUT */
        }
        return -ENOSYS; /* no scheduler for blocking waits yet */
    }
    case 204: { /* sched_getaffinity: raw syscall returns mask byte count */
        if (b < sizeof(word) || b % sizeof(word)) return -EINVAL;
        if (!process_state((int)a)) return -ESRCH;
        word mask = 1;
        if (put(c, &mask, sizeof mask)) return -EFAULT;
        return sizeof mask;
    }
    case 218: /* set_tid_address: no siblings can observe the exit store */
        if (a && !user_writable(a, 4)) return -EFAULT;
        return pid;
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
