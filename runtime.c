/* SPDX-License-Identifier: GPL-2.0-only */
#include "build/usherb_version.h"
#include "runtime.h"
#include "rtl8139.h"
#include "string.h"
#include "vfs.h"
#include "display.h"
#ifdef NATIVE_DESKTOP
#include "kernel.h"
#include "arch.h"
#ifdef NATIVE_DIAGNOSTICS
#include "packages.h"
#include <elf.h>
struct moz_image { const unsigned char *file; unsigned long size, base; };
#endif
#endif

typedef unsigned long word;
extern int process_id(void);
extern int process_parent_id(void);
extern int process_child(int pid);
extern long task_sleep(word milliseconds);
extern long task_futex_wait(word key, unsigned mask, word timeout_ms);
extern long task_futex_wake(word key, unsigned mask, unsigned limit);

enum {
    EPERM = 1, ESRCH = 3, EIO = 5, EBADF = 9, EAGAIN = 11, ENOMEM = 12,
    EFAULT = 14, EEXIST = 17, EINVAL = 22, ENOSPC = 28, ENOSYS = 38, EOVERFLOW = 75,
    PAGE = 4096, LAST = 196 << 20,
#ifdef NATIVE_DESKTOP
    FIRST = 2 << 20, HEAP = 96 << 20, MAP_START = 128 << 20, MAP_END = 180 << 20,
#else
    FIRST = 4 << 20, HEAP = 16 << 20, MAP_START = 32 << 20, MAP_END = 180 << 20,
#endif
    PAGES = (LAST - FIRST) / PAGE, PTE_DIRTY = 1 << 6,
#ifdef NATIVE_DESKTOP
#define SHM_USER (3UL << 30)
    SHM_BASE = VFS_IPC_END, SHM_END = VFS_SHM_END,
    SHM_SLOTS = 256, WINDOW = 16 << 20, SHM_TABLES = WINDOW >> 21,
    SHM_BANK = (1 << 30) / WINDOW,
#define SHM_LIMIT (maps.compat ? SHM_BANK : SHM_SLOTS)
#define MAX_SHARED VFS_SHM_OBJECT_MAX
#else
#define SHM_LIMIT SHM_SLOTS
#define MAX_SHARED WINDOW
    SHM_USER = 324 << 20, SHM_BASE = 288 << 20,
    SHM_END = 304 << 20, SHM_SLOTS = 6, WINDOW = 4 << 20,
#endif
    READ = 1, WRITE = 2, EXEC = 4, ALLOCATED = 8, SHARED_RO = 16
};

/* Linux v6.12 include/uapi/{linux,asm-generic}/mman*.h and
   arch/x86/include/uapi/asm/mman.h (GPL-2.0 WITH Linux-syscall-note). */
enum {
    MAP_SHARED = 0x01, MAP_PRIVATE = 0x02, MAP_FIXED = 0x10, MAP_ANONYMOUS = 0x20,
    MAP_32BIT = 0x40, MAP_DENYWRITE = 0x800, MAP_EXECUTABLE = 0x1000,
    MAP_NORESERVE = 0x4000, MAP_POPULATE = 0x8000, MAP_STACK = 0x20000,
    MAP_FIXED_NOREPLACE = 0x100000
};

/* Backing storage is page-granular even when fstat reports a partial
 * last page. Permit a view to end on that page, never the next object. */
static word shm_span(word bytes)
{
    return (bytes + PAGE - 1) & ~(word)(PAGE - 1);
}

#define FS_BASE 0xc0000100u
#define GS_BASE 0xc0000101u
#define CANT_MASK ((1UL << (9 - 1)) | (1UL << (19 - 1))) /* KILL, STOP */

struct action { word handler, flags, restorer, mask; };
struct usage { word peak_pages, switches, cpu_ms; };
struct mapping { word physical, length, prot; int id, readonly; };
/* A process has its own signal actions, umask and session even
   when a vfork child temporarily shares its caller's memory. */
struct vm_state {
    struct mapping shared[SHM_SLOTS];
    word heap, fb_length, fb_prot;
#ifdef NATIVE_DESKTOP
    word resident, tables, hint;
    word wide_aliases;
    word private_data; /* writable private mmap bytes, including lazy pages */
    int loading32;
    struct { word physical; int id; } fixed; /* one read-only memfd page */
    word heap32_start;
    int compat, direct_loader, dumpable;
#ifdef NATIVE_DIAGNOSTICS
    struct moz_image moz[3];
    unsigned shared_full;
#endif
#endif
};
#ifdef NATIVE_DESKTOP
/* Standard kill/tgkill signals coalesce per destination. Keep the sender
 * that made the signal pending. Realtime instances retain FIFO order. */
struct notice { int pid; uint16_t uid; uint8_t signo, directed; };
struct signal_queue {
    word bits;
    unsigned count;
    struct notice entries[32];
};
#endif
struct runtime {
    struct usage self, children;
    word umask;
    int pid, pgid, sid;
    struct action actions[64];
#ifdef NATIVE_DESKTOP
    unsigned vm;
    int data_limited;
    word data_soft, data_hard;
    struct child_info pending;
    struct signal_queue signals;
#else
    unsigned char pages[PAGES];
#endif
};

#ifdef NATIVE_DESKTOP
/* Valve Wine's fallback reservation is clipped to this exact interval in
   host/valve_wineserver.sh. Keep the two target layouts in sync. */
_Static_assert(MAP_START == 0x08000000 && MAP_END == 0x0b400000, "Win64 reservation");
#define FAR_ROOTS 255
#define HIGH (4UL << 30)
/* Large sparse reservations (including browser JIT arenas) do not
   allocate physical RAM until user pages are touched. */
#define TOP (48UL << 30)
/* The Desktop cache is mapped above the physical frame aliases.
   PDPT slot 2 is now private to each VM and used only by i386. */
#define EXT32_START (2UL << 30)
#define EXT32_COUNT ((SHM_USER - EXT32_START) >> 21)
/* Valve Wine (957ac7cf, dlls/ntdll/unix/virtual.c) reserves this bounded
   amd64 interval for thread blocks and shared user data. The old supervisor
   framebuffer alias now uses its own PDPT slot, never a user directory. */
#define LOW64_START 0x7f000000UL
#define LOW64_END   0x7fff0000UL
#define FIXED_DATA  0x7ffe0000UL
#define LOW64_INDEX (EXT32_COUNT + ((TOP - HIGH) >> 21))
#define LOW64_COUNT ((EXT32_START - LOW64_START) >> 21)
#define DIRECTORIES (LOW64_INDEX + LOW64_COUNT)
_Static_assert(FB_USER + FB_WINDOW == LOW64_START && LOW64_COUNT == 8 &&
               LOW64_START % (2UL << 20) == 0 && LOW64_END <= EXT32_START &&
               FIXED_DATA >= LOW64_START && FIXED_DATA + PAGE <= LOW64_END &&
               FIXED_DATA % PAGE == 0, "private amd64 low window");
#endif

/* boot.S clears this supervisor-only region. Each address space owns
   page tables, so switching tasks never copies the user image. */
struct space {
    struct runtime state;
    struct vm_state memory;
#ifndef NATIVE_DESKTOP
    _Alignas(PAGE) volatile word user[PAGES];
#endif
    _Alignas(PAGE) word pixels[FB_WINDOW / PAGE];
#ifdef NATIVE_DESKTOP
    _Alignas(PAGE) word shared[SHM_SLOTS * SHM_TABLES];
    _Alignas(PAGE) word directory[DIRECTORIES];
    word wide[FAR_ROOTS]; /* fits the unused tail of the final directory page */
#else
    word shared[SHM_SLOTS][WINDOW / PAGE];
#endif
};
#ifdef NATIVE_DESKTOP
/* boot.S clears this reserved slab, after the shared-memory pool.
 * Each process leader owns an address space. Threads reuse their leader's
 * directories and page tables without copying them. */
#define SPACE_BASE (NATIVE_SPACES_MIB * (1UL << 20))
#define SPACE_LIMIT (SPACE_BASE + NATIVE_SPACES_SIZE_MIB * (1UL << 20))
#define spaces ((struct space *)SPACE_BASE)
_Static_assert(EXT32_COUNT == 512, "one private directory for i386");
_Static_assert(VFS_SHM_END <= SPACE_BASE, "shared data overlaps page tables");
_Static_assert(SPACE_BASE + sizeof(struct space) * RUNTIME_SLOTS <= SPACE_LIMIT,
               "native page tables overlap the frame pool");
_Static_assert(RUNTIME_SLOTS == VFS_SLOTS, "scheduler and VFS capacity mismatch");
#else
#define spaces ((struct space *)(304UL << 20))
_Static_assert(sizeof(struct space) * RUNTIME_SLOTS <= (6UL << 20), "page table reserve");
#endif
_Static_assert(FB_MAX_BYTES <= FB_WINDOW && FB_USER % (2UL << 20) == 0 &&
               FB_WINDOW % (2UL << 20) == 0 &&
               (FB_USER >> 30) == ((FB_USER + FB_WINDOW - 1) >> 30), "framebuffer window");
_Static_assert(PAGES % 512 == 0 && WINDOW % (2UL << 20) == 0 &&
               SHM_USER % WINDOW == 0, "whole L2 slots");
#ifndef NATIVE_DESKTOP
_Static_assert((480UL << 20) + RUNTIME_SLOTS * (LAST - FIRST) <= FB_USER,
               "supervisor identity map");
#endif
#ifdef NATIVE_DESKTOP
/* x86-64 Linux stack_t. Keep the padding explicit and zero on copyout. */
struct altstack { word base; unsigned flags, pad; word size; };
_Static_assert(sizeof(struct altstack) == 24, "x86-64 stack_t");
#define SS_ONSTACK 1u
#define SS_DISABLE 2u
#define SS_AUTODISARM (1u << 31)
#define SA_ONSTACK 0x08000000UL
#endif

/* Scheduler slots carry their own TLS and signal mask. A thread group
   holds one reference to its address space until the last thread exits. */
static struct thread_state {
    word fs, gs, mask, clear_tid, cpu_ms;
#ifdef NATIVE_DESKTOP
    struct altstack alt;
    word robust64, before_wait;
    int wait_mask_active;
    uint32_t robust32;
    uint16_t cancels, cancel_uid;
    struct signal_queue signals;
#endif
    unsigned owner;
    int tid;
} threads[RUNTIME_SLOTS];
static unsigned running, active;
#define local (threads[running])
#define current (spaces[active].state)
#ifdef NATIVE_DESKTOP
/* Page-table slot numbers are independent of PID slots. If the parent
   exits during vfork, a child can outlive it and still own the old VM. */
#define VM_SLOT (current.vm)
static unsigned vm_refs[RUNTIME_SLOTS];

static unsigned free_vm(void)
{
    unsigned i = 0;
    while (i < RUNTIME_SLOTS && vm_refs[i]) ++i;
    return i;
}
#else
#define VM_SLOT active
#endif
#define maps (spaces[VM_SLOT].memory)
#ifdef NATIVE_DESKTOP
unsigned runtime_umask(void) { return current.umask; }
void runtime_child_tls(unsigned slot, word tls) { threads[slot].fs = tls; }
void runtime_share_umask(unsigned parent) { spaces[parent].state.umask = current.umask; }

/* The fixed low ELF/stack PTE array is the largest part of an address
   space. Reserve whole pages at the end of the supervisor-only low pool.
   Threads use the address space referenced by their leader. */
typedef volatile word low_ptes[PAGES];
#define LOW_PTES_START ((2016UL << 20) - RUNTIME_SLOTS * sizeof(low_ptes))
static low_ptes *const low_tables = (low_ptes *)LOW_PTES_START;
#define ptes (low_tables[VM_SLOT])
#else
#define ptes (spaces[active].user)
#endif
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

#ifndef NATIVE_DESKTOP
static word backing(unsigned slot)
{
    return (480UL << 20) + slot * (LAST - FIRST);
}

#endif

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

#ifndef NATIVE_DESKTOP
static void update(word i, word dirty)
{
    ptes[i] = private_entry(backing(active) + i * PAGE, current.pages[i], dirty);
}

#endif

#ifdef NATIVE_DESKTOP
/* The small images below 196 MiB retain their fixed ELF and stack ABI.
   Large allocations use sparse x86-64 tables above 4 GiB. Keep the low
   identity map supervisor-only outside explicitly mapped user windows. */
#define PHYSICAL 0x000ffffffffff000UL
_Static_assert(SPACE_LIMIT <= NATIVE_NET_MIB * (1UL << 20), "network and page tables overlap");
#define FORK_REFS ((NATIVE_SVGA_MIB + NATIVE_SVGA_SIZE_MIB) * (1UL << 20))
#define EXT_END   (20UL << 30)
/* One byte per physical page, including holes, in supervisor-only RAM.
   A zero means unique ownership. Saturated entries fall back to copying. */
/* A weak, two-way index for already resident Home library pages. It
   holds no ownership of its own. Collisions evict a hint, never a page.
   2.5 MiB of private metadata for up to 512 MiB of live mapped data. */
enum { IMAGE_HINTS = 1u << 17 };
struct image_page { word key; uint32_t offset, pfn; };
struct image_hints {
    struct image_page page[IMAGE_HINTS];
    uint32_t reverse[IMAGE_HINTS];
};
#define IMAGE_INDEX (FORK_REFS + EXT_END / PAGE)
static struct image_hints *const hints = (void *)IMAGE_INDEX;
#define FRAME_FIRST (IMAGE_INDEX + sizeof(struct image_hints))
static unsigned char *const fork_refs = (void *)FORK_REFS;
_Static_assert(FRAME_FIRST % PAGE == 0 && SHM_END <= FORK_REFS, "private frame metadata");
/* Keep the original one-GiB bank for both ABIs. Additional x86-64
   directories follow the private area without moving any existing mmap. */
#define SHM_TOP (TOP + (word)(SHM_SLOTS - SHM_BANK) * WINDOW)
enum { MAX_SHARED_SLOTS = MAX_SHARED / WINDOW };
_Static_assert(MAX_SHARED % WINDOW == 0 && MAX_SHARED_SLOTS <= (unsigned)SHM_BANK,
               "a shared object fits in a single i386 bank");
_Static_assert(SHM_USER + SHM_BANK * WINDOW == HIGH && TOP % (1UL << 30) == 0 &&
               SHM_SLOTS % SHM_BANK == 0 && SHM_SLOTS >= SHM_BANK &&
               sizeof(spaces[0].shared) == PAGE * (SHM_SLOTS / SHM_BANK),
               "one private directory per shared GiB");
#define FRAME_END   LOW_PTES_START
_Static_assert(SHM_END <= FRAME_FIRST && FRAME_FIRST < FRAME_END && FRAME_END % PAGE == 0,
               "private frames do not overlap shared objects");
#define FRAME_COUNT ((FRAME_END - FRAME_FIRST) / PAGE)
#define BLOCK (512UL * PAGE)
#define ANONYMOUS 32u
#define DENY_EXEC 64u
/* Bits 52..58 are software-available. Keep DENY_EXEC with each private
   page across demand faults, fork, descriptor reuse and mprotect. */
#define MODE(x) ((unsigned)(((x) >> 52) & 127))
#define META(mode) ((word)(mode) << 52)

/* boot.S stages the variable-length Multiboot E820 map at 510 MiB.
   Use only entire usable 2 MiB blocks above the PCI hole. The user high
   mapping window and the high-RAM kernel alias have independent PDPT
   entries, even for equal numeric virtual and physical addresses. */
#define EXT_ALIAS (64UL << 30)
_Static_assert(EXT_ALIAS >= SHM_TOP, "upper RAM alias must stay outside the user range");
#define EXT_FIRST (4UL << 30)
#define EXT_BLOCKS ((EXT_END - EXT_FIRST) / BLOCK)
_Static_assert((NATIVE_DISK_ALIAS_GIB * (1UL << 30)) >= EXT_ALIAS + EXT_END - EXT_FIRST &&
               NATIVE_DISK_ALIAS_GIB < 512 && NATIVE_DISK_END_MIB <= 3072,
               "Desktop cache must have a separate supervisor-only PDPT entry");
#define E820_BASE (510UL << 20)
static word *const upper_directory = (word *)(511UL << 20);
static word recycled, virgin = FRAME_FIRST, available = FRAME_COUNT;
static word total_frames = FRAME_COUNT;

static void extend_memory(void)
{
    struct __attribute__((packed)) region {
        unsigned size;
        word start, bytes;
        unsigned type;
    };
    unsigned length = *(const unsigned *)E820_BASE;
    if (!length || length > 65536) return;
    unsigned char *map = (unsigned char *)(E820_BASE + 128 * 1024);
    memset(map, 0, EXT_BLOCKS);
    for (word off = 0; off < length;) {
        const struct region *r = (const struct region *)(E820_BASE + 4 + off);
        if (length - off < sizeof *r || r->size < sizeof *r - 4 ||
            r->size > length - off - 4 || r->bytes > ~0UL - r->start) return;
        off += 4 + r->size;
        word a = r->start, b = a + r->bytes;
        if (!r->bytes || b <= EXT_FIRST || a >= EXT_END) continue;
        if (a < EXT_FIRST) a = EXT_FIRST;
        if (b > EXT_END) b = EXT_END;
        if (r->type == 1) {
            /* Round usable bounds inward. Reserved overlaps take precedence. */
            for (word i = (a - EXT_FIRST + BLOCK - 1) / BLOCK;
                 i < (b - EXT_FIRST) / BLOCK; ++i)
                if (!map[i]) map[i] = 1;
        } else {
            for (word i = (a - EXT_FIRST) / BLOCK;
                 i < (b - EXT_FIRST + BLOCK - 1) / BLOCK; ++i)
                map[i] = 2;
        }
    }

    word *l4 = (word *)(cr3() & PHYSICAL);
    word *l3 = (word *)(l4[0] & PHYSICAL);
    for (word j = 0; j < EXT_BLOCKS / 512; ++j)
        if (l3[(EXT_ALIAS >> 30) + j]) return;
    for (word i = 0; i < EXT_BLOCKS; ++i) {
        upper_directory[i] = 0;
        if (map[i] != 1) continue;
        upper_directory[i] = (EXT_FIRST + i * BLOCK) | nx | 0x83;
        available += BLOCK / PAGE;
    }
    for (word i = 0; i < EXT_BLOCKS; i += 512)
        l3[(EXT_ALIAS >> 30) + i / 512] = (word)&upper_directory[i] | 3;
    flush();
    total_frames = available;
}

static word frame_alias(word frame)
{
    return frame < EXT_FIRST ? frame : EXT_ALIAS + (frame - EXT_FIRST);
}

/* Kernel mode is nonpreemptible. Batch callers count their needs before
   replacing any PTE. A page is cleared or completely copied before use. */
static word take_frame(void)
{
    word frame = recycled;
    if (frame) recycled = *(word *)frame_alias(frame);
    else {
        if (virgin == FRAME_END) virgin = EXT_FIRST;
        /* The caller reserved against available, which counts only
           validated blocks. Skip firmware and PCI holes between them. */
        while (virgin >= EXT_FIRST && virgin < EXT_END &&
               !(upper_directory[(virgin - EXT_FIRST) / BLOCK] & 1))
            virgin += BLOCK;
        if (virgin >= EXT_END) {
            console_write("Physical page accounting error\n");
            machine_halt();
        }
        frame = virgin;
        virgin += PAGE;
    }
    --available;
    fork_refs[frame / PAGE] = 0;
    return frame;
}

/* Both directions must agree, including after a collision. On the
   last release or an in-place transition to writable, remove the
   reverse tag before the page can contain unrelated or dirty data. */
static void forget_image_frame(word frame)
{
    uint32_t pfn = frame / PAGE;
    uint32_t *p = &hints->reverse[pfn % IMAGE_HINTS];
    if (*p && hints->page[*p - 1].pfn == pfn) *p = 0;
}

static unsigned image_hint(word key, word offset)
{
    return (key * 0x9e3779b1UL + offset / PAGE) % IMAGE_HINTS;
}

static void remember_image_frame(word key, word offset, word frame)
{
    unsigned slot = image_hint(key, offset), pfn = frame / PAGE;
    hints->page[slot] = (struct image_page){key, offset / PAGE, pfn};
    hints->reverse[pfn % IMAGE_HINTS] = slot + 1;
}

static word reuse_image_frame(word key, word offset)
{
    unsigned slot = image_hint(key, offset);
    const struct image_page *old = &hints->page[slot];
    if (old->key != key || old->offset != offset / PAGE ||
        hints->reverse[old->pfn % IMAGE_HINTS] != slot + 1 ||
        fork_refs[old->pfn] == 255) return 0;
    /* Reserve the same private-copy budget as a read-only fork. */
    ++fork_refs[old->pfn];
    --available;
    return (word)old->pfn * PAGE;
}

static void give_frame(word frame)
{
    ++available;
    if (fork_refs[frame / PAGE]) {
        --fork_refs[frame / PAGE];
        return;
    }
    forget_image_frame(frame);
    *(word *)frame_alias(frame) = recycled;
    recycled = frame;
}

static void clear_bytes(word dst, word count);
static void copy_bytes(word dst, word src, word count);

/* A fork retains each read-only file page and reserves the price of
   one private frame up front. The reservation is released on unmap,
   exec or exit, or redeemed here before any write. Thus mprotect and
   MAP_FIXED keep their existing all-or-nothing allocation checks. */
static word exclusive_frame(word frame, int preserve)
{
    if (!frame) return 0;
    if (!fork_refs[frame / PAGE]) {
        forget_image_frame(frame);
        return frame;
    }
    give_frame(frame); /* another mapping still owns the original */
    word own = take_frame();
    if (preserve) copy_bytes(frame_alias(own), frame_alias(frame), PAGE);
    return own;
}

static word native_entry(word frame, unsigned mode)
{
    return META(mode) | (frame ? private_entry(frame, mode, 0) : 0);
}

/* RLIMIT_DATA belongs to the thread group, its charge to the VM.
   Follow Linux mm/mmap.c:may_expand_vm for private writable mappings.
   Static low ABI and stack ranges are outside the dynamic data arena.
   PROT_NONE reservations cost no data until a writable protection is
   installed. A process above a newly lowered limit can still release
   memory or replace an existing writable range without increasing it. */
static int data_room(word old, word next)
{
    if (!current.data_limited || next <= old) return 1;
    word start = maps.compat ? maps.heap32_start : HEAP;
    word heap = maps.heap > start ? (maps.heap - start + PAGE - 1) & ~(word)(PAGE - 1) : 0;
    return maps.private_data + (next - old) + heap <= current.data_soft;
}

static int heap_room(word start, word requested)
{
    return !current.data_limited || requested <= maps.heap ||
           maps.private_data + (requested - start) <= current.data_soft;
}

#include "farvm.inc"

static int extended32(word addr)
{
    return maps.compat && addr >= EXT32_START && addr < SHM_USER;
}

static int low64(word addr)
{
    return !maps.compat && nx && addr >= LOW64_START && addr < LOW64_END;
}

static int sparse(word addr)
{
    return (addr >= HIGH && addr < TOP) || extended32(addr) || low64(addr);
}

/* Caller has checked that addr belongs to a sparse arena. */
static word *directory_entry(word addr)
{
    word i = addr >= HIGH ? EXT32_COUNT + (addr - HIGH) / BLOCK :
             addr >= EXT32_START ? (addr - EXT32_START) / BLOCK :
             LOW64_INDEX + (addr - LOW64_START) / BLOCK;
    return &spaces[VM_SLOT].directory[i];
}

/* Only these eight entries in boot.S's second directory are replaced.
   The rest (including the low frame pool and its PTEs) stays untouched.
   Callers reload CR3 before returning to userspace. */
static void set_low64(word *video)
{
    for (unsigned i = 0; i < LOW64_COUNT; ++i)
        video[((LOW64_START >> 21) & 511) + i] = spaces[VM_SLOT].directory[LOW64_INDEX + i];
}

static void install_low64(void)
{
    word *l4 = (word *)(cr3() & PHYSICAL);
    word *l3 = (word *)(l4[0] & PHYSICAL);
    set_low64((word *)(l3[LOW64_START >> 30] & PHYSICAL));
}

static volatile word *leaf(word addr)
{
    if (addr >= FIRST && addr < LAST) return &ptes[(addr - FIRST) / PAGE];
    if (wide_address(addr)) {
        word unit;
        word *p = wide_find(addr, &unit);
        return unit == PAGE ? p : NULL;
    }
    if (!sparse(addr)) return NULL;
    word dir = *directory_entry(addr);
    if (!dir) return NULL;
    volatile word *table = (volatile word *)frame_alias(dir & PHYSICAL);
    return &table[(addr / PAGE) & 511];
}

#ifdef NATIVE_DIAGNOSTICS
/* Match only package objects. These Firefox DSOs map file offset zero at the load bias. */
static const char *const moz_paths[] = {
    "/usr/lib/firefox/firefox-bin", "/usr/lib/firefox/libmozglue.so",
    "/usr/lib/firefox/libxul.so"
};

void runtime_moz_image(word base, const unsigned char *file, word size)
{
    for (unsigned i = 0; i < 3; ++i) {
        word bytes;
        if (!pkg_stat(moz_paths[i], &bytes) || bytes != size ||
            pkg_lookup(moz_paths[i], NULL) != file) continue;
        maps.moz[i] = (struct moz_image){file, size, base};
        break;
    }
}

static const void *moz_part(const struct moz_image *m, word off, word n)
{
    return m->file && off <= m->size && n <= m->size - off ? m->file + off : NULL;
}

static const Elf64_Phdr *moz_segment(const struct moz_image *m, word addr, word n)
{
    const Elf64_Ehdr *h = moz_part(m, 0, sizeof *h);
    if (!h || addr < m->base || h->e_phnum > 128 ||
        h->e_phentsize != sizeof(Elf64_Phdr)) return NULL;
    const Elf64_Phdr *p = moz_part(m, h->e_phoff, h->e_phnum * sizeof *p);
    if (!p) return NULL;
    word rel = addr - m->base;
    for (unsigned i = 0; i < h->e_phnum; ++i, ++p)
        if (p->p_type == PT_LOAD && rel >= p->p_vaddr && p->p_memsz >= n &&
            rel - p->p_vaddr <= p->p_memsz - n) return p;
    return NULL;
}

/* Return only an already resident user word at the exported reason symbol.
   No faults, demand allocation or arbitrary guest strings in the log. */
static word moz_reason(const struct moz_image *m)
{
    const Elf64_Ehdr *h = moz_part(m, 0, sizeof *h);
    if (!h || h->e_shnum > 1024 || h->e_shentsize != sizeof(Elf64_Shdr)) return 0;
    const Elf64_Shdr *sections = moz_part(m, h->e_shoff, h->e_shnum * sizeof *sections);
    if (!sections) return 0;
    for (unsigned i = 0; i < h->e_shnum; ++i) {
        const Elf64_Shdr *s = &sections[i];
        if (s->sh_type != SHT_DYNSYM || s->sh_link >= h->e_shnum ||
            s->sh_entsize != sizeof(Elf64_Sym) || s->sh_size > (16UL << 20)) continue;
        const Elf64_Sym *syms = moz_part(m, s->sh_offset, s->sh_size);
        const Elf64_Shdr *str = &sections[s->sh_link];
        const char *names = moz_part(m, str->sh_offset, str->sh_size);
        static const char name[] = "gMozCrashReason";
        if (!syms || !names || str->sh_size < sizeof name) continue;
        for (word j = 0; j < s->sh_size / sizeof *syms; ++j) {
            const Elf64_Sym *sym = &syms[j];
            if (!sym->st_shndx || sym->st_name > str->sh_size - sizeof name ||
                memcmp(names + sym->st_name, name, sizeof name)) continue;
            word a = m->base + sym->st_value;
            if (a % sizeof(word) || !moz_segment(m, a, sizeof(word))) return 0;
            volatile word *pte = leaf(a);
            if (!pte || (*pte & 5) != 5 || !(MODE(*pte) & READ)) return 0;
            return *(const word *)(frame_alias(*pte & PHYSICAL) + a % PAGE);
        }
    }
    return 0;
}

void runtime_moz_fault(word rip, void (*hex)(word))
{
    if (!maps.moz[0].file) return;
    unsigned used = 0;
    for (unsigned i = 0; i < SHM_SLOTS; ++i) used += !!maps.shared[i].length;
    console_write(" shared_slots="); hex(used);
    console_write(" shared_limit="); hex(SHM_LIMIT);
    console_write(" full_slot_failures="); hex(maps.shared_full);
    console_write(" free_frames="); hex(available);
    word reason = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const struct moz_image *m = &maps.moz[i];
        const Elf64_Phdr *p = moz_segment(m, rip, 1);
        if (p && (p->p_flags & PF_X)) {
            console_write(" image="); console_write(moz_paths[i]);
            console_write("+"); hex(rip - m->base);
            console_write(" file_offset="); hex(p->p_offset + (rip - m->base - p->p_vaddr));
        }
        if (!reason) reason = moz_reason(m);
    }
    if (!reason) return;
    for (unsigned i = 0; i < 3; ++i) {
        const struct moz_image *m = &maps.moz[i];
        const Elf64_Phdr *p = moz_segment(m, reason, 4);
        if (!p || (p->p_flags & PF_W) || !(p->p_flags & PF_R)) continue;
        word off = reason - m->base - p->p_vaddr;
        const char *bytes = moz_part(m, p->p_offset, p->p_filesz);
        if (!bytes || off >= p->p_filesz || p->p_filesz - off < 4 ||
            memcmp(bytes + off, "MOZ_", 4)) continue;
        console_write(" reason=");
        for (word j = 0; j < 200 && j < p->p_filesz - off; ++j) {
            unsigned char c = bytes[off + j];
            if (c < 32 || c > 126) break;
            console_putc(c);
        }
        break;
    }
}
#endif

static int populate(volatile word *p)
{
    word old = *p;
    if (old & 1) return 1;
    if (!available) return 0;
    word frame = take_frame();
    clear_bytes(frame_alias(frame), PAGE);
    *p = native_entry(frame, MODE(old));
    ++maps.resident;
    return 1;
}

int runtime_fault(word addr, word error)
{
    if (!initialized || (error & 8)) return 0;
    if (error & 1) {
        /* Only a user write to a present copy-on-write page is recoverable.
           An execute or reserved-bit fault is never a write fault. */
        if ((error & 31) != 7) return 0;
        volatile word *p = leaf(addr);
        return p && wide_detach(p, addr);
    }
    unsigned mask = (error & 2) ? WRITE : (error & 16) ? EXEC : (READ | WRITE | EXEC);
    volatile word *p = wide_address(addr) ? wide_touch(addr, mask) : leaf(addr);
    if (!p || (*p & 1)) return 0;
    unsigned mode = MODE(*p);
    if (!(mode & ALLOCATED) || !(mode & 7) ||
        ((error & 2) && !(mode & WRITE)) || ((error & 16) && !(mode & EXEC))) return 0;
    if (!populate(p)) return 0;
    __asm__ volatile ("invlpg (%0)" :: "r"(addr) : "memory");
    return 1;
}

/* Pre-fault kernel copy buffers so an out-of-memory condition is returned
   to the caller instead of faulting halfway through a kernel memcpy. */
static int native_access(word addr, word size, unsigned mask)
{
    int wide = wide_address(addr);
    word limit = wide ? FAR_END : addr >= HIGH ? TOP : extended32(addr) ? SHM_USER :
                 low64(addr) ? LOW64_END : LAST;
    if (addr < FIRST || addr >= limit || size > limit - addr ||
        size > (available + maps.resident + maps.wide_aliases) * PAGE) return 0;
    for (word a = addr & ~(word)(PAGE - 1); a < addr + size; a += PAGE) {
        volatile word *p = wide ? wide_touch(a, mask) : leaf(a);
        if (!p || !(MODE(*p) & mask) || !populate(p)) return 0;
        /* Supervisor stores bypass CR0.WP, so detach before copying any
           bytes into a destination supplied to a system call. */
        if (mask == WRITE && (*p & WIDE_PRIVATE) && !wide_detach(p, a)) return 0;
    }
    return 1;
}

static void release_leaves(volatile word *table, word count)
{
    for (word i = 0; i < count; ++i) {
        word frame = table[i] & PHYSICAL;
        if (table[i] & NORMAL_ALIAS) wide_free(table[i], PAGE);
        else if (frame) give_frame(frame);
        table[i] = 0;
    }
}

static void release_private(void)
{
    for (unsigned i = 0; i < FAR_ROOTS; ++i) {
        wide_free(far_root[i], FAR_UNIT);
        far_root[i] = 0;
    }
    wide_install();
    release_leaves(ptes, PAGES);
    for (word i = 0; i < DIRECTORIES; ++i) {
        word table = spaces[VM_SLOT].directory[i] & PHYSICAL;
        if (!table) continue;
        release_leaves((volatile word *)frame_alias(table), 512);
        spaces[VM_SLOT].directory[i] = 0;
        give_frame(table);
    }
    maps.tables = maps.resident = maps.private_data = 0;
    maps.loading32 = 0;
    maps.hint = HIGH;
    install_low64();
    flush();
}

int runtime_has_nx(void)
{
    return nx != 0; /* EFER.NXE was enabled at boot and read by runtime_init. */
}

int runtime_exec_room(word bytes)
{
    /* A vfork child cannot reclaim any of its parent's frames. */
    if (vm_refs[VM_SLOT] > 1)
        return free_vm() < RUNTIME_SLOTS && bytes <= available * PAGE;
    return bytes <= (available + maps.resident + maps.tables) * PAGE;
}

static word copy_leaves(volatile word *target, const volatile word *source, word count,
                        int file_arena)
{
    word retained = 0;
    for (word i = 0; i < count; ++i) {
        word old = source[i], frame = old & PHYSICAL;
        if (old & NORMAL_ALIAS) {
            target[i] = wide_copy(old, PAGE);
            continue;
        }
        /* The fixed memfd PTE is pinned separately, never a private
           frame. Preserve its physical backing and access mask on fork. */
        if (frame && frame != maps.fixed.physical) {
            /* Only file snapshots in the normal amd64 mmap arena.
               Heap, stack, anonymous, device and writable pages keep
               their established fork semantics and independent RAM. */
            if (file_arena && (MODE(old) & (ALLOCATED | READ | WRITE | ANONYMOUS)) ==
                              (ALLOCATED | READ) && fork_refs[frame / PAGE] < 255) {
                ++fork_refs[frame / PAGE];
                --available;
                ++retained;
                target[i] = native_entry(frame, MODE(old));
                continue;
            }
            word copy = take_frame();
            copy_bytes(frame_alias(copy), frame_alias(frame), PAGE);
            target[i] = native_entry(copy, MODE(old));
        } else target[i] = old;
    }
    return retained;
}

static word copy_private(unsigned slot)
{
    struct space *child = &spaces[slot];
    const struct space *parent = &spaces[VM_SLOT];
    for (unsigned i = 0; i < FAR_ROOTS; ++i)
        child->wide[i] = wide_copy(parent->wide[i], FAR_UNIT);
    word retained = copy_leaves(low_tables[slot], ptes, PAGES, 0);
    for (word i = 0; i < DIRECTORIES; ++i) {
        word source = parent->directory[i] & PHYSICAL;
        if (!source) {
            child->directory[i] = 0;
            continue;
        }
        word table = take_frame();
        retained += copy_leaves((volatile word *)frame_alias(table),
                                (const volatile word *)frame_alias(source), 512,
                                i >= EXT32_COUNT && i < LOW64_INDEX);
        child->directory[i] = table | 7;
    }
    return retained;
}

/* Re-expanding brk exposes zeroes even when part of an old page remains.
   Empty demand pages have no data to clear. */
static void heap_clear(word addr, word length)
{
    while (length) {
        word off = addr % PAGE, n = PAGE - off;
        if (n > length) n = length;
        word frame = *leaf(addr) & PHYSICAL;
        if (frame) clear_bytes(frame_alias(frame) + off, n);
        addr += n;
        length -= n;
    }
}
#endif

/* No user instruction or interrupt-driven switch occurs while the directory
   is being replaced. The kernel, GRUB modules and physical aliases stay put. */
static void install_space(void)
{
    const word mask = 0x000ffffffffff000UL;
    word *l4 = (word *)(cr3() & mask);
    word *l3 = (word *)(l4[0] & mask);
    word *l2 = (word *)(l3[0] & mask);
    word *video = (word *)(l3[FB_USER >> 30] & mask);
    struct space *s = &spaces[VM_SLOT];
#ifdef NATIVE_DESKTOP
    wide_install();
    l3[EXT32_START >> 30] = (word)s->directory | 7;
    set_low64(video);
    for (word i = EXT32_COUNT; i < LOW64_INDEX; i += 512)
        l3[(HIGH >> 30) + (i - EXT32_COUNT) / 512] = (word)&s->directory[i] | 7;
#endif
    for (word i = 0; i < PAGES; i += 512)
        l2[(FIRST >> 21) + i / 512] = (word)&ptes[i] | 7;
    for (word i = 0; i < FB_WINDOW / PAGE; i += 512)
        video[((FB_USER >> 21) & 511) + i / 512] = i * PAGE < maps.fb_length ?
            ((word)&s->pixels[i] | 7) : 0;
#ifdef NATIVE_DESKTOP
    /* PDPT slot 3 is above i386 private mappings and below HIGH.
       The RAM backing the objects is never directly user accessible. */
    l3[SHM_USER >> 30] = (word)s->shared | 7;
    for (unsigned i = SHM_BANK; i < SHM_SLOTS; i += SHM_BANK)
        l3[(TOP >> 30) + i / SHM_BANK - 1] = (word)&s->shared[i * SHM_TABLES] | 7;
#else
    for (unsigned i = 0; i < SHM_SLOTS; ++i) {
        word index = (SHM_USER + i * WINDOW) >> 21;
        for (unsigned j = 0; j < WINDOW / PAGE / 512; ++j)
            l2[index + j] = maps.shared[i].length ?
                ((word)&s->shared[i][j * 512] | 7) : 0;
    }
#endif
    flush();
}

static void install_fb_pages(void)
{
    word pages = (maps.fb_length + PAGE - 1) / PAGE;
    word flags = 0x1d | nx; /* present, user, uncached, never executable */
    if (maps.fb_prot & WRITE) flags |= 2;
    word base = display_physical();
    for (unsigned i = 0; i < FB_WINDOW / PAGE; ++i)
        spaces[VM_SLOT].pixels[i] = i < pages ? ((base + i * PAGE) | flags) : 0;
    install_space();
}

#include "fb_dirty.inc"

void runtime_unmap_fb(void)
{
    if (!maps.fb_length) return;
    if (display_vmware()) collect_fb_damage(VM_SLOT, 1);
    maps.fb_length = maps.fb_prot = 0;
    install_space();
    display_release();
}

#ifdef NATIVE_DESKTOP
/* Only allocate a 4-KiB leaf table for each populated 2-MiB chunk.
   A failed resize must leave both the old PTEs and the length intact.
   A private fork copies the tables and shares only the underlying data. */
static unsigned shm_leaf_count(word bytes)
{
    return (bytes + BLOCK - 1) / BLOCK;
}

/* A multi-slot view retains one descriptor and one reference. Its
 * continuation slots have page tables but no independent metadata.
 * Slots 63 and 64 are NOT adjacent in the user's address space. */
static unsigned shm_slots_for(word bytes)
{
    return (bytes + WINDOW - 1) / WINDOW;
}

static int shm_room(unsigned i, unsigned slots)
{
    unsigned end = i < SHM_BANK ? SHM_BANK : SHM_LIMIT;
    return i < SHM_LIMIT && slots <= end - i;
}

static int can_grow_shared(unsigned i, word old, word length)
{
    unsigned slots = shm_slots_for(length);
    if (!shm_room(i, slots)) return 0;
    for (unsigned j = shm_slots_for(old); j < slots; ++j)
        if (maps.shared[i+j].length) return 0;
    return 1;
}

static unsigned free_shared_slots(word bytes)
{
    unsigned need = shm_slots_for(bytes), run = 0;
    for (unsigned i = 0; i < SHM_LIMIT;) {
        if (i == SHM_BANK) run = 0;
        if (maps.shared[i].length) {
            i += shm_slots_for(maps.shared[i].length);
            run = 0;
            continue;
        }
        ++i;
        if (++run == need) return i - run;
    }
    return SHM_LIMIT;
}

static int resize_shm_tables(unsigned i, word old, word length)
{
    if (length > MAX_SHARED || old > MAX_SHARED ||
        !shm_room(i, shm_slots_for(old > length ? old : length))) return -ENOMEM;
    word *dir = &spaces[VM_SLOT].shared[i * SHM_TABLES];
    unsigned need = shm_leaf_count(length), have = shm_leaf_count(old);
    if (need > have && need - have > available) return -ENOMEM;
    while (have > need) {
        word frame = dir[--have] & PHYSICAL;
        dir[have] = 0;
        give_frame(frame);
        --maps.tables;
    }
    while (have < need) {
        word frame = take_frame();
        clear_bytes(frame_alias(frame), PAGE);
        dir[have++] = frame | 7;
        ++maps.tables;
    }
    return 0;
}
#endif

static void sync_shm(void)
{
#ifdef NATIVE_DESKTOP
    /* The current VM's directories are already installed. */
    flush();
#else
    install_space();
#endif
}

static void unmap_shm(unsigned i, int flushed)
{
#ifndef NATIVE_DESKTOP
    (void)flushed;
#endif
    struct mapping *m = &maps.shared[i];
    if (!m->length) return;
    int id = m->id;
#ifdef NATIVE_DESKTOP
    if (!m->readonly) vfs_home_writer_put(id, flushed);
    resize_shm_tables(i, m->length, 0);
#endif
    *m = (struct mapping){0};
    vfs_shm_put(id);
}

#ifdef NATIVE_DESKTOP
int runtime_private_vm(void) { return vm_refs[VM_SLOT] == 1; }

/* Linux v6.12 kernel/sys.c and kernel/ptrace.c. Dumpability belongs
   to the address space, hence shared during vfork and between threads.
   Ordinary fork copies vm_state and exec resets it after detachment. */
int runtime_dumpable(unsigned leader)
{
    if (leader >= RUNTIME_SLOTS || !spaces[leader].state.pid) return 0;
    return spaces[spaces[leader].state.vm].memory.dumpable;
}

void runtime_set_dumpable(int enabled) { maps.dumpable = !!enabled; }

static volatile word *fixed_pte(unsigned vm)
{
    word i = LOW64_INDEX + (FIXED_DATA - LOW64_START) / BLOCK;
    word frame = spaces[vm].directory[i] & PHYSICAL;
    if (!frame) return NULL;
    return (volatile word *)frame_alias(frame) + ((FIXED_DATA / PAGE) & 511);
}

/* Only a pre-existing, private anonymous reservation can be replaced.
   Wine maps a single read-only page from the wineserver memfd. Never
   accept device mappings, arbitrary offsets, write or execute upgrades. */
static long map_fixed_data(word length, word prot, word flags, int fd, word offset)
{
    if (!low64(FIXED_DATA) || length != PAGE || offset ||
        flags != (MAP_SHARED | MAP_FIXED)) return -EINVAL;
    if (prot != READ) return -13;
    word physical, bytes;
    int id = vfs_shm_get(fd, &physical, &bytes);
    if (id < 0) return -EBADF;
    if (bytes < PAGE || bytes > MAX_SHARED || physical % PAGE ||
        physical < SHM_BASE || physical > SHM_END - bytes) return -EINVAL;
    volatile word *p = fixed_pte(VM_SLOT);
    if (!p || maps.fixed.physical || !(MODE(*p) & ANONYMOUS)) return -EINVAL;

    word old = *p & PHYSICAL;
    vfs_shm_ref(id);
    maps.fixed.id = id;
    maps.fixed.physical = physical;
    if (MODE(*p) & WRITE) maps.private_data -= PAGE;
    *p = native_entry(physical, ALLOCATED | READ | DENY_EXEC | SHARED_RO);
    flush();
    if (old) {
        give_frame(old);
        --maps.resident;
    }
    return FIXED_DATA;
}

/* Called before releasing the corresponding private leaf table. The
   backing belongs to the SHM allocator, never to the private frame pool. */
static void unmap_fixed_data(void)
{
    if (!maps.fixed.physical) return;
    *fixed_pte(VM_SLOT) = 0;
    vfs_shm_put(maps.fixed.id);
    maps.fixed.physical = 0;
}
#endif

#ifdef NATIVE_DESKTOP
/* The ordinary alias walk covers exactly native_range on amd64 except
   LOW64, whose KUSER_SHARED_DATA pin is managed separately. With from=0
   only the active VM is visited for revocation. Relocation also visits
   inactive VMs before the shared allocator moves a backing extent. */
static unsigned normal_aliases(unsigned vm, word from, word bytes, word to)
{
    volatile word *low = low_tables[vm] + (MAP_START - FIRST) / PAGE;
    unsigned n = (MAP_END - MAP_START) / PAGE, count = 0;
    if (from) count = wide_relocate(low, n, PAGE, from, bytes, to);
    else wide_drop_aliases(low, n, PAGE);
    for (unsigned i = EXT32_COUNT; i < LOW64_INDEX; ++i) {
        if (!from && !maps.wide_aliases) break;
        word dir = spaces[vm].directory[i] & PHYSICAL;
        if (!dir) continue;
        volatile word *table = (volatile word *)frame_alias(dir);
        if (from) count += wide_relocate(table, 512, PAGE, from, bytes, to);
        else wide_drop_aliases(table, 512, PAGE);
    }
    return count;
}
#endif

void runtime_unmap_shared(void)
{
    runtime_unmap_fb();
    /* No task switch or user access until every alias has been dropped. */
    int changed = 0;
#ifdef NATIVE_DESKTOP
    if (maps.wide_aliases) {
        wide_drop_aliases(far_root, FAR_ROOTS, FAR_UNIT);
        if (maps.wide_aliases) normal_aliases(VM_SLOT, 0, 0, 0);
        changed = 1;
    }
    if (maps.fixed.physical) {
        unmap_fixed_data();
        changed = 1;
    }
#endif
    for (unsigned i = 0; i < SHM_SLOTS; ++i) {
        if (!maps.shared[i].length) continue;
        unmap_shm(i, 0);
        changed = 1;
    }
    if (changed) sync_shm();
}

static long map_fb(word length, word prot, word flags, int fd, word offset)
{
    int access = vfs_framebuffer(fd);
    if (!access) return -ENOSYS;
    if (flags != 1 || offset || !length || length > display_bytes()) return -EINVAL;
    if (!(access & 1) || !prot || (prot & ~(word)(READ | WRITE)) ||
        ((prot & WRITE) && !(access & 2))) return -13; /* EACCES */
    if (maps.fb_length) return -16; /* EBUSY */
    if (display_acquire() < 0) return -EIO;
    maps.fb_length = length;
    maps.fb_prot = prot;
    install_fb_pages();
    return FB_USER;
}

static void fill_shm_pages(struct space *s, unsigned i)
{
    const struct mapping *m = &s->memory.shared[i];
    word flags = 1 | nx;
    if (m->prot) flags |= 4;
    if (m->prot & WRITE) flags |= 2;
#ifdef NATIVE_DESKTOP
    for (unsigned t = 0; t < shm_leaf_count(m->length); ++t) {
        word frame = s->shared[i * SHM_TABLES + t] & PHYSICAL;
        word *table = (word *)frame_alias(frame);
        for (unsigned j = 0; j < 512; ++j) {
            word off = t * BLOCK + j * PAGE;
            table[j] = off < m->length ? ((m->physical + off) | flags) : 0;
        }
    }
#else
    word *table = s->shared[i];
    for (unsigned j = 0; j < WINDOW / PAGE; ++j)
        table[j] = j * PAGE < m->length ? ((m->physical + j * PAGE) | flags) : 0;
#endif
}

static void install_shm_pages(unsigned i)
{
    fill_shm_pages(&spaces[VM_SLOT], i);
    sync_shm();
}

#ifdef NATIVE_DESKTOP
/* A mapped memfd may outgrow its original contiguous allocation. Each
   distinct VM owns its PTE tables. A vfork shares one VM and one set of
   mapping references. Verify that every pin is accounted for before
   copying, including aliases made through another fd or inherited by fork.
   Mapping lengths do not change, so the second pass cannot allocate or fail.
   The VFS serializes the operation on the kernel's single CPU. */
int runtime_move_shared(int id, unsigned aliases, word from, word to, word bytes)
{
    if (!bytes || bytes > MAX_SHARED || (from | to) % PAGE ||
        from < SHM_BASE || to < SHM_BASE || from > SHM_END - bytes ||
        to > SHM_END - bytes) return -EINVAL;
    unsigned found = 0;
    for (unsigned vm = 0; vm < RUNTIME_SLOTS; ++vm) {
        if (!vm_refs[vm]) continue;
        const struct vm_state *v = &spaces[vm].memory;
        if (v->wide_aliases) {
            found += wide_relocate(spaces[vm].wide, FAR_ROOTS, FAR_UNIT, from, bytes, 0);
            found += normal_aliases(vm, from, bytes, 0);
        }
        if (v->fixed.physical && v->fixed.id == id) {
            volatile word *p = fixed_pte(vm);
            if (v->fixed.physical != from || bytes < PAGE ||
                !p || (*p & PHYSICAL) != from) return -EIO;
            ++found;
        }
        for (unsigned i = 0; i < SHM_SLOTS; ++i) {
            const struct mapping *m = &spaces[vm].memory.shared[i];
            if (!m->length || m->id != id) continue;
            if (m->physical < from || m->length > shm_span(bytes) ||
                m->physical - from > shm_span(bytes) - m->length) return -EIO;
            ++found;
        }
    }
    if (found != aliases) return -16; /* EBUSY: a non-mapping pin */
    memmove((void *)to, (void *)from, bytes);
    for (unsigned vm = 0; vm < RUNTIME_SLOTS; ++vm) {
        if (!vm_refs[vm]) continue;
        struct vm_state *v = &spaces[vm].memory;
        if (v->wide_aliases) {
            wide_relocate(spaces[vm].wide, FAR_ROOTS, FAR_UNIT, from, bytes, to);
            normal_aliases(vm, from, bytes, to);
        }
        if (v->fixed.physical && v->fixed.id == id) {
            volatile word *p = fixed_pte(vm);
            v->fixed.physical = to;
            *p = (*p & ~PHYSICAL) | to;
        }
        for (unsigned i = 0; i < SHM_SLOTS; ++i) {
            struct mapping *m = &spaces[vm].memory.shared[i];
            if (!m->length || m->id != id) continue;
            m->physical = to + (m->physical - from);
            fill_shm_pages(&spaces[vm], i);
        }
    }
    flush();
    return 0;
}
#endif

/* Both banks and the gap are window-aligned. Reject the gap explicitly
   so a private mapping cannot alias a shared slot in the kernel. */
static word shm_slot(word addr)
{
    if (addr < SHM_USER) return SHM_SLOTS;
#ifdef NATIVE_DESKTOP
    if (addr >= HIGH) {
        if (maps.compat || addr < TOP || addr >= SHM_TOP) return SHM_SLOTS;
        return SHM_BANK + (addr - TOP) / WINDOW;
    }
#endif
    return (addr - SHM_USER) / WINDOW;
}

static word shm_user_base(unsigned i)
{
#ifdef NATIVE_DESKTOP
    if (i >= SHM_BANK) return TOP + (word)(i - SHM_BANK) * WINDOW;
#endif
    return SHM_USER + (word)i * WINDOW;
}

/* Resolve a byte lookup in any continuation slot to its original view.
 * Operations requiring a mapping base continue to use shm_slot(). */
static word shm_covering_slot(word addr)
{
    word i = shm_slot(addr);
#ifdef NATIVE_DESKTOP
    if (i < SHM_LIMIT && !maps.shared[i].length) {
        word first = i < SHM_BANK ? 0 : SHM_BANK;
        for (word back = 1; back < MAX_SHARED_SLOTS && back <= i - first; ++back) {
            word length = maps.shared[i - back].length;
            if (length > back * WINDOW) return i - back;
            if (length) break;
        }
    }
#endif
    return i;
}

/* One retained object reference per mmap, independent of the originating
   descriptor. The backing may move while the virtual addresses stay put. */
static long map_shared(word length, word prot, word flags, int fd, word offset)
{
    word physical, bytes;
    int id, anonymous = 0, file_view = 0;
#ifdef NATIVE_DESKTOP
    if (flags & MAP_ANONYMOUS) {
        if ((flags & ~(word)(MAP_NORESERVE | MAP_POPULATE)) != (MAP_SHARED | MAP_ANONYMOUS)
            || !length || offset) return -EINVAL;
        if (length > MAX_SHARED) return -ENOMEM;
        if (prot & ~(word)(READ | WRITE)) return -13;
        bytes = (length + PAGE - 1) & ~(word)(PAGE - 1);
        id = vfs_shm_anonymous(bytes, &physical);
        if (id < 0) return id == -ENOSPC ? -ENOMEM : id;
        anonymous = 1;
    } else if (vfs_is_home(fd)) {
        if ((flags & ~(word)(MAP_NORESERVE | MAP_POPULATE)) != MAP_SHARED ||
            !length || offset % PAGE || length > MAX_SHARED || offset > MAX_SHARED - length)
            return -EINVAL;
        if (prot & ~(word)(READ | WRITE)) return -13;
        id = vfs_shm_home(fd, offset + length, &physical, &bytes);
        if (id < 0) return id == -ENOSPC ? -ENOMEM : id;
        file_view = 1;
    } else
#endif
    {
        id = vfs_shm_get(fd, &physical, &bytes);
        if (id < 0) return map_fb(length, prot, flags, fd, offset);
        if ((flags & ~(word)(MAP_NORESERVE | MAP_POPULATE)) != MAP_SHARED ||
            !length || offset % PAGE || length > MAX_SHARED ||
            offset >= bytes || length > shm_span(bytes) - offset) return -EINVAL;
    }
    if (prot & ~(word)(READ | WRITE)) return -13; /* EACCES */
    /* Preserve the original fd's access limit across close, reuse and fork.
       A writable descriptor for the same object cannot grant this map access. */
    int readonly = file_view ? !(prot & WRITE) : (!anonymous && vfs_shm_readonly(fd));
    if ((prot & WRITE) && readonly) return -13; /* EACCES */
    /* Snapshot the write ceiling when the mapping is created. A later
       F_SEAL_FUTURE_WRITE must not revoke pre-existing writable aliases. */
    if (!anonymous && !file_view && !vfs_shm_new_writer(id)) {
        if (prot & WRITE) return -EPERM;
        readonly = 1;
    }
    if (physical < SHM_BASE || physical >= SHM_END || physical % PAGE ||
        bytes > MAX_SHARED || bytes > SHM_END - physical) return -EIO;
#ifdef NATIVE_DESKTOP
    word i = free_shared_slots(length);
#else
    word i = 0;
    while (i < SHM_LIMIT && maps.shared[i].length) ++i;
#endif
    if (i == SHM_LIMIT) {
#if defined(NATIVE_DESKTOP) && defined(NATIVE_DIAGNOSTICS)
        /* Syscall recording can fill before a later cross-site transition.
           Distinguish an exhausted per-process window from absent RAM. */
        ++maps.shared_full;
#endif
        return -ENOMEM;
    }
#ifdef NATIVE_DESKTOP
    if (resize_shm_tables(i, 0, length)) return -ENOMEM;
    if (file_view && !readonly) {
        int rc = vfs_home_writer(id, fd);
        if (rc < 0) {
            resize_shm_tables(i, length, 0);
            return rc;
        }
    }
#endif
    vfs_shm_ref(id);
    maps.shared[i] = (struct mapping){physical + offset, length, prot, id, readonly};
    install_shm_pages(i);
#if defined(NATIVE_DIAGNOSTICS) && defined(NATIVE_DESKTOP)
    if (bytes > WINDOW) {
        extern void process_vm_large(unsigned, unsigned);
        /* Stable per-object ordinal, never addresses, paths or contents. */
        unsigned ordinal = vfs_shm_key(id, physical) >> VFS_SHM_OFFSET_BITS;
        process_vm_large(ordinal, shm_leaf_count(length) | ((prot & WRITE) ? 128 : 0));
    }
#endif
    return shm_user_base(i);
}

static int full_shm_length(const struct mapping *m, word length)
{
    return length && length <= MAX_SHARED && shm_span(m->length) == shm_span(length);
}

/* An object may grow through a separate descriptor. When extending
 * into occupied slots or across the address gap, require MREMAP_MAYMOVE. */
static long remap_shm(word addr, word old_length, word length, word flags)
{
    word i = shm_slot(addr);
    if (i >= SHM_SLOTS) return -ENOSYS; /* private and framebuffer mappings */
    if (addr % WINDOW || (flags & ~1UL) || !length || !old_length)
        return -EINVAL;
    struct mapping *m = &maps.shared[i];
    if (!full_shm_length(m, old_length)) return -EFAULT;
    if (length > MAX_SHARED) return -ENOMEM;
    /* No SIGBUS handling past EOF. Check the original file offset as well
       as the requested size before changing either the metadata or PTEs. */
#ifdef NATIVE_DESKTOP
    if (length > m->length) {
        int rc = vfs_home_remap(m->id, m->physical, length, !m->readonly);
        if (rc < 0) return rc;
        /* The shared object may have relocated; re-read m->physical. */
    }
#endif
    if (!vfs_shm_range(m->id, m->physical, length)) return -EFAULT;
    if ((m->prot & WRITE) && (m->readonly || !vfs_shm_writable(m->id))) return -EPERM;
#ifdef NATIVE_DESKTOP
    if (length > m->length && !can_grow_shared(i, m->length, length)) {
        if (!(flags & 1)) return -ENOMEM;
        unsigned dst = free_shared_slots(length);
        if (dst == SHM_LIMIT || resize_shm_tables(dst, 0, length)) return -ENOMEM;
        /* No content copy: this is one mapping, with one backing pin. */
        maps.shared[dst] = *m;
        resize_shm_tables(i, m->length, 0);
        *m = (struct mapping){0};
        i = dst;
        m = &maps.shared[i];
        addr = shm_user_base(i);
    } else if (resize_shm_tables(i, m->length, length)) return -ENOMEM;
#endif
    m->length = length;
    install_shm_pages(i);
    return addr;
}

static long change_shm(word addr, word length, word prot, int unmap)
{
    word i = shm_slot(addr);
    if (i >= SHM_SLOTS || addr % WINDOW) return -EINVAL;
    struct mapping *m = &maps.shared[i];
    if (!full_shm_length(m, length)) return -EINVAL;
    if (unmap) {
#ifdef NATIVE_DESKTOP
        if (!m->readonly) {
            int rc = vfs_home_flush(m->id);
            if (rc) return rc;
        }
#endif
        unmap_shm(i, 1);
        sync_shm();
    } else {
        if (prot & ~(word)(READ | WRITE)) return -13;
        if ((prot & WRITE) && m->readonly) return -13; /* EACCES */
        if ((prot & WRITE) && !vfs_shm_writable(m->id)) return -EPERM;
        m->prot = prot;
        install_shm_pages(i);
    }
    return 0;
}

static const struct mapping *shared_range(word addr, word size)
{
    word i = shm_covering_slot(addr);
    if (i >= SHM_SLOTS) return NULL;
    const struct mapping *m = &maps.shared[i];
    word off = addr - shm_user_base(i);
    word span = shm_span(m->length);
    return off < span && size <= span - off ? m : NULL;
}

static int user_access(word addr, word size, unsigned mask)
{
#ifdef NATIVE_DESKTOP
    if (addr < LAST || sparse(addr) || wide_address(addr))
        return native_access(addr, size, mask);
#endif
    if (addr >= FB_USER && addr - FB_USER < FB_WINDOW) {
        word offset = addr - FB_USER;
        return offset < maps.fb_length && size <= maps.fb_length - offset &&
               (maps.fb_prot & mask);
    }
    if (addr >= SHM_USER) {
        const struct mapping *m = shared_range(addr, size);
        return m && (m->prot & mask);
    }
#ifdef NATIVE_DESKTOP
    return 0;
#else
    if (addr < FIRST || addr >= LAST || size > LAST - addr) return 0;
    if (!size) return 1;
    for (word i = (addr - FIRST) / PAGE; i * PAGE < addr - FIRST + size; ++i)
        if (!(current.pages[i] & mask)) return 0;
    return 1;
#endif
}

int user_ok(word addr, word size)
{
    return user_access(addr, size, READ | WRITE | EXEC);
}

int user_str(word addr, word max)
{
    while (max) {
        if (!user_ok(addr, 1)) return 0;
        /* Private Linux mappings above 4 GiB have page granularity too.
           Only shared objects and the framebuffer can end mid-page. */
        word n = PAGE - addr % PAGE;
#ifdef NATIVE_DESKTOP
        if (addr >= LAST && !sparse(addr)) n = 1;
#else
        if (addr >= LAST) n = 1;
#endif
        if (n > max) n = max;
        for (word j = 0; j < n; ++j)
            if (!((const char *)addr)[j]) return 1;
        addr += n;
        max -= n;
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

#ifdef NATIVE_DESKTOP
static word private_pages(void) { return maps.resident; }
#else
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
#endif

static void record_peak(word pages)
{
    if (pages > current.self.peak_pages) current.self.peak_pages = pages;
}

static void merge_usage(struct usage *total, const struct usage *child)
{
    if (child->peak_pages > total->peak_pages) total->peak_pages = child->peak_pages;
    total->switches += child->switches;
    total->cpu_ms += child->cpu_ms;
}

static long put_usage(word addr, const struct usage *usage)
{
    /* A combined CPU clock cannot split user and system time accurately.
       Keep the two separate rusage fields zero until both are measured. */
    word record[18] = {0};
    record[4] = usage->peak_pages * (PAGE / 1024); /* ru_maxrss in KiB */
    record[16] = usage->switches;                 /* ru_nvcsw */
    return put(addr, record, sizeof record);
}

static void copy_bytes(word dst, word src, word count)
{
    memcpy((void *)dst, (const void *)src, count);
}

static void clear_bytes(word dst, word count)
{
    memset((void *)dst, 0, count);
}

#ifdef NATIVE_DESKTOP
static int native_range(word addr, word bytes)
{
    if (maps.compat) {
        if (!maps.heap32_start) return 0;
        if (extended32(addr)) return bytes <= SHM_USER - addr;
        if (addr >= ELF32_MAP_LOW && addr < ELF32_LD_LOW)
            return bytes <= ELF32_LD_LOW - addr;
        /* The diagnostic interpreter may map an ET_EXEC at its fixed
           link address. Its own image and brk are outside this interval. */
        return maps.direct_loader && addr >= ELF32_APP_LOW &&
               addr < ELF32_APP_END && bytes <= ELF32_APP_END - addr;
    }
    return (addr >= MAP_START && addr < MAP_END && bytes <= MAP_END - addr) ||
           (low64(addr) && bytes <= LOW64_END - addr) ||
           (addr >= HIGH && addr < TOP && bytes <= TOP - addr);
}

/* No fixed VMA count: scan software allocation bits, skipping absent 2 MiB
   tables in a single step. Most new mappings start at the last free hint. */
static word free_run(word base, word end, word bytes)
{
    word start = base;
    for (word addr = base; addr < end;) {
        volatile word *p = leaf(addr);
        if (!p) {
            addr = (addr & ~(BLOCK - 1)) + BLOCK;
            if (addr > end) addr = end;
        } else {
            addr += PAGE;
            if (*p) start = addr;
        }
        if (addr - start >= bytes) return start;
    }
    return 0;
}

static long placement(word hint, word count, word flags)
{
    word bytes = count * PAGE;
    if (maps.compat && (!maps.heap32_start ||
        (bytes > ELF32_LD_LOW - ELF32_MAP_LOW && bytes > SHM_USER - EXT32_START)))
        return -ENOMEM;
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        if (hint % PAGE) return -EINVAL;
        if (!native_range(hint, bytes)) return -ENOMEM;
        if ((flags & MAP_FIXED_NOREPLACE) && !free_run(hint, hint + bytes, bytes))
            return -EEXIST;
        return hint;
    }
    hint -= hint % PAGE;
    if (native_range(hint, bytes) && (!(flags & MAP_32BIT) || hint < HIGH) &&
        free_run(hint, hint + bytes, bytes)) return hint;
    word addr;
    if (maps.compat) {
        addr = bytes <= ELF32_LD_LOW - ELF32_MAP_LOW ?
               free_run(ELF32_MAP_LOW, ELF32_LD_LOW, bytes) : 0;
        if (!addr) addr = free_run(EXT32_START, SHM_USER, bytes);
    } else if (flags & MAP_32BIT) addr = free_run(MAP_START, MAP_END, bytes);
    else {
        addr = free_run(maps.hint, TOP, bytes);
        if (!addr && maps.hint != HIGH) addr = free_run(HIGH, TOP, bytes);
    }
    return addr ? (long)addr : -ENOMEM;
}

/* Used only for MAP_FIXED replacement or i386 loader accounting. */
static word writable_bytes(word addr, word span)
{
    word size = 0;
    for (word a = addr; a < addr + span;) {
        volatile word *p = leaf(a);
        if (!p) {
            a = (a & ~(BLOCK - 1)) + BLOCK;
            continue;
        }
        if (!(*p & NORMAL_SHARED) && (MODE(*p) & WRITE)) size += PAGE;
        a += PAGE;
    }
    return size;
}

static word table_cost(word addr, word span)
{
    word needed = 0;
    if (sparse(addr))
        for (word a = addr & ~(BLOCK - 1); a < addr + span; a += BLOCK)
            if (!leaf(a)) ++needed;
    return needed;
}

static void install_tables(word addr, word span)
{
    if (!sparse(addr)) return;
    for (word a = addr & ~(BLOCK - 1); a < addr + span; a += BLOCK) {
        word *dir = directory_entry(a);
        if (*dir) continue;
        word page = take_frame();
        clear_bytes(frame_alias(page), PAGE);
        *dir = page | 7;
        ++maps.tables;
    }
    if (low64(addr)) install_low64();
}

/* Fixed mappings of an amd64 memfd can also land in either ordinary mmap
   arena. The page tables are prepared first, so failure preserves the old
   mapping. Shared pages are never counted as private writable data. */
static long normal_memfd(word addr, word span, unsigned mode, int id, word from,
                         int private, word old_data, word new_data)
{
    if (from % PAGE || from < SHM_BASE || span > SHM_END - SHM_BASE ||
        from > SHM_END - span || !native_range(addr, span) || low64(addr) || maps.compat)
        return -EINVAL;
    if (table_cost(addr, span) > available) return -ENOMEM;
    install_tables(addr, span);
    for (word i = 0; i < span; i += PAGE) {
        volatile word *p = leaf(addr + i);
        vfs_shm_ref(id);
        wide_free(*p, PAGE);
        *p = wide_entry((from + i) | (private ? WIDE_PRIVATE : NORMAL_SHARED), mode);
    }
    maps.wide_aliases += span / PAGE;
    maps.private_data = maps.private_data - old_data + new_data;
    flush();
    return addr;
}

/* MAP_SHARED | MAP_FIXED inside an amd64 address reservation. Keep the
   fd's write ceiling (including seals), file offset and non-exec rule
   on all aliases. Screen devices and writable Home have distinct APIs. */
static long fixed_shared(word addr, word length, word prot, word flags, int fd, word offset)
{
    if (!length || offset % PAGE || addr % PAGE || length > MAX_SHARED ||
        (flags & ~(word)(MAP_FIXED | MAP_FIXED_NOREPLACE | MAP_NORESERVE | MAP_POPULATE))
        != MAP_SHARED) return -EINVAL;
    if (!nx || (prot & ~(word)(READ | WRITE))) return -13;
    word span = (length + PAGE - 1) & ~(word)(PAGE - 1);
    if (maps.compat || low64(addr)) return -EINVAL;
    int far = wide_address(addr);
    long choice = far ? wide_place(addr, length, flags) : placement(addr, span / PAGE, flags);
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
    if (!far) return normal_memfd(addr, span, mode | prot, id, physical + offset, 0,
                                  writable_bytes(addr, span), 0);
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

static void trim_tables(word addr, word span)
{
    if (!sparse(addr)) return;
    if (addr >= HIGH && addr < maps.hint) maps.hint = addr;
    for (word a = addr & ~(BLOCK - 1); a < addr + span; a += BLOCK) {
        word *dir = directory_entry(a);
        if (!*dir) continue;
        word frame = *dir & PHYSICAL;
        volatile word *table = (volatile word *)frame_alias(frame);
        unsigned i = 0;
        while (i < 512 && !table[i]) ++i;
        if (i < 512) continue;
        *dir = 0;
        give_frame(frame);
        --maps.tables;
    }
    if (low64(addr)) install_low64();
}

/* Mutable files must be read successfully before a MAP_FIXED replacement.
   A nonpreemptible syscall may use this 4 MiB vector of staged frame numbers.
   It covers up to 2 GiB of file data, well above the writable volume size. */
static long map_home(word addr, word span, unsigned mode, int fd, word offset, word flags)
{
    word *staged = (word *)(506UL << 20);
    word tables = table_cost(addr, span), count = 0;
    long err = -ENOMEM;
    if (offset > ~0UL - span) return -EOVERFLOW;
    /* Keep this confined to the amd64 arena covered by exclusive_frame.
       A private RW mapping always takes its own fresh copy. */
    int reuse = !maps.compat && addr >= HIGH && addr < TOP && !(offset % PAGE) &&
                (mode & (READ | WRITE)) == READ;
    struct home_view view;
    int rc = vfs_home_view(fd, reuse, &view);
    if (rc < 0) return rc;
    word key = view.key;
#ifdef NATIVE_DIAGNOSTICS
    word reused = 0;
#endif
    while (count * PAGE < span) {
        if (count == (4UL << 20) / sizeof *staged || available <= tables) goto fail;
        word at = offset + count * PAGE;
        word page = key ? reuse_image_frame(key, at) : 0;
        if (page) {
            staged[count++] = page;
#ifdef NATIVE_DIAGNOSTICS
            ++reused;
#endif
            continue;
        }
        page = take_frame();
        word used = 0;
        while (used < PAGE) {
            long n = vfs_read_view(&view, at + used, (void *)(frame_alias(page) + used),
                                   PAGE - used);
            if (n < 0 || (word)n > PAGE - used) {
                give_frame(page);
                err = n < 0 ? n : -EIO;
                goto fail;
            }
            if (!n) break;
            used += n;
        }
        if (!used) {
            give_frame(page);
            break;
        }
        if (key && used == PAGE) remember_image_frame(key, at, page);
        staged[count++] = page;
        if (used < PAGE) {
            clear_bytes(frame_alias(page) + used, PAGE - used);
            break;
        }
    }
    if (!count) return -EINVAL;
    if (wide_address(addr)) {
        err = wide_file(addr, span, mode, NULL, count * PAGE, staged);
        if (err < 0) goto fail;
        return err;
    }
    install_tables(addr, span);
    for (word i = 0; i < span / PAGE; ++i) {
        volatile word *p = leaf(addr + i * PAGE);
        wide_free(*p, PAGE);
        *p = native_entry(i < count ? staged[i] : 0, mode);
    }
    maps.resident += count;
#ifdef NATIVE_DIAGNOSTICS
    if (reused >= 16) {
        extern void process_vm_reuse(unsigned);
        process_vm_reuse(reused / 16);
    }
#endif
    if (addr >= HIGH && !(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)))
        maps.hint = addr + span;
    flush();
    return addr;
fail:
    while (count) give_frame(staged[--count]);
    return err;
}

static long native_map(word addr, word span, unsigned mode, const unsigned char *file,
                       word bytes, word flags)
{
    if (wide_address(addr)) return wide_file(addr, span, mode, file, bytes, NULL);
    /* Validate the entire fixed overlay before discarding old mappings.
       Immutable package and memfd bytes are copied from supervisor aliases.
       Reservations beyond EOF and anonymous pages stay lazy. */
    word need = table_cost(addr, span);
    for (word i = 0; i < bytes; i += PAGE) {
        volatile word *p = leaf(addr + i);
        if (!p || !(*p & PHYSICAL) || (*p & NORMAL_ALIAS)) ++need;
    }
    if (need > available) return -ENOMEM;
    install_tables(addr, span);
    for (word i = 0; i < span; i += PAGE) {
        volatile word *p = leaf(addr + i);
        word frame = *p & PHYSICAL;
        if (*p & NORMAL_ALIAS) {
            wide_free(*p, PAGE);
            frame = 0;
        }
        if (i < bytes) {
            if (!frame) {
                frame = take_frame();
                ++maps.resident;
            } else frame = exclusive_frame(frame, 0);
            word n = bytes - i < PAGE ? bytes - i : PAGE;
            copy_bytes(frame_alias(frame), (word)(file + i), n);
            if (n < PAGE) clear_bytes(frame_alias(frame) + n, PAGE - n);
        } else if (frame) {
            give_frame(frame);
            --maps.resident;
            frame = 0;
        }
        *p = native_entry(frame, mode);
    }
    if (addr >= HIGH && !(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)))
        maps.hint = addr + span;
    flush();
    return addr;
}

static long change_pages(word addr, word length, word prot, int unmap)
{
    if (addr % PAGE || (prot & ~7UL)) return -EINVAL;
    if (unmap && (!length || !native_range(addr, length))) return -EINVAL;
    if (!(addr >= FIRST && addr < LAST && length <= LAST - addr) &&
        !(extended32(addr) && length <= SHM_USER - addr) &&
        !(low64(addr) && length <= LOW64_END - addr) &&
        !(addr >= HIGH && addr < TOP && length <= TOP - addr)) return -ENOMEM;
    if (!length) return 0;
    word span = (length + PAGE - 1) & ~(word)(PAGE - 1);
    word old_data = 0, new_data = 0;
    if (!unmap) {
        for (word a = addr; a < addr + span; a += PAGE) {
            volatile word *p = leaf(a);
            if (!p || !(MODE(*p) & ALLOCATED)) return -ENOMEM;
            if ((prot & WRITE) && (MODE(*p) & SHARED_RO)) return -13;
            if ((prot & EXEC) && (MODE(*p) & DENY_EXEC)) return -13;
            if (!maps.loading32 && !(*p & NORMAL_SHARED) && native_range(a, PAGE)) {
                if (MODE(*p) & WRITE) old_data += PAGE;
                if (prot & WRITE) new_data += PAGE;
            }
        }
        if (!data_room(old_data, new_data)) return -ENOMEM;
    }
    record_peak(maps.resident);
    if (unmap && addr <= FIXED_DATA && FIXED_DATA < addr + span) unmap_fixed_data();
    for (word a = addr; a < addr + span; a += PAGE) {
        volatile word *p = leaf(a);
        if (!p) continue;
        word frame = *p & PHYSICAL;
        if (unmap) {
            if (!(*p & NORMAL_SHARED) && (MODE(*p) & WRITE)) old_data += PAGE;
            wide_free(*p, PAGE);
            *p = 0;
        } else if (*p & NORMAL_ALIAS) {
            *p = wide_entry(*p, (MODE(*p) & ~7u) | prot);
        } else {
            if (prot & WRITE) frame = exclusive_frame(frame, 1);
            *p = native_entry(frame, (MODE(*p) & ~7u) | prot);
        }
    }
    maps.private_data = maps.private_data - old_data + new_data;
    if (unmap) trim_tables(addr, span);
    flush();
    return 0;
}

#ifdef NATIVE_DIAGNOSTICS
/* Classify only the backing store. Never report the address or length. */
unsigned runtime_remap_kind(word addr, word bytes)
{
    if (wide_address(addr)) return 1;
    word i = shm_slot(addr);
    if (i < SHM_SLOTS) return full_shm_length(&maps.shared[i], bytes) ?
            vfs_shm_category(maps.shared[i].id) : 3;
    if (!native_range(addr, bytes)) return 4;
    volatile word *p = leaf(addr);
    if (!p || !(MODE(*p) & ALLOCATED)) return 5;
    return (MODE(*p) & ANONYMOUS) ? 6 : 7;
}
#endif

/* glibc realloc uses mremap on large anonymous allocations. Do not copy
   their contents or materialize untouched pages. Validate the entire source
   and reserve any page tables before altering a single PTE. */
static long remap_private(word addr, word old, word length, word flags)
{
    enum { MAYMOVE = 1 };
    if (addr % PAGE || !old || !length || (flags & ~1UL)) return -EINVAL;
    if (old > TOP - HIGH || length > TOP - HIGH) return -ENOMEM;
    old = (old + PAGE - 1) & ~(word)(PAGE - 1);
    length = (length + PAGE - 1) & ~(word)(PAGE - 1);
    if (!native_range(addr, old) ||
        (maps.fixed.physical && addr <= FIXED_DATA && FIXED_DATA < addr + old)) return -EFAULT;
    unsigned mode = 0;
    for (word a = addr; a < addr + old; a += PAGE) {
        volatile word *p = leaf(a);
        if (!p || (MODE(*p) & (ANONYMOUS | ALLOCATED)) != (ANONYMOUS | ALLOCATED))
            return -EFAULT;
        if (mode && mode != MODE(*p)) return -EFAULT;
        mode = MODE(*p);
    }
    if (length <= old) {
        if (length < old) {
            long rc = change_pages(addr + length, old - length, 0, 1);
            if (rc < 0) return rc;
        }
        return addr;
    }
    word begin = addr + old, extra = length - old;
    word growth = (mode & WRITE) ? extra : 0;
    if (!data_room(0, growth)) return -ENOMEM;
    if (native_range(addr, length) && free_run(begin, addr + length, extra)) {
        if (table_cost(begin, extra) > available) return -ENOMEM;
        install_tables(begin, extra);
        for (word a = begin; a < addr + length; a += PAGE) *leaf(a) = META(mode);
        maps.private_data += growth;
        if (addr >= HIGH && maps.hint == begin) maps.hint = addr + length;
        flush();
        return addr;
    }
    if (!(flags & MAYMOVE)) return -ENOMEM;
    long result = placement(0, length / PAGE, 0);
    if (result < 0) return result;
    word target = (word)result;
    if (table_cost(target, length) > available) return -ENOMEM;
    install_tables(target, length);
    for (word i = 0; i < old; i += PAGE) {
        volatile word *source = leaf(addr + i);
        *leaf(target + i) = *source;
        *source = 0;
    }
    for (word i = old; i < length; i += PAGE) *leaf(target + i) = META(mode);
    maps.private_data += growth;
    if (target >= HIGH) maps.hint = target + length;
    trim_tables(addr, old);
    flush();
    return result;
}

/* Private anonymous memory may be reclaimed immediately on MADV_FREE.
   Like MADV_DONTNEED, it keeps the mapping and zero-fills the next fault. */
/* Linux v6.12 mm/mincore.c ABI. Look only at the caller's mappings.
 * Unlike a read probe this must not fault memory in, split huge sparse
 * reservations or reject a mapped PROT_NONE page. Shared buffers and
 * the active framebuffer have pinned backing. Leave RAM addresses and
 * all bits except the Linux residency bit private. */
static long page_residency(word addr, word length, word vec)
{
    word limit = maps.compat ? 1UL << 32 : FAR_END;
    if (addr % PAGE) return -EINVAL;
    if (addr > limit || length > limit - addr) return -ENOMEM;
    word pages = (length + PAGE - 1) / PAGE;
    if (vec > limit || pages > limit - vec) return -EFAULT;
    unsigned char state[256];
    while (pages) {
        word n = pages < sizeof state ? pages : sizeof state;
        for (word i = 0; i < n;) {
            word run = 1, entry;
            if (wide_address(addr)) {
                word unit;
                entry = *wide_find(addr, &unit);
                if (!(MODE(entry) & ALLOCATED)) return -ENOMEM;
                run = (unit - (addr & (unit - 1))) / PAGE;
                if (run > n - i) run = n - i;
            } else if ((addr >= FB_USER && addr - FB_USER < maps.fb_length) ||
                       (addr >= SHM_USER && shared_range(addr, 1))) {
                state[i++] = 1;
                addr += PAGE;
                continue;
            } else {
                volatile word *pte = leaf(addr);
                entry = pte ? *pte : 0;
                if (!(MODE(entry) & ALLOCATED)) return -ENOMEM;
            }
            memset(state + i, !!(entry & PHYSICAL), run);
            i += run;
            addr += run * PAGE;
        }
        /* Snapshot the result before touching a possibly overlapping vec. */
        if (!user_writable(vec, n)) return -EFAULT;
        memcpy((void *)vec, state, n);
        vec += n;
        pages -= n;
    }
    return 0;
}

static long advise(word addr, word length, word how)
{
    if (wide_address(addr)) {
        if (addr % PAGE || length > FAR_END - addr) return -EINVAL;
        if (how <= 3 || (how >= 14 && how <= 17)) return 0;
        if (how != 4 && how != 8) return -EINVAL;
        record_peak(maps.resident);
        return wide_change(addr, length, WIDE_DISCARD, 0);
    }
    if (addr % PAGE || !native_range(addr, length)) return -EINVAL;
    if (how <= 3 || how == 14 || how == 15 || how == 16 || how == 17) return 0;
    if (how != 4 && how != 8) return -EINVAL;
    for (word a = addr; a < addr + length; a += PAGE) {
        volatile word *p = leaf(a);
        if (!p || !(MODE(*p) & ANONYMOUS)) return -EINVAL;
    }
    record_peak(maps.resident);
    for (word a = addr; a < addr + length; a += PAGE) {
        volatile word *p = leaf(a);
        word frame = *p & PHYSICAL;
        if (!frame) continue;
        give_frame(frame);
        --maps.resident;
        *p = META(MODE(*p));
    }
    flush();
    return 0;
}
#else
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

#endif

/* Private mappings. ld.so first reserves the object's complete span,
   then overlays its PT_LOAD segments and anonymous BSS with MAP_FIXED.
   No file storage or supervisor mapping is ever exposed directly to ring 3. */
#if defined(NATIVE_DIAGNOSTICS) && defined(NATIVE_DESKTOP)
/* This is a bounded diagnostic history, never part of a page-table
   allocation. Do not inflate the fixed per-process directory slab. */
enum { DIAGNOSTIC_TEXT = 1024 };
static struct code_interval {
    uint32_t owner, pages, library;
    word first;
} code_history[DIAGNOSTIC_TEXT];
static unsigned recent_text, text_generation[RUNTIME_SLOTS], next_generation_id;
/* A zygote hands its loaded libraries to descendants without a new mmap.
   Remember the generations and the history boundaries at fork. */
enum { TEXT_ANCESTORS = 4 };
struct text_origin { unsigned generation, limit; };
static struct text_origin originals[RUNTIME_SLOTS][TEXT_ANCESTORS];

static void diagnostic_text(word addr, word bytes, int fd)
{
    if (!bytes || !process_mntns()) return;
    extern unsigned vfs_diag_library(int);
    unsigned index = recent_text++ % DIAGNOSTIC_TEXT;
    code_history[index] = (struct code_interval){
        text_generation[VM_SLOT], (bytes + PAGE - 1) / PAGE, vfs_diag_library(fd), addr / PAGE
    };
}

static void diagnostic_trap(word pc, unsigned vector, unsigned error, word address)
{
    extern void process_vm_trap(unsigned, unsigned, unsigned, unsigned);
    unsigned library = 0;
    for (unsigned i = 0; i < DIAGNOSTIC_TEXT && i < recent_text; ++i) {
        const struct code_interval *r = &code_history[(recent_text - 1 - i) % DIAGNOSTIC_TEXT];
        if (pc / PAGE - r->first >= r->pages) continue;
        int owned = r->owner == text_generation[VM_SLOT];
        for (unsigned k = 0; !owned && k < TEXT_ANCESTORS; ++k) {
            struct text_origin origin = originals[VM_SLOT][k];
            owned = origin.generation && origin.generation == r->owner &&
                    recent_text - 1 - i < origin.limit;
        }
        if (owned) {
            library = r->library ? r->library : 254;
            break;
        }
    }
    unsigned area = vector != 14 ? 0 : !address ? 1 : address < PAGE ? 2 :
                    address < 65536 ? 3 : address >= TOP && !wide_address(address) ? 4 : 5;
    process_vm_trap(vector, error, area, library);
}
#endif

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
#ifdef NATIVE_DESKTOP
    /* Support both the MAP_NORESERVE and ordinary anonymous reservations
       used for V8 and PartitionAlloc. Fixed mappings in the existing ABI
       stay in their original arena. The i386 layout is unchanged. */
    if (!maps.compat && (flags & MAP_ANONYMOUS) &&
        (wide_address(hint) || (length >= (1UL << 30) &&
         !(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE | MAP_32BIT))))) {
        if ((flags & MAP_32BIT) && !(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)))
            hint = 0;
        else {
            if (flags & MAP_FIXED) record_peak(maps.resident);
            return wide_map(hint, length, prot, flags);
        }
    }
    if (length > TOP - HIGH) return -ENOMEM;
#else
    if (length > MAP_END - MAP_START) return -ENOMEM;
#endif
    word pages = (length + PAGE - 1) / PAGE;
    word span = pages * PAGE;
#ifdef NATIVE_DESKTOP
    long result = wide_address(hint) && (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE))
                    ? wide_place(hint, length, flags) : placement(hint, pages, flags);
#else
    long result = placement(hint, pages, flags);
#endif
    if (result < 0) return result;

    word addr = (word)result, bytes = 0, size = 0;
    const unsigned char *file = NULL;
#ifdef NATIVE_DESKTOP
    if (low64(addr)) {
        if (!(flags & MAP_ANONYMOUS) || (prot & EXEC)) return -13;
        if (maps.fixed.physical && addr <= FIXED_DATA && FIXED_DATA < addr + span)
            return -16; /* Explicit munmap must release the memfd pin first. */
    }
#endif
    if (flags & MAP_FIXED) record_peak(private_pages());
#ifdef NATIVE_DESKTOP
    /* The compressed allocator accounts for itself in wide_change(). */
    word old_data = !wide_address(addr) && (flags & MAP_FIXED) ? writable_bytes(addr, span) : 0;
    word new_data = !wide_address(addr) && (prot & WRITE) ? span : 0;
    if (!data_room(old_data, new_data)) return -ENOMEM;
    if (!(flags & MAP_ANONYMOUS) && vfs_mount_noexec(fd)) {
        if ((prot & EXEC) || !runtime_has_nx()) return -13;
        shared |= DENY_EXEC;
    }
#endif
    if (!(flags & MAP_ANONYMOUS)) {
#ifdef NATIVE_DESKTOP
        if (vfs_is_home(fd)) {
            long rc = map_home(addr, span, ALLOCATED | shared | prot, fd, offset, flags);
            if (rc >= 0) maps.private_data = maps.private_data - old_data + new_data;
            return rc;
        }
#endif
        file = vfs_mapping(fd, &size);
        if (!file) return -EBADF;
        if (offset >= size) return -EINVAL;
        bytes = size - offset < span ? size - offset : span;
        file += offset;
    }
#ifdef NATIVE_DESKTOP
    unsigned mode = ALLOCATED | shared | prot;
    if (low64(addr)) mode |= DENY_EXEC;
    if (flags & MAP_ANONYMOUS) mode |= ANONYMOUS;
    else if (vfs_memfd_noexec(fd) || vfs_is_tmpfs(fd)) {
        /* Validate before native_map can replace a MAP_FIXED target. */
        if ((prot & EXEC) || !runtime_has_nx()) return -13;
        mode |= DENY_EXEC;
    }
    if (file && bytes == span && !maps.compat && (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE))) {
        word physical, total;
        int id = vfs_shm_get(fd, &physical, &total);
        if (id >= 0 && offset < total && span <= total - offset) {
            if (wide_address(addr))
                return wide_private_memfd(addr, span, mode, id, physical + offset);
            return normal_memfd(addr, span, mode, id, physical + offset, 1, old_data, new_data);
        }
    }
    long mapped = native_map(addr, span, mode, file, bytes, flags);
    if (mapped >= 0) maps.private_data = maps.private_data - old_data + new_data;
#ifdef NATIVE_DIAGNOSTICS
    if (mapped >= 0 && maps.moz[0].file && file && !offset && vfs_is_package(fd))
        runtime_moz_image(addr, file, size);
#endif
    return mapped;
#else
    if (file) copy_bytes(addr, (word)file, bytes);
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
#endif
}

#ifndef NATIVE_DESKTOP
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

#endif

#ifdef NATIVE_DESKTOP
/* One non-nesting signal frame per thread. The user copy gives libc its
   usual handler ABI. Never use writable user memory as an iret or fxrstor
   source. In particular a forged rt_sigreturn cannot set CS or RFLAGS. */
#define CHLD_BIT (1UL << 16)
#define CANCEL_BIT (1UL << 31)
struct saved_signal {
    struct regs frame;
    _Alignas(16) unsigned char fx[512];
    word stack, mask, synchronous;
    struct altstack alt;
};
/* The task array occupies the lower half of the 504 MiB reserve. */
#define saved_signals ((struct saved_signal *)((504UL << 20) + (1UL << 19)))
_Static_assert(sizeof(struct saved_signal) * RUNTIME_SLOTS <= (1UL << 19), "signal reserve");

struct signal_context {
    word flags, link;
    struct altstack alt;
    word r8, r9, r10, r11, r12, r13, r14, r15;
    word rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags;
    word selectors, error, trap, oldmask, cr2, fpstate, reserved[8];
    word mask;
};
struct signal_frame {
    word restorer;
    struct signal_context context;
    struct child_info info;
    unsigned char fpstate[512];
    /* A glibc handler may copy all of ucontext_t, including its reserved
       tail. Keep that read inside the alternate stack even at a guard page. */
    unsigned char tail[64];
};
_Static_assert(sizeof(struct signal_context) == 304 &&
               offsetof(struct signal_frame, fpstate) == 440, "x86-64 signal frame");

/* The stack grows downward. Its initial, one-past-the-end SP is valid. */
static int on_altstack(word sp)
{
    return !(local.alt.flags & SS_AUTODISARM) && sp > local.alt.base &&
           sp - local.alt.base <= local.alt.size;
}

long runtime_sigaltstack(word set, word get, word sp)
{
    struct altstack old = local.alt;
    old.flags &= SS_AUTODISARM;
    if (!old.size) old.flags |= SS_DISABLE;
    else if (on_altstack(sp)) old.flags |= SS_ONSTACK;

    if (set) {
        struct altstack next;
        if (!user_ok(set, sizeof next)) return -EFAULT;
        memcpy(&next, (const void *)set, sizeof next);
        if (old.flags & SS_ONSTACK) return -EPERM;
        unsigned mode = next.flags & ~SS_AUTODISARM;
        if (mode == SS_DISABLE) {
            next.base = next.size = 0;
        } else {
            if (mode && mode != SS_ONSTACK) return -EINVAL;
            if (next.size < 2048) return -ENOMEM;
            /* Do not prefault a potentially large region or reject guard
               pages. Validate the actual writable frame on every delivery. */
            /* Wine places its alternate signal stack in the same private
               low mapping as its TEB. Keep the final 64 KiB guard intact. */
            word limit = wide_address(next.base) ? FAR_END : next.base >= HIGH ?
                         TOP : low64(next.base) ? LOW64_END : LAST;
            if (next.base < FIRST || next.base >= limit ||
                next.size > limit - next.base) return -EFAULT;
        }
        next.pad = 0;
        local.alt = next;
    }
    return get ? put(get, &old, sizeof old) : 0;
}

/* Included in the non-preemptible native signal path. A shared pending
 * queue belongs to the thread group, a private queue to its target task.
 * There are no references to files, signal handlers, or sender slots. */
static int group_blocks(unsigned group, word bit)
{
    int live = 0;
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i) {
        const struct thread_state *t = &threads[i];
        if (!t->tid || t->owner != group) continue;
        if (!(t->mask & bit)) return 0;
        live = 1;
    }
    return live;
}

/* Return 1 when handled, 0 to use the normal process disposition. Keep
 * stop/continue, child reports and NPTL cancellation on their own paths.
 * Signals with unusual default actions need explicit process semantics. */
int runtime_queue_async(unsigned group, unsigned thread, unsigned sig)
{
    if (!group || group >= RUNTIME_SLOTS || !sig || sig > 64) return 0;
    switch (sig) {
    case 9: case 17: case 18: case 19: case 20: case 21: case 22:
    case 23: case 28: case 32: case 33: return 0;
    }
    word bit = 1UL << (sig - 1);
    struct runtime *p = &spaces[group].state;
    struct signal_queue *q = &p->signals;
    /* pv-adverb installs a SIGTERM handler to forward termination to
       its main child. A caught signal needs the target's user frame
       even when no thread masks it. Do not validate user addresses in
       the sender's address space. deliver_one checks them on delivery. */
    int caught = p->actions[sig-1].handler > 1 && !spaces[p->vm].memory.compat;
    if (thread < RUNTIME_SLOTS) {
        struct thread_state *t = &threads[thread];
        if (!t->tid || t->owner != group) return -ESRCH;
        if (!(t->mask & bit) && !caught) return 0;
        q = &t->signals;
    } else if (!caught && !group_blocks(group, bit)) return 0;
    if (p->actions[sig-1].handler == 1) return 1;
    if (sig < 32 && (q->bits & bit)) return 1;
    unsigned uid = process_uid();
    if (q->count == sizeof q->entries / sizeof q->entries[0] || uid > UINT16_MAX)
        return -EAGAIN;
    q->entries[q->count++] = (struct notice){
        process_pid_for(group, current.pid), uid, sig, thread < RUNTIME_SLOTS
    };
    q->bits |= bit;
    return 1;
}

static void remove_notice(struct signal_queue *q, unsigned sig, struct child_info *out)
{
    word bit = 1UL << (sig - 1);
    if (!(q->bits & bit)) return;
    unsigned retained = 0;
    int taken = 0;
    q->bits &= ~bit;
    for (unsigned i = 0; i < q->count; ++i) {
        struct notice n = q->entries[i];
        if (n.signo == sig && !taken) {
            if (out) {
                *out = (struct child_info){
                    .signo = sig, .pid = n.pid, .uid = n.uid,
                    .code = n.directed ? -6 : 0 /* SI_TKILL or SI_USER */
                };
                taken = 1;
            }
            continue; /* NULL discards all instances on SIG_IGN */
        }
        if (n.signo == sig) q->bits |= bit;
        q->entries[retained++] = n;
    }
    q->count = retained;
}

static void discard_notices(unsigned sig)
{
    remove_notice(&current.signals, sig, NULL);
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i)
        if (threads[i].tid && threads[i].owner == active)
            remove_notice(&threads[i].signals, sig, NULL);
}

/* Readers see their own pending set first, then process signals.
 * Observing readiness never consumes a signal, including through epoll. */
int runtime_signalfd(word mask, struct child_info *out)
{
    mask &= local.mask;
    word bits = mask & (local.signals.bits | (local.cancels ? CANCEL_BIT : 0));
    if (!bits)
        bits = mask & (current.signals.bits | (current.pending.signo ? CHLD_BIT : 0));
    if (!bits) return 0;
    if (!out) return 1;
    unsigned sig = (unsigned)__builtin_ctzl(bits) + 1;
    if (sig == 17) {
        *out = current.pending;
        current.pending.signo = 0;
    } else if (sig == 32) {
        *out = (struct child_info){
            .signo = 32, .pid = process_local_pid(current.pid), .uid = local.cancel_uid, .code = -6
        };
        --local.cancels;
    } else {
        struct signal_queue *q = local.signals.bits & (1UL << (sig - 1))
            ? &local.signals : &current.signals;
        remove_notice(q, sig, out);
    }
    out->uid = process_map_id(out->uid, 0);
    return 1;
}

void runtime_queue_child(unsigned parent, const struct child_info *info)
{
    /* PID 1 already uses the stage supervisor's wait/poll path. Like other
       standard signals one pending bit represents all unreaped children. */
    if (!parent || parent >= RUNTIME_SLOTS) return;
    struct runtime *p = &spaces[parent].state;
    const struct action *a = &p->actions[16];
    if (!p->pid || a->handler == 1 || p->pending.signo) return;
    if (!a->handler && !group_blocks(parent, CHLD_BIT)) return;
    if (info->code >= 5 && (a->flags & 1)) return; /* SA_NOCLDSTOP */
    p->pending = *info;
}

int runtime_is_compat(void) { return maps.compat; }

/* x86-64 NPTL uses tgkill(TGID,TID,32) to interrupt a cancellation
   point. Only the registered user handler decides whether to unwind.
   Within a single TGID, requests by the same UID have identical siginfo.
   Count them separately so a masked realtime signal is never coalesced. */
int runtime_queue_cancel(unsigned slot)
{
    if (slot >= RUNTIME_SLOTS || !threads[slot].tid) return -ESRCH;
    struct thread_state *t = &threads[slot];
    if (t->owner != active) return -EPERM;
    if (maps.compat) return -ENOSYS;
    const struct action *a = &current.actions[31];
    if (a->handler == 1) return 0; /* SIG_IGN */
    if (!a->handler || !(a->flags & 0x04000000UL) ||
        !native_access(a->handler, 1, EXEC) ||
        !native_access(a->restorer, 1, EXEC)) return -ENOSYS;
    unsigned uid = process_uid();
    if (uid > UINT16_MAX || t->cancels == UINT16_MAX ||
        (t->cancels && t->cancel_uid != uid)) return -EAGAIN;
    t->cancel_uid = uid;
    ++t->cancels;
    return 0;
}

static void clear_cancels(void)
{
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i)
        if (threads[i].owner == active) threads[i].cancels = 0;
}

static unsigned pending_signal(unsigned slot)
{
    const struct thread_state *t = &threads[slot];
    if (!t->tid || saved_signals[slot].stack) return 0;
    const struct runtime *p = &spaces[t->owner].state;
    if (t->cancels && !(t->mask & CANCEL_BIT) && p->actions[31].handler > 1)
        return 32;
    if (p->pending.signo && !(t->mask & CHLD_BIT) && p->actions[16].handler > 1)
        return 17;
    word bits = t->signals.bits & ~t->mask;
    if (!bits) bits = p->signals.bits & ~t->mask;
    return bits ? (unsigned)__builtin_ctzl(bits) + 1 : 0;
}

/* Return 2 if interrupted blocking I/O should restart after the handler. */
int runtime_signal_ready(unsigned slot)
{
    unsigned sig = pending_signal(slot);
    if (!sig) return 0;
    const struct runtime *p = &spaces[threads[slot].owner].state;
    return (p->actions[sig - 1].flags & 0x10000000UL) ? 2 : 1;
}

struct trap_detail { word vector, error, address; int code; };

static int deliver_one(struct regs *r, unsigned sig, const struct trap_detail *fault)
{
    if (!sig) return 0;
    const struct action a = current.actions[sig - 1];
    /* A blocked termination signal regains its default effect when
       unblocked. Negative results name the terminating signal. */
    if (!a.handler) return -(int)sig;
    if (!(a.flags & 0x04000000UL) || !native_access(a.handler, 1, EXEC) ||
        !native_access(a.restorer, 1, EXEC) || (r->rsp > TOP && !wide_address(r->rsp - 1)) ||
        (r->rip >= TOP && !wide_address(r->rip)) || r->cs != 0x23 || r->ss != 0x1b) return -11;

    /* Only the interrupted stack has a SysV red zone to preserve. Keep
       handler RSP at 16n+8 with a 64-byte aligned floating-point image. */
    int already = on_altstack(r->rsp);
    int enter = (a.flags & SA_ONSTACK) && local.alt.size && !already;
    if (!enter && r->rsp < sizeof(struct signal_frame) + 192) return -11;
    word top = enter ? local.alt.base + local.alt.size : r->rsp - 128;
    word fp = (top - 512 - 64) & ~63UL;
    word sp = fp - offsetof(struct signal_frame, fpstate);
    if (((enter || already) && sp <= local.alt.base) ||
        !native_access(sp, sizeof(struct signal_frame), WRITE)) return -11;

    struct saved_signal *save = &saved_signals[running];
    save->stack = sp;
    save->synchronous = fault != NULL;
    save->alt = local.alt;
    /* ppoll/pselect save the pre-syscall mask in the signal frame.
       During the handler the temporary wait mask is still in effect. */
    save->mask = local.wait_mask_active ? local.before_wait : local.mask;
    local.wait_mask_active = 0;
    save->frame = *r;
    __asm__ volatile ("fxsave64 %0" : "=m"(save->fx));
    struct signal_frame *sf = (struct signal_frame *)sp;
    memset(sf, 0, sizeof *sf);
    sf->restorer = a.restorer;
    if (fault) {
        sf->info.signo = sig;
        sf->info.code = fault->code;
        /* _sigfault.si_addr shares the 16-byte preamble with _sigchld. */
        memcpy((char *)&sf->info + 16, &fault->address, sizeof(word));
        if (sig == 31) {
            /* Linux _sigsys after the preamble: si_call_addr, si_syscall,
             * si_arch. Leave original registers and the post-SYSCALL RIP
             * in ucontext. The filter's data goes in si_errno. */
            sf->info.error = (int)fault->error;
            uint32_t fields[] = {(uint32_t)r->rax, 0xc000003eU};
            memcpy((char *)&sf->info + 24, fields, sizeof fields);
        }
    } else if (sig == 32) {
        sf->info = (struct child_info){
            .signo = 32, .code = -6, /* SI_TKILL */
            .pid = process_local_pid(current.pid), .uid = local.cancel_uid
        };
        --local.cancels;
    } else if (sig == 17) {
        sf->info = current.pending;
        current.pending.signo = 0;
    } else {
        struct signal_queue *q = local.signals.bits & (1UL << (sig - 1))
            ? &local.signals : &current.signals;
        remove_notice(q, sig, &sf->info);
    }
    if (!fault) sf->info.uid = process_map_id(sf->info.uid, 0);
    sf->context = (struct signal_context){
        .flags = 2, .alt = local.alt, /* UC_SIGCONTEXT_SS */
        .r8 = r->r8, .r9 = r->r9, .r10 = r->r10, .r11 = r->r11,
        .r12 = r->r12, .r13 = r->r13, .r14 = r->r14, .r15 = r->r15,
        .rdi = r->rdi, .rsi = r->rsi, .rbp = r->rbp, .rbx = r->rbx,
        .rdx = r->rdx, .rax = r->rax, .rcx = r->rcx,
        .rsp = r->rsp, .rip = r->rip, .eflags = r->flags,
        .selectors = r->cs | (r->ss << 48), .fpstate = fp,
        .oldmask = save->mask, .mask = save->mask
    };
    if (fault) {
        sf->context.error = sig == 31 ? 0 : fault->error;
        sf->context.trap = fault->vector;
        if (fault->vector == 14) sf->context.cr2 = fault->address;
    }
    if (!local.alt.size) sf->context.alt.flags |= SS_DISABLE;
    if (local.alt.flags & SS_AUTODISARM) local.alt = (struct altstack){0};
    /* FXSAVE64 bytes 416..511 are reserved, not processor state. */
    memcpy(sf->fpstate, save->fx, 416);
    local.mask |= a.mask;
    if (!(a.flags & 0x40000000UL)) local.mask |= 1UL << (sig - 1);
    if (a.flags & 0x80000000UL) {
        current.actions[sig - 1].handler = 0;
        if (sig == 32) clear_cancels();
    }
    r->rsp = sp;
    r->rip = a.handler;
    r->rdi = sig;
    r->rsi = (word)&sf->info;
    r->rdx = (word)&sf->context;
    r->rax = 0;
    r->flags = 0x202;
    return 1;
}

/* The scheduler retries a blocked syscall without returning to userspace.
   Copy a replacement signal set once, even if a sibling alters or unmaps
   the source. Kernel entry and the first test for readiness are atomic. */
int runtime_wait_mask(word set, word bytes, int packed)
{
    if (local.wait_mask_active || !set) return 0;
    if (packed) { /* pselect6's sixth argument is {sigmask, size}. */
        word pair[2];
        if (!user_ok(set, sizeof pair)) return -EFAULT;
        memcpy(pair, (const void *)set, sizeof pair);
        set = pair[0];
        bytes = pair[1];
        if (!set) return 0;
    }
    if (bytes != sizeof(word)) return -EINVAL;
    if (!user_ok(set, sizeof(word))) return -EFAULT;
    word mask;
    memcpy(&mask, (const void *)set, sizeof mask);
    local.before_wait = local.mask;
    local.wait_mask_active = 1;
    local.mask = mask & ~CANT_MASK;
    return 0;
}

int runtime_deliver_signal(struct regs *r)
{
    if (local.wait_mask_active) {
        /* Only an interrupted wait delivers under the temporary mask.
           On readiness, timeout or error restore before testing for the
           caller's newly deliverable pending signals. */
        if ((long)r->rax == -4) {
            unsigned sig = pending_signal(running);
            if (sig) return deliver_one(r, sig, NULL);
        }
        local.mask = local.before_wait;
        local.wait_mask_active = 0;
    }
    return deliver_one(r, pending_signal(running), NULL);
}

/* Mirrors the Linux x86-64 signal context for a subset of synchronous
 * user exceptions. Page population is tried first in the assembly gate.
 * Kernel, i386, masked, recursive and unhandled faults keep the old path. */
int runtime_trap(word *stack, word cr2)
{
    if (!initialized || maps.compat || saved_signals[running].stack) return 0;
    _Static_assert(offsetof(struct regs, rip) == 15 * sizeof(word) &&
                   sizeof(struct regs) == 20 * sizeof(word), "trap assembly layout");
    struct regs r;
    memcpy(&r, stack, offsetof(struct regs, rip));
    memcpy(&r.rip, stack + 17, 5 * sizeof(word));
    if (r.cs != 0x23 || r.ss != 0x1b) return 0;
    struct trap_detail fault = {stack[15], stack[16], r.rip, 1};
    unsigned sig;
    switch (fault.vector) {
    case 0: sig = 8; break; /* FPE_INTDIV */
    /* INT3 saves the PC immediately after the breakpoint. Linux x86
       delivers SI_KERNEL with an empty address on this signal. */
    case 3: sig = 5; fault.code = 128; fault.address = 0; break;
    case 6: sig = 4; fault.code = 2; break; /* ILL_ILLOPN */
    case 13: sig = 11; fault.code = 128; fault.address = 0; break; /* SI_KERNEL */
    case 14: {
        if ((fault.error & 12) != 4) return 0;
        sig = 11;
        fault.address = cr2;
        word unit;
        volatile word *pte = wide_address(cr2) ? wide_find(cr2, &unit) : leaf(cr2);
        fault.code = pte && (MODE(*pte) & ALLOCATED) ? 2 : 1;
        break;
    }
    default: return 0;
    }
#ifdef NATIVE_DIAGNOSTICS
    if (process_mntns()) diagnostic_trap(r.rip, fault.vector, fault.error, fault.address);
#endif
    if ((local.mask & (1UL << (sig - 1))) || current.actions[sig - 1].handler <= 1)
        return 0;
    if (deliver_one(&r, sig, &fault) != 1) return 0;
    memcpy(stack, &r, offsetof(struct regs, rip));
    memcpy(stack + 17, &r.rip, 5 * sizeof(word));
    return 1;
}

int runtime_seccomp_trap(struct regs *r, unsigned data)
{
    /* SIGSYS cannot be ignored or queued indefinitely. Failed delivery,
     * a masked or recursive signal, or a switch to an unsupported signal
     * ABI terminates the task group. The syscall itself never runs. */
    if (!initialized || maps.compat || saved_signals[running].stack ||
        (local.mask & (1UL << 30)) || current.actions[30].handler <= 1)
        return 0;
    struct trap_detail detail = {0, data, r->rip, 1}; /* SYS_SECCOMP */
    return deliver_one(r, 31, &detail) == 1;
}

int runtime_sigreturn(struct regs *r)
{
    struct saved_signal *save = &saved_signals[running];
    if (!save->stack || r->rsp != save->stack + sizeof(word)) return -EINVAL;
    *r = save->frame;
    if (save->synchronous) {
        /* Wine's SEH machinery and SA_SIGINFO handlers can repair user
         * GPRs/PC. Never load selectors, RFLAGS, fpstate or a privileged
         * return frame from user memory. A bad context kills this task. */
        struct signal_context c;
        word addr = save->stack + offsetof(struct signal_frame, context);
        if (!native_access(addr, sizeof c, READ)) return -EFAULT;
        memcpy(&c, (const void *)addr, sizeof c);
        if (!native_access(c.rip, 1, EXEC) || !c.rsp ||
            !native_access(c.rsp - 1, 1, WRITE)) return -EFAULT;
        r->r8 = c.r8; r->r9 = c.r9; r->r10 = c.r10; r->r11 = c.r11;
        r->r12 = c.r12; r->r13 = c.r13; r->r14 = c.r14; r->r15 = c.r15;
        r->rdi = c.rdi; r->rsi = c.rsi; r->rbp = c.rbp; r->rbx = c.rbx;
        r->rdx = c.rdx; r->rax = c.rax; r->rcx = c.rcx;
        r->rsp = c.rsp; r->rip = c.rip;
    }
    local.mask = save->mask;
    local.alt = save->alt;
    __asm__ volatile ("fxrstor64 %0" :: "m"(save->fx) : "memory");
    save->stack = 0;
    return 0;
}
#endif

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
    if (action) {
        *slot = next;
#ifdef NATIVE_DESKTOP
        if (next.handler == 1) discard_notices(sig);
        if (sig == 17 && (next.handler == 1 || (!next.handler && !(local.mask & CHLD_BIT))))
            current.pending.signo = 0;
        if (sig == 32 && next.handler <= 1) clear_cancels();
#endif
    }
    return 0;
}

#ifdef NATIVE_DESKTOP
/* The i386 kernel sigaction is 20 bytes, including an unaligned 64-bit
   mask. libc's public struct sigaction has a different layout. Only the
   native ABI has a usable signal frame and restorer at present. */
long runtime_sigaction32(word sig, word action, word old, word size)
{
    struct action32 { uint32_t handler, flags, restorer, low, high; };
    _Static_assert(sizeof(struct action32) == 20, "i386 rt_sigaction");
    if (size != 8 || sig < 1 || sig > 64 ||
        (action && (sig == 9 || sig == 19))) return -EINVAL;
    struct action *slot = &current.actions[sig - 1];
    if (slot->handler > 1) return -ENOSYS;
    struct action32 in = {0};
    if (action) {
        if (!user_ok(action, sizeof in)) return -EFAULT;
        memcpy(&in, (const void *)action, sizeof in);
        if (in.handler > 1) return -ENOSYS;
    }
    if (old) {
        struct action32 out = {slot->handler, slot->flags, slot->restorer,
                               slot->mask, slot->mask >> 32};
        if (put(old, &out, sizeof out)) return -EFAULT;
    }
    if (action) {
        word mask = ((word)in.high << 32) | in.low;
        *slot = (struct action){in.handler, in.flags, in.restorer, mask & ~CANT_MASK};
        if (in.handler == 1) discard_notices(sig);
        if (sig == 17 && (in.handler == 1 || !(local.mask & CHLD_BIT))) current.pending.signo = 0;
    }
    return 0;
}
#endif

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
#ifdef NATIVE_DESKTOP
    if (!(local.mask & CHLD_BIT) && !current.actions[16].handler) current.pending.signo = 0;
#endif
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
int runtime_group(unsigned slot, int session)
{
    if (slot >= RUNTIME_SLOTS) return -ESRCH;
    const struct runtime *p = &spaces[slot].state;
    return session ? p->sid : p->pgid;
}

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

static word resource_maximum(unsigned resource)
{
    static const word maximum[16] = {
#ifdef NATIVE_DESKTOP
        ~0UL, ~0UL, TOP - HIGH, LAST - MAP_END, 0, FRAME_END - FRAME_FIRST,
        RUNTIME_SLOTS, 512, 0, TOP - HIGH + LAST - FIRST, 0, 0, 0, 0, 0, ~0UL
#else
        ~0UL, ~0UL, MAP_START - HEAP, LAST - MAP_END, 0, LAST - FIRST,
        RUNTIME_SLOTS, 256, 0, LAST - FIRST, 0, 0, 0, 0, 0, ~0UL
#endif
    };
#ifdef NATIVE_DESKTOP
    if (!maps.compat && (resource == 2 || resource == 9))
        return FAR_END - FAR_BASE + maximum[resource];
    if (resource == 5) return total_frames * PAGE;
#endif
    return maximum[resource];
}

#ifdef NATIVE_DESKTOP
long runtime_getrlimit32(word resource, word addr, int legacy)
{
    if (resource >= 16) return -EINVAL;
    word value = resource_maximum(resource);
    word ceiling = legacy ? 0x7fffffffu : 0xffffffffu;
    if (value > ceiling) value = ceiling;
    uint32_t pair[2] = {value, value};
    if (resource == 2 && current.data_limited) {
        pair[0] = current.data_soft > ceiling ? ceiling : current.data_soft;
        pair[1] = current.data_hard > ceiling ? ceiling : current.data_hard;
    }
    return put(addr, pair, sizeof pair);
}
#endif

static long limits(int pid, word resource, word next, word old)
{
    struct runtime *target = process_state(process_global_pid(pid));
    if (!target) return -ESRCH;
    if (resource >= 16) return -EINVAL;
    word value = resource_maximum(resource);
    word pair[2] = {value, value};
#ifdef NATIVE_DESKTOP
    if (resource == 2) {
        if (target->data_limited) {
            pair[0] = target->data_soft;
            pair[1] = target->data_hard;
        }
        if (next) {
            word limit[2];
            if (target != &current) return -EPERM;
            if (!user_ok(next, sizeof limit)) return -EFAULT;
            memcpy(limit, (const void *)next, sizeof limit);
            if (limit[0] > limit[1]) return -EINVAL;
            if (limit[1] > pair[1]) return -EPERM;
            if (old && put(old, pair, sizeof pair)) return -EFAULT;
            current.data_limited = 1;
            current.data_soft = limit[0];
            current.data_hard = limit[1];
            return 0;
        }
    }
#endif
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

#ifdef NATIVE_DESKTOP
unsigned long runtime_realtime_ms(void)
{
    word ms = 0;
    read_clock(0, &ms);
    return ms;
}
#endif

/* This kernel schedules one guest CPU. Account dispatch intervals, not
   the address space temporarily installed to retry a blocked syscall.
   The scheduler and its idle HLT loop have no billed task. */
static unsigned cpu_slot = RUNTIME_SLOTS;
static word cpu_since;

void runtime_cpu_resume(void)
{
    cpu_slot = running;
    cpu_since = net_millis();
}

void runtime_cpu_pause(void)
{
    if (cpu_slot == RUNTIME_SLOTS) return;
    struct thread_state *t = &threads[cpu_slot];
    word elapsed = net_millis() - cpu_since;
    if (t->tid) {
        t->cpu_ms += elapsed;
        struct runtime *group = &spaces[t->owner].state;
        group->self.cpu_ms += elapsed;
#ifdef NATIVE_DIAGNOSTICS
        /* One numeric aggregate per CPU second, no per-syscall timing. */
        if (group->self.cpu_ms / 1000 != (group->self.cpu_ms - elapsed) / 1000) {
            extern void process_cpu_sample(unsigned, unsigned);
            process_cpu_sample(group->pid, group->self.cpu_ms / 1000);
        }
#endif
    }
    cpu_slot = RUNTIME_SLOTS;
}

/* Linux include/linux/posix-timers.h: the CLOCK_SCHED form encodes
   (~pid << 3) | 2, plus bit 2 for a thread. Scope TIDs to this group. */
static long cpu_time(int id, word *ms)
{
    int thread = id == 3 || (id < 0 && (id & 4));
    unsigned slot = thread ? running : active;
    if (id < 0) {
        if ((id & 3) != 2) return -EINVAL;
        unsigned name = ~(unsigned)id >> 3;
        if (name) {
            int target = process_global_pid(name);
            if (target <= 0) return -EINVAL;
            for (slot = 0; slot < RUNTIME_SLOTS; ++slot) {
                if (thread ? (threads[slot].owner == active && threads[slot].tid == target)
                           : spaces[slot].state.pid == target) break;
            }
            if (slot == RUNTIME_SLOTS) return -EINVAL;
        }
    }
    *ms = thread ? threads[slot].cpu_ms : spaces[slot].state.self.cpu_ms;
    if (cpu_slot < RUNTIME_SLOTS &&
        (thread ? slot == cpu_slot : slot == threads[cpu_slot].owner))
        *ms += net_millis() - cpu_since;
    return 0;
}

enum time_format { TS64, TV64, TS32, TV32, TS64_I386 };

static long clock_value(int id, word addr, int resolution, enum time_format format)
{
    word ms = 1;
    if (id == 2 || id == 3 || id < 0) {
        long rc = cpu_time(id, &ms);
        if (rc < 0) return rc;
        if (resolution) ms = 1;
    } else {
        /* REALTIME, MONOTONIC, MONOTONIC_RAW, coarse clocks, BOOTTIME. */
        if (id > 7) return -EINVAL;
        if (!resolution && read_clock(id, &ms)) return -EIO;
    }
    if (resolution && !addr) return 0;
    word fraction = (ms % 1000) * (format == TV32 || format == TV64 ? 1000 : 1000000);
    if (format == TS32 || format == TV32) {
        /* Linux's old i386 ABI returns the low 32 bits of epoch seconds. */
        int pair[2] = {(int)(ms / 1000), (int)fraction};
        return put(addr, pair, sizeof pair);
    }
    word pair[2] = {ms / 1000, fraction};
    return put(addr, pair, sizeof pair);
}

/* Copy and validate all user arguments before the scheduler may change
   the active address space. Relative durations round past a partial tick. */
static long delay_ms(int id, int absolute, word request, enum time_format format, word *delay)
{
    long ts[2];
    if (format == TS32) {
        int old[2];
        if (!user_ok(request, sizeof old)) return -EFAULT;
        memcpy(old, (const void *)request, sizeof old);
        ts[0] = old[0];
        ts[1] = old[1];
    } else {
        if (!user_ok(request, sizeof ts)) return -EFAULT;
        memcpy(ts, (const void *)request, sizeof ts);
        /* i386 time64 uses a 64-bit time_t, a 32-bit long and four pad bytes. */
        if (format == TS64_I386) ts[1] = (unsigned)ts[1];
    }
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

static long sleep_until(int id, unsigned flags, word request, enum time_format format)
{
    if (id != 0 && id != 1 && id != 7) return -EINVAL;
    if (flags & ~1u) return -EINVAL; /* TIMER_ABSTIME */
    word delay;
    long err = delay_ms(id, flags, request, format, &delay);
    if (err || !delay) return err;
    ++current.self.switches;
    return task_sleep(delay);
}

#ifdef NATIVE_DESKTOP
/* The existing scheduler completes a sleep with 0. No remainder is written
   on success. A caught-signal path would also need i386 signal frames. */
long runtime_clock32(unsigned nr, word a, word b, word c)
{
    switch (nr) {
    case 13: { /* time */
        word ms;
        if (read_clock(0, &ms)) return -EIO;
        int seconds = (int)(ms / 1000);
        if (a && put(a, &seconds, sizeof seconds)) return -EFAULT;
        return seconds;
    }
    case 78: { /* gettimeofday */
        long rc = a ? clock_value(0, a, 0, TV32) : 0;
        const int utc[2] = {0, 0};
        if (rc || !b) return rc;
        return put(b, utc, sizeof utc);
    }
    case 162: return sleep_until(1, 0, a, TS32);
    case 265: case 266: return clock_value((int)a, b, nr == 266, TS32);
    case 267: case 407:
        return sleep_until((int)a, (unsigned)b, c, nr == 267 ? TS32 : TS64_I386);
    default: return -ENOSYS;
    }
}
#endif

/* Private keys combine the process slot and virtual address. Shared memfd
   aliases rendezvous on the same backing word across address spaces. */
static word futex_key(word addr, int private)
{
#ifdef NATIVE_DESKTOP
    if (!private && maps.wide_aliases) {
        volatile word *p = leaf(addr);
        word entry = p ? *p : 0;
        if (wide_alias(entry) && !(entry & WIDE_PRIVATE)) {
            word frame = entry & PHYSICAL;
            int id = vfs_shm_page_owner(frame);
            if (id >= 0) return vfs_shm_key(id, frame + addr % PAGE);
        }
    }
    if (!private && maps.fixed.physical && addr >= FIXED_DATA && addr - FIXED_DATA <= PAGE - 4)
        return vfs_shm_key(maps.fixed.id, maps.fixed.physical + (addr - FIXED_DATA));
#endif
    const struct mapping *m = private ? NULL : shared_range(addr, 4);
    if (m) {
        word physical = m->physical + (addr - shm_user_base(m - maps.shared));
#ifdef NATIVE_DESKTOP
        return vfs_shm_key(m->id, physical);
#else
        return physical;
#endif
    }
    /* Slot tags must not collide with 64-bit mmap addresses. */
    return (1UL << 63) | ((word)VM_SLOT << 48) | addr;
}

#ifdef NATIVE_DESKTOP
struct robust_head32 { uint32_t first; int32_t offset; uint32_t pending; };
_Static_assert(sizeof(struct robust_head32) == 12, "i386 robust_list_head");

long runtime_robust32(unsigned nr, word a, word b, word c)
{
    const uint32_t size = sizeof(struct robust_head32);
    if (nr == 311) {
        if (b != size) return -EINVAL;
        /* Registration saves an address. The list is owned by userspace
           and can move or disappear before the thread actually exits. */
        local.robust32 = a;
        return 0;
    }
    if (nr != 312) return -ENOSYS;
    const struct thread_state *t = &local;
    if (a) {
        unsigned i = 0;
        int tid = process_global_pid((int)a);
        while (i < RUNTIME_SLOTS && threads[i].tid != tid) ++i;
        if (i == RUNTIME_SLOTS) return -ESRCH;
        t = &threads[i];
        /* No cross-process ptrace permission model. */
        if (t->owner != active) return -EPERM;
    }
    if (put(c, &size, sizeof size)) return -EFAULT;
    return put(b, &t->robust32, sizeof t->robust32);
}

struct robust_head64 { word first; long offset; word pending; };
_Static_assert(sizeof(struct robust_head64) == 24, "amd64 robust_list_head");

static long robust64(unsigned nr, word tid_or_head, word b, word c)
{
    const word size = sizeof(struct robust_head64);
    if (nr == 273) {
        if (b != size) return -EINVAL;
        local.robust64 = tid_or_head;
        return 0;
    }
    const struct thread_state *t = &local;
    int tid = process_global_pid((int)tid_or_head);
    if (tid) {
        unsigned i = 0;
        while (i < RUNTIME_SLOTS && threads[i].tid != tid) ++i;
        if (i == RUNTIME_SLOTS) return -ESRCH;
        t = &threads[i];
        if (t->owner != active) return -EPERM;
    }
    if (put(c, &size, sizeof size)) return -EFAULT;
    return put(b, &t->robust64, sizeof t->robust64);
}

/* Cleanup is best effort. Never allocate a demand page on a fatal exit
   or after exec's memory preflight. Exclude devices, kernel aliases,
   unmapped pages and read-only locks even though CR0.WP is clear. */
static int robust_range(word addr, word bytes, int write)
{
    word end = wide_address(addr) ? FAR_END : SHM_TOP;
    if (!addr || addr >= end || bytes > end - addr) return 0;
    if (addr >= SHM_USER && !sparse(addr) && !wide_address(addr)) {
        const struct mapping *m = shared_range(addr, bytes);
        return m && (m->prot & (write ? WRITE : READ | WRITE));
    }
    const word need = write ? 7 : 5; /* present, user and optionally writable */
    for (word p = addr & ~(word)(PAGE - 1); p < addr + bytes; p += PAGE) {
        volatile word *entry = leaf(p);
        if (!entry || (*entry & need) != need) return 0;
    }
    return 1;
}

static void owner_died(word node, long offset, unsigned tid, int pending, word limit)
{
    const uint32_t waiters = 0x80000000u, died = 0x40000000u, id = 0x3fffffffu;
    /* Userspace owns both operands, including negative offsets and LONG_MIN. */
    word at = node + (word)offset;
    if (!node || (offset < 0 ? at > node : at < node) ||
        at > limit - 3 || (at & 3) || !robust_range(at, sizeof(uint32_t), 1)) return;
    uint32_t *lock = (uint32_t *)at;
    uint32_t value = __atomic_load_n(lock, __ATOMIC_RELAXED);
    if ((value & id) == tid) {
        uint32_t replace = (value & waiters) | died;
        if (!__atomic_compare_exchange_n(lock, &value, replace, 0,
                                         __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
        if (!(value & waiters)) return;
    } else if (!pending || (value & id)) return;
    /* Also finish a pending unlock that cleared the TID but had not yet
       notified its waiter. Wake by physical key for shared memfds. */
    task_futex_wake(futex_key(at, 0), ~0u, 1);
}

static void robust_exit32(struct thread_state *t)
{
    uint32_t addr = t->robust32;
    t->robust32 = 0;
    struct robust_head32 head;
    if (!addr || !t->tid || !robust_range(addr, sizeof head, 0)) return;
    memcpy(&head, (const void *)(word)addr, sizeof head);
    uint32_t link = head.first;
    /* Linux limits the walk to 2048 entries. The low bit tags a PI
       mutex, which must never be treated as an ordinary futex here. */
    for (unsigned i = 0; i < 2048; ++i) {
        uint32_t node = link & ~1u;
        uint32_t next;
        if (!node || node == addr || !robust_range(node, sizeof next, 0)) break;
        memcpy(&next, (const void *)(word)node, sizeof next);
        if (!(link & 1) && node != (head.pending & ~1u))
            owner_died(node, head.offset, process_pid_for(t->owner, t->tid), 0, UINT32_MAX);
        if ((next & ~1u) == node) break;
        link = next;
    }
    if (head.pending && !(head.pending & 1) && head.pending != addr)
        owner_died(head.pending, head.offset, process_pid_for(t->owner, t->tid), 1, UINT32_MAX);
}

/* Linux robust futex ABI, kernel/futex/core.c. Handle a death in the
   middle of lock/unlock once, even if the entry is also in the list. */
static void robust_exit(struct thread_state *t)
{
    if (t->robust32) robust_exit32(t);
    word addr = t->robust64;
    t->robust64 = 0;
    struct robust_head64 head;
    if (!addr || !t->tid || !robust_range(addr, sizeof head, 0)) return;
    memcpy(&head, (const void *)addr, sizeof head);
    word link = head.first;
    for (unsigned i = 0; i < 2048; ++i) {
        word node = link & ~1UL, next;
        if (!node || node == addr || !robust_range(node, sizeof next, 0)) break;
        memcpy(&next, (const void *)node, sizeof next);
        if (!(link & 1) && node != (head.pending & ~1UL))
            owner_died(node, head.offset, process_pid_for(t->owner, t->tid), 0, ~0UL);
        if ((next & ~1UL) == node) break;
        link = next;
    }
    if (head.pending && !(head.pending & 1) && head.pending != addr)
        owner_died(head.pending, head.offset, process_pid_for(t->owner, t->tid), 1, ~0UL);
}
#endif

/* The legacy futex ABI tests the limit after waking its first match,
   including when a caller passes zero for either count. */
static long wake_key(word key, unsigned mask, int count)
{
    return task_futex_wake(key, mask, count > 0 ? (unsigned)count : 1);
}

static int signed12(unsigned bits)
{
    return (int)((bits & 0xfffu) ^ 0x800u) - 0x800;
}

/* Linux FUTEX_WAKE_OP: update the second word and compare its OLD signed
   value. Neither wake can schedule a task in the middle of this syscall. */
static long wake_op(word key, int first_count, int second_count,
                    word addr2, unsigned code, int private)
{
    if (addr2 & 3) return -EINVAL;
    if (!user_writable(addr2, sizeof(unsigned))) return -EFAULT;
    unsigned *p = (unsigned *)addr2;
    unsigned arg = (unsigned)signed12(code >> 12);
    if (code & (1u << 31)) arg = 1u << (arg & 31);
    int before;
    switch ((code >> 28) & 7) {
    case 0: before = __atomic_exchange_n(p, arg, __ATOMIC_SEQ_CST); break;
    case 1: before = __atomic_fetch_add(p, arg, __ATOMIC_SEQ_CST); break;
    case 2: before = __atomic_fetch_or(p, arg, __ATOMIC_SEQ_CST); break;
    case 3: before = __atomic_fetch_and(p, ~arg, __ATOMIC_SEQ_CST); break;
    case 4: before = __atomic_fetch_xor(p, arg, __ATOMIC_SEQ_CST); break;
    default: return -ENOSYS;
    }
    int compare = signed12(code), match;
    switch ((code >> 24) & 15) {
    case 0: match = before == compare; break;
    case 1: match = before != compare; break;
    case 2: match = before < compare; break;
    case 3: match = before <= compare; break;
    case 4: match = before > compare; break;
    case 5: match = before >= compare; break;
    default: return -ENOSYS;
    }
    long n = wake_key(key, ~0u, first_count);
    if (match) n += wake_key(futex_key(addr2, private), ~0u, second_count);
    return n;
}

static long futex(word addr, unsigned op, unsigned val, word timeout, word addr2,
                  unsigned mask, enum time_format format)
{
    enum { WAIT = 0, WAKE = 1, WAKE_OP = 5, WAIT_BITSET = 9, WAKE_BITSET = 10,
           PRIVATE = 128, REALTIME = 256 };
    unsigned cmd = op & ~(PRIVATE | REALTIME);
    if (cmd != WAIT && cmd != WAKE && cmd != WAKE_OP &&
        cmd != WAIT_BITSET && cmd != WAKE_BITSET)
        return -ENOSYS;
    if ((op & REALTIME) && cmd != WAIT_BITSET) return -ENOSYS;
    if (cmd == WAIT || cmd == WAKE) mask = ~0u;
    if ((cmd != WAKE_OP && !mask) || (addr & 3)) return -EINVAL;
    if (!user_ok(addr, 4)) return -EFAULT;

    word key = futex_key(addr, op & PRIVATE);
    if (cmd == WAKE_OP)
        return wake_op(key, (int)val, (int)timeout, addr2, mask, op & PRIVATE);
    if (cmd == WAKE || cmd == WAKE_BITSET) return wake_key(key, mask, (int)val);
    if (*(const volatile unsigned *)addr != val) return -EAGAIN;
    word delay = ~0UL;
    if (timeout) {
        long err = delay_ms((op & REALTIME) ? 0 : 1, cmd == WAIT_BITSET, timeout, format, &delay);
        if (err) return err;
        if (!delay) return -110; /* ETIMEDOUT */
    }
    ++current.self.switches;
    return task_futex_wait(key, mask, delay);
}

#ifdef NATIVE_DESKTOP
/* i386 futex(240) reads an eight-byte timeout, futex_time64(422)
 * reads a padded sixteen-byte one. For WAKE_OP 'd' is a count. */
long runtime_futex32(unsigned nr, word a, word b, word c, word d, word e, word f)
{
    return futex(a, b, c, d, e, f, nr == 240 ? TS32 : TS64_I386);
}
#endif

static unsigned sys_tasks(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i)
        if (threads[i].tid && process_local_pid(threads[i].tid)) ++n;
    return n;
}

#ifdef NATIVE_DESKTOP
/* Only frames in the allocator can satisfy a private mmap. Keep the
   disjoint memfd/SysV pool out of both totals, even when it is idle. */
void runtime_memory(word *total, word *free_bytes)
{
    *total = total_frames * PAGE;
    *free_bytes = available * PAGE;
}

/* Linux v6.12 kernel/sys.c, compat_sysinfo and COMPAT_SYSCALL_DEFINE1(sysinfo)
   Copyright (C) 1991, 1992 Linus Torvalds, GPL-2.0. Adapted to an allocator
   with 4 KiB frames, byte counters and no swap or HIGHMEM zones. */
struct compat_sysinfo {
    int32_t uptime;
    uint32_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint32_t totalhigh, freehigh, mem_unit;
    char _f[20 - 2 * sizeof(uint32_t) - sizeof(int)];
};
_Static_assert(sizeof(struct compat_sysinfo) == 64 &&
               offsetof(struct compat_sysinfo, mem_unit) == 52, "i386 sysinfo");

long runtime_sysinfo32(word addr)
{
    word total, free_bytes;
    runtime_memory(&total, &free_bytes);
    struct compat_sysinfo info = {0};
    info.uptime = uptime_ms() / 1000;
    info.procs = sys_tasks();
    /* Linux keeps byte units if possible, otherwise scales all fields
       together. A 32-bit task must not see an 8 GiB guest wrap at 4 GiB. */
    info.mem_unit = total > UINT32_MAX ? PAGE : 1;
    info.totalram = total / info.mem_unit;
    info.freeram = free_bytes / info.mem_unit;
    info.sharedram = vfs_shm_used_bytes() / info.mem_unit;
    return put(addr, &info, sizeof info);
}
#endif

static long sys_info(word addr)
{
    /* Offsets in x86-64 struct sysinfo, including the two alignment gaps. */
    word info[14] = {0};
    info[0] = uptime_ms() / 1000;
#ifdef NATIVE_DESKTOP
    runtime_memory(&info[4], &info[5]);
    info[6] = vfs_shm_used_bytes();
#else
    info[4] = LAST - FIRST;
    info[5] = MAP_START - maps.heap;
    for (word i = (MAP_START - FIRST) / PAGE; i < (MAP_END - FIRST) / PAGE; ++i)
        if (!current.pages[i]) info[5] += PAGE;
#endif
    info[10] = sys_tasks();
    info[13] = 1;
    return put(addr, info, sizeof info);
}

static long random_bytes(word addr, word count, word flags)
{
    /* GRND_INSECURE permits an early result, but never changes our source.
       Linux disallows combining this hint with GRND_RANDOM. */
    if ((flags & ~7UL) || (flags & 6) == 6) return -EINVAL;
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
    /* PID 1 starts in the bootstrap group (0) and calls setsid(). exec
       preserves group, session, umask and signal mask. Discard old user
       handler addresses, keeping only ignored dispositions (SIG_IGN). */
    if (!initialized) {
        /* First use, also on a warm reboot: GRUB scratch and old images
           cannot leak to a new task. Unused slots consume no boot time. */
#ifdef NATIVE_DESKTOP
        nx = (msr(0xc0000080u) & (1u << 11)) ? 1UL << 63 : 0;
        vm_refs[VM_SLOT] = 1;
        clear_bytes((word)ptes, sizeof(low_ptes));
        clear_bytes(IMAGE_INDEX, sizeof(struct image_hints));
        extend_memory();
        char digits[24];
        unsigned n = sizeof digits;
        word mib = total_frames * PAGE >> 20;
        do {
            digits[--n] = '0' + mib % 10;
            mib /= 10;
        } while (mib);
        console_write("Native memory pool: ");
        while (n < sizeof digits) console_putc(digits[n++]);
        console_write(" MiB\n");
#else
        clear_bytes(backing(0), LAST - FIRST);
#endif
        current.pid = process_id();
        local.tid = current.pid;
        current.umask = 0022;
        timer_start = net_millis();
        wall_origin = rtc() * 1000;
        initialized = 1;
        runtime_cpu_resume();
    } else {
#ifdef NATIVE_DESKTOP
        /* Native ELF, i386, sealed descriptors and built-in applets all
           reach this point only after successful image and argument checks.
           A failed exec must leave every worker and its pending calls live. */
        process_exec_commit();
        robust_exit(&local);
#endif
        record_peak(private_pages());
    }
    for (unsigned i = 0; i < 64; ++i) {
        word ignored = current.actions[i].handler == 1;
        current.actions[i] = (struct action){ .handler = ignored };
    }
#ifdef NATIVE_DESKTOP
    if (vm_refs[VM_SLOT] > 1) {
        /* Exec was preflighted by runtime_exec_room and cannot be preempted.
           Two process leaders share the old VM, so a spare slot exists.
           No old table, shared mapping or framebuffer reference is ours
           to release. New low tables may still contain bootloader data. */
        unsigned next = free_vm();
        if (next == RUNTIME_SLOTS) {
            /* An internal refcount error must never index past the tables. */
            console_write("Invalid address-space reference count.\n");
            machine_halt();
        }
        --vm_refs[VM_SLOT];
        current.vm = next;
        vm_refs[next] = 1;
        maps = (struct vm_state){ .hint = HIGH };
        clear_bytes((word)ptes, sizeof(low_ptes));
    } else {
        runtime_unmap_shared();
        release_private();
    }
    /* A successful exec clears the i386 TLS descriptors and layout
       only after a vfork child has detached from the old VM. */
    compat_reset();
    maps.compat = maps.direct_loader = 0;
    maps.dumpable = 1;
    maps.heap32_start = 0;
    /* Blocked signals survive exec, unlike caught dispositions. */
    if (!(local.mask & CHLD_BIT)) current.pending.signo = 0;
    local.cancels = 0;
    saved_signals[running].stack = 0;
    local.alt = (struct altstack){0};
#ifdef NATIVE_DIAGNOSTICS
    memset(maps.moz, 0, sizeof maps.moz);
    maps.shared_full = 0;
    text_generation[VM_SLOT] = ++next_generation_id;
    memset(originals[VM_SLOT], 0, sizeof originals[VM_SLOT]);
#endif
#else
    runtime_unmap_shared();
    memset(current.pages, 0, sizeof current.pages);
#endif
    maps.heap = HEAP;
    local.fs = local.gs = local.clear_tid = 0;
    set_base(FS_BASE, 0);
    set_base(GS_BASE, 0);
    nx = (msr(0xc0000080u) & (1u << 11)) ? 1UL << 63 : 0;
    for (word i = 0; i < PAGES; ++i) {
        word addr = FIRST + i * PAGE;
#ifdef NATIVE_DESKTOP
        if (addr < MAP_START || addr >= MAP_END)
            ptes[i] = META(ALLOCATED | READ | WRITE | EXEC);
#else
        if (addr < MAP_START || addr >= MAP_END)
            current.pages[i] = ALLOCATED | READ | WRITE | EXEC;
        update(i, ptes[i]);
#endif
    }
    install_space();
}

#ifdef NATIVE_DESKTOP
/* glibc's pthread_getattr_np uses /proc/self/maps for the initial
   thread. Include reserved pages even before their first demand fault. */
int runtime_stack_map(word *start, word *end)
{
    word p = *start < MAP_END ? MAP_END : *start;
    if (p % PAGE) return -1;
    while (p < LAST) {
        unsigned mode = MODE(ptes[(p - FIRST) / PAGE]);
        if (mode & ALLOCATED) {
            unsigned access = mode & (READ | WRITE | EXEC);
            *start = p;
            do {
                p += PAGE;
            } while (p < LAST && (MODE(ptes[(p - FIRST) / PAGE]) &
                     (ALLOCATED | READ | WRITE | EXEC)) == (ALLOCATED | access));
            *end = p;
            return (int)access;
        }
        p += PAGE;
    }
    return -1;
}

/* i386 ET_EXECs commonly start at 0x08048000 in the low mmap
   arena. Reserve low pages lazily as RW for loading, including the 16 MiB
   non-executable stack. The loader seals all image pages and denies the
   gaps before iretq. No old mapping survives runtime_init. */
void runtime_init32(void)
{
    _Static_assert(ELF32_STACK_BOTTOM == MAP_END, "i386 user stack");
    runtime_init();
    maps.loading32 = 1;
    for (word i = 0; i < PAGES; ++i)
        ptes[i] = META(ALLOCATED | READ | WRITE);
    flush();
}

/* Called after the loader has installed the final segment protections.
   A PROT_NONE gap in the new image contains no data. Return these unused
   PTEs to the free-run search without touching the actual load segments. */
void runtime_finish32(word heap_start, int direct_loader)
{
    _Static_assert(FIRST <= ELF32_MAP_LOW && ELF32_MAP_LOW < ELF32_LD_LOW &&
                   ELF32_LD_LOW < ELF32_LD_END && ELF32_LD_END <= ELF32_APP_LOW &&
                   ELF32_APP_LOW < ELF32_APP_END && ELF32_APP_END < ELF32_HEAP_END &&
                   ELF32_HEAP_END < ELF32_STACK_BOTTOM, "i386 layout");
    for (word i = 0; i < (ELF32_STACK_BOTTOM - FIRST) / PAGE; ++i)
        if (ptes[i] == META(ALLOCATED)) ptes[i] = 0;
    maps.compat = 1;
    maps.direct_loader = direct_loader;
    maps.heap = maps.heap32_start = heap_start;
    maps.loading32 = 0;
    maps.private_data = writable_bytes(ELF32_MAP_LOW, ELF32_LD_LOW - ELF32_MAP_LOW);
    if (direct_loader)
        maps.private_data += writable_bytes(ELF32_APP_LOW, ELF32_APP_END - ELF32_APP_LOW);
    flush();
}

static word compat_brk(word requested)
{
    if (!maps.heap32_start || requested < maps.heap32_start ||
        requested > ELF32_HEAP_END || !heap_room(maps.heap32_start, requested)) return maps.heap;
    word old = (maps.heap + PAGE - 1) & ~(word)(PAGE - 1);
    word end = (requested + PAGE - 1) & ~(word)(PAGE - 1);
    /* Heap pages are disjoint from both placement ranges. Reject any
       unexpected overlap before making a single change. */
    for (word a = old; a < end; a += PAGE)
        if (*leaf(a)) return maps.heap;
    for (word a = old; a < end; a += PAGE)
        *leaf(a) = META(ALLOCATED | READ | WRITE | ANONYMOUS);
    if (end < old) record_peak(maps.resident);
    for (word a = end; a < old; a += PAGE) {
        volatile word *p = leaf(a);
        word frame = *p & PHYSICAL;
        if (frame) {
            give_frame(frame);
            --maps.resident;
        }
        *p = 0;
    }
    if (old != end) flush();
    maps.heap = requested;
    return requested;
}

/* The first touch of each anonymous page supplies clean memory. */
void runtime_user_zeroed(void) {}
void runtime_clear_user(void) {}
#else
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

#endif

int runtime_fork(unsigned slot, int child_pid, word clear_tid, int share_vm)
{
    if (slot == active || slot >= RUNTIME_SLOTS || spaces[slot].state.pid || child_pid <= 0 ||
        process_state(child_pid)) return -EAGAIN;
#ifdef NATIVE_DESKTOP
    unsigned target = share_vm ? VM_SLOT : free_vm();
    if (target == RUNTIME_SLOTS ||
        (!share_vm && maps.resident + maps.tables > available)) return -ENOMEM;
#else
    if (share_vm) return -EINVAL;
    unsigned target = slot;
#endif
    if (!share_vm && maps.fb_length && display_acquire() < 0) return -EIO;

    struct runtime *proc = &spaces[slot].state;
    *proc = current;
    proc->pid = child_pid;
    proc->children = (struct usage){0};
    proc->self = (struct usage){0};
#ifdef NATIVE_DESKTOP
    proc->vm = target;
    ++vm_refs[target];
    proc->pending.signo = 0;
    proc->signals = (struct signal_queue){0};
    /* A fork issued inside a handler can return through the same restorer
       in each independent copy. A new pthread has no such frame. */
    saved_signals[slot] = saved_signals[running];
#endif
    threads[slot] = (struct thread_state){
        .fs = msr(FS_BASE), .gs = msr(GS_BASE), .mask = local.mask,
#ifdef NATIVE_DESKTOP
        .alt = local.alt, /* fork and vfork inherit it, pthreads start disabled */
#endif
        .owner = slot, .tid = child_pid, .clear_tid = clear_tid
    };
    if (share_vm) return 0;
    struct space *child = &spaces[target];
    const struct space *parent = &spaces[VM_SLOT];
    child->memory = maps;
#if defined(NATIVE_DESKTOP) && defined(NATIVE_DIAGNOSTICS)
    child->memory.shared_full = 0;
    text_generation[target] = ++next_generation_id;
    originals[target][0] = (struct text_origin){text_generation[VM_SLOT], recent_text};
    memcpy(&originals[target][1], originals[VM_SLOT],
           (TEXT_ANCESTORS - 1) * sizeof(struct text_origin));
#endif
    if (maps.fb_length) memcpy(child->pixels, parent->pixels, sizeof child->pixels);
    for (unsigned i = 0; i < SHM_SLOTS; ++i) {
        if (!maps.shared[i].length) continue;
        vfs_shm_ref(maps.shared[i].id);
#ifdef NATIVE_DESKTOP
        if (!maps.shared[i].readonly) vfs_home_writer_ref(maps.shared[i].id);
        for (unsigned t = 0; t < shm_leaf_count(maps.shared[i].length); ++t) {
            unsigned k = i * SHM_TABLES + t;
            word table = parent->shared[k] & PHYSICAL;
            word frame = take_frame();
            copy_bytes(frame_alias(frame), frame_alias(table), PAGE);
            child->shared[k] = frame | 7;
        }
#else
        memcpy(child->shared[i], parent->shared[i], sizeof child->shared[i]);
#endif
    }

#ifdef NATIVE_DESKTOP
    if (maps.fixed.physical) vfs_shm_ref(maps.fixed.id);
    word retained = copy_private(target);
#ifdef NATIVE_DIAGNOSTICS
    if (retained) {
        extern void process_vm_shared(unsigned, unsigned);
        process_vm_shared(child_pid, retained >> 4); /* complete 64 KiB units */
    }
#else
    (void)retained;
#endif
    word copied = maps.resident; /* logical resident set, including shared pages */
#else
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
#endif
    record_peak(copied);
    proc->self.peak_pages = copied;
    return 0;
}

void runtime_clone_thread(unsigned slot, int tid, word tls, word clear_tid)
{
    /* clone() has already validated the TLS pointer, TID and stack. */
#ifdef NATIVE_DESKTOP
    saved_signals[slot].stack = 0;
#endif
    threads[slot] = (struct thread_state){
        .fs = tls == ~0UL ? msr(FS_BASE) : tls, .gs = msr(GS_BASE),
        .mask = local.mask, .owner = active, .tid = tid, .clear_tid = clear_tid
    };
}

void runtime_thread_exit(void)
{
    if (cpu_slot == running) runtime_cpu_pause();
#ifdef NATIVE_DESKTOP
    robust_exit(&local);
#endif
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
    if (cpu_slot < RUNTIME_SLOTS && threads[cpu_slot].owner == active) runtime_cpu_pause();
    if (parent_slot < RUNTIME_SLOTS && parent_slot != active) {
        struct runtime *parent = &spaces[parent_slot].state;
        if (parent->pid) {
            record_peak(private_pages());
            merge_usage(&parent->children, &current.self);
            merge_usage(&parent->children, &current.children);
        }
    }
#ifdef NATIVE_DESKTOP
    current.signals = (struct signal_queue){0};
    current.pending.signo = 0;
    /* The whole group still has one installed VM at this point. */
    for (unsigned i = 0; i < RUNTIME_SLOTS; ++i)
        if (threads[i].owner == active && (threads[i].robust32 || threads[i].robust64))
            robust_exit(&threads[i]);
    if (!--vm_refs[VM_SLOT]) {
        runtime_unmap_shared();
        release_private();
    }
#else
    runtime_unmap_shared();
#endif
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
#ifdef NATIVE_DESKTOP
        if (maps.compat && (c & WRITE) && (c & EXEC)) return -13;
        if ((d & (MAP_SHARED | MAP_ANONYMOUS)) == (MAP_SHARED | MAP_ANONYMOUS))
            return map_shared(b, c, d, (int)e, f);
        if (a == FIXED_DATA && (d & MAP_FIXED) && (d & MAP_SHARED))
            return map_fixed_data(b, c, d, (int)e, f);
        if (!maps.compat && (d & (MAP_FIXED | MAP_FIXED_NOREPLACE)) &&
            (d & MAP_SHARED) && !vfs_is_package((int)e))
            return fixed_shared(a, b, c, d, (int)e, f);
#endif
        if ((d & 1) && !(d & MAP_ANONYMOUS) && !vfs_is_package((int)e))
            return map_shared(b, c, d, (int)e, f);
#if defined(NATIVE_DIAGNOSTICS) && defined(NATIVE_DESKTOP)
        {
            long mapped = map_private(a, b, c, d, (int)e, f);
            if (mapped >= 0 && (c & EXEC) && !(d & MAP_ANONYMOUS))
                diagnostic_text(mapped, b, (int)e);
            return mapped;
        }
#else
        return map_private(a, b, c, d, (int)e, f);
#endif
    case 25:
#ifdef NATIVE_DESKTOP
        if (shm_slot(a) >= SHM_SLOTS) return remap_private(a, b, c, d);
#endif
        return remap_shm(a, b, c, d);
#ifdef NATIVE_DESKTOP
    case 26: { /* msync, synchronous writeback also satisfies MS_ASYNC */
        if (a % PAGE || (c & ~7UL) || (c & 5) == 5) return -EINVAL;
        if (!b) return 0;
        if (b > ~(word)0 - (PAGE - 1) || a > ~(word)0 - b) return -ENOMEM;
        word i = shm_covering_slot(a);
        if (i >= SHM_SLOTS)
            return user_access(a, b, READ | WRITE | EXEC) ? 0 : -ENOMEM;
        const struct mapping *m = &maps.shared[i];
        word off = a - shm_user_base(i), mapped = (m->length + PAGE - 1) & ~(word)(PAGE - 1);
        if (off >= mapped || b > mapped - off) return -ENOMEM;
        return vfs_home_flush(m->id);
    }
    case 27: return page_residency(a, b, c);
    case 28: return advise(a, b, c);
#endif
    case 10:
#ifdef NATIVE_DESKTOP
        if (maps.compat && (c & WRITE) && (c & EXEC)) return -13;
        if (wide_address(a)) {
            if (c & ~7UL) return -EINVAL;
            return wide_change(a, b, WIDE_PROTECT, META(FAR_MODE | c));
        }
        if (a >= HIGH && a < TOP) return change_pages(a, b, c, 0);
#endif
        if (a >= SHM_USER) return change_shm(a, b, c, 0);
        return change_pages(a, b, c, 0);
#ifdef NATIVE_DESKTOP
    case 67: { /* shmdt */
        word i = shm_slot(a);
        if (i >= SHM_SLOTS || a % WINDOW) return -EINVAL;
        const struct mapping *m = &maps.shared[i];
        if (!m->length || !vfs_is_segment(m->id)) return -EINVAL;
        return change_shm(a, m->length, 0, 1);
    }
#endif
    case 11:
#ifdef NATIVE_DESKTOP
        if (wide_address(a)) {
            record_peak(maps.resident);
            return wide_change(a, b, WIDE_SET, 0);
        }
        if (a >= HIGH && a < TOP) return change_pages(a, b, 0, 1);
#endif
        if (a == FB_USER && maps.fb_length) {
            if (b != maps.fb_length &&
                b != ((maps.fb_length + PAGE - 1) & ~(word)(PAGE - 1))) return -EINVAL;
            runtime_unmap_fb();
            return 0;
        }
        if (a >= SHM_USER) return change_shm(a, b, 0, 1);
        return change_pages(a, b, 0, 1);
    case 12: /* brk returns the unchanged break on failure */
#ifdef NATIVE_DESKTOP
        if (maps.compat) return compat_brk(a);
        if (a >= HEAP && a <= MAP_START && !heap_room(HEAP, a)) return maps.heap;
#endif
        if (a >= HEAP && a <= MAP_START) {
            if (a > maps.heap) {
#ifdef NATIVE_DESKTOP
                heap_clear(maps.heap, a - maps.heap);
#else
                clear_bytes(maps.heap, a - maps.heap);
#endif
            }
            maps.heap = a;
        }
        return maps.heap;
    case 13: return signal_action(a, b, c, d);
    case 14: return signal_mask(a, b, c, d);
    case 35: return sleep_until(1, 0, a, TS64); /* nanosleep */
    case 39: return process_local_pid(pid);
    case 186: return process_local_pid(local.tid);
    case 62: /* kill */
        if (b > 64) return -EINVAL;
        if ((int)a > 0 && !process_state(process_global_pid((int)a))) return -ESRCH;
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
        return a ? clock_value(0, a, 0, TV64) : 0;
    case 97: return limits(0, a, 0, b);
    case 98: /* rusage memory counters cover the whole address space */
        if ((int)a == -1) return put_usage(b, &current.children);
        if ((int)a != 0 && (int)a != 1) return -EINVAL;
        record_peak(private_pages());
        return put_usage(b, &current.self);
    case 99: return sys_info(a);
    case 102: case 107: return process_map_id(process_uid(), 0);
    case 104: case 108: return process_map_id(process_uid(), 1);
#ifdef NATIVE_DESKTOP
    case 105: case 106: /* setuid, setgid */
        return process_id_matches((unsigned)a, nr == 106) ? 0 : -EPERM;
    case 113: case 114: case 117: case 119: { /* setre* and setres* */
        int group = nr == 114 || nr == 119;
        if (((int)a != -1 && !process_id_matches(a, group)) ||
            ((int)b != -1 && !process_id_matches(b, group)) ||
            (nr >= 117 && (int)c != -1 && !process_id_matches(c, group))) return -EPERM;
        return 0;
    }
    case 116: return process_uid() || a ? -EPERM : 0;
    case 122: case 123: return process_map_id(process_uid(), nr == 123);
#endif
    case 109: {
        int p = process_global_pid((int)a), g = process_global_pid((int)b);
        if (p < 0 || g < 0) return (int)b < 0 ? -EINVAL : -ESRCH;
        return set_group(p, g);
    }
    case 110: return process_parent_id();
    case 111: return process_local_pid(runtime_pgid());
    case 112: /* setsid */
        if (group_exists(pid, 0)) return -EPERM;
        current.sid = current.pgid = pid;
        return process_local_pid(pid);
    case 115: return (int)a < 0 ? -EINVAL : 0; /* no supplementary groups */
    case 118: case 120: { /* getresuid/getresgid */
        unsigned id = process_map_id(process_uid(), nr == 120);
        if (put(a, &id, 4) || put(b, &id, 4)) return -EFAULT;
        return put(c, &id, 4);
    }
    case 121: case 124: { /* getpgid/getsid */
        const struct runtime *p = process_state(process_global_pid((int)a));
        if (!p) return -ESRCH;
        return process_local_pid(nr == 124 ? p->sid : p->pgid);
    }
    case 127: { /* rt_sigpending */
        word pending = 0;
#ifdef NATIVE_DESKTOP
        pending = local.mask & (local.signals.bits | current.signals.bits);
        if (current.pending.signo) pending |= local.mask & CHLD_BIT;
        if (local.cancels) pending |= local.mask & CANCEL_BIT;
#endif
        return b == 8 ? put(a, &pending, 8) : -EINVAL;
    }
    case 142: case 144: { /* sched_setparam / sched_setscheduler */
        /* Qt workers start with PTHREAD_EXPLICIT_SCHED. The only policy
         * available on this scheduler is SCHED_OTHER at priority zero. */
        int policy = nr == 144 ? (int)b : 0, priority;
        word addr = nr == 144 ? c : b;
        if ((int)a < 0 || !addr || policy < 0) return -EINVAL;
        if (!user_ok(addr, sizeof priority)) return -EFAULT;
        memcpy(&priority, (const void *)addr, sizeof priority);
        if (!process_state(process_global_pid((int)a))) return -ESRCH;
        if (policy == 1 || policy == 2)
            return priority >= 1 && priority <= 99 ? -EPERM : -EINVAL;
        if (priority != 0) return -EINVAL;
        if (policy == 3 || policy == 5) return -EPERM;
        return policy == 0 ? 0 : -EINVAL;
    }
    case 143: case 145: /* sched_getparam / sched_getscheduler */
        if ((int)a < 0) return -EINVAL;
        if (!process_state(process_global_pid((int)a))) return -ESRCH;
        return nr == 145 ? 0 : put(b, &id_zero, sizeof id_zero); /* SCHED_OTHER */
    case 146: case 147:
        if (a == 1 || a == 2) return nr == 146 ? 99 : 1;
        return !a || a == 3 || a == 5 ? 0 : -EINVAL;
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
    case 202: return futex(a, (unsigned)b, (unsigned)c, d, e, (unsigned)f, TS64);
    case 203: /* sched_setaffinity: CPU 0 is the only online CPU */
        if ((int)a < 0 || !b) return -EINVAL;
        if (!process_state(process_global_pid((int)a))) return -ESRCH;
        if (!user_ok(c, b < sizeof(word) ? b : sizeof(word))) return -EFAULT;
        return (*(const unsigned char *)c & 1) ? 0 : -EINVAL;
    case 204: { /* sched_getaffinity: raw syscall returns mask byte count */
        if (b < sizeof(word) || b % sizeof(word)) return -EINVAL;
        if (!process_state(process_global_pid((int)a))) return -ESRCH;
        word mask = 1;
        if (put(c, &mask, sizeof mask)) return -EFAULT;
        return sizeof mask;
    }
#ifdef NATIVE_DESKTOP
    case 273: case 274: return robust64(nr, a, b, c);
#endif
    case 218: /* set_tid_address */
        if (a && !user_writable(a, sizeof(int))) return -EFAULT;
        local.clear_tid = a;
        return process_local_pid(local.tid);
    case 228: case 229: return clock_value((int)a, b, nr == 229, TS64);
    case 230: return sleep_until((int)a, (unsigned)b, c, TS64); /* clock_nanosleep */
    case 302: return limits((int)a, b, c, d);
    case 309: /* getcpu: CPU 0, NUMA node 0, obsolete cache ignored */
        if (a && put(a, &id_zero, sizeof id_zero)) return -EFAULT;
        return b ? put(b, &id_zero, sizeof id_zero) : 0;
    case 318: return random_bytes(a, b, c);
    default: return -ENOSYS;
    }
}
