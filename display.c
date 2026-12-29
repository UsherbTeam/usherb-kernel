/* SPDX-License-Identifier: GPL-2.0-only */
/* Single-CPU standard VGA and VMware SVGA II. Leave the firmware's text mode alone
   until the first open and restore it when the last reference goes away. */
#include <stddef.h>
#include <stdint.h>
#include "display.h"
#ifdef NATIVE_DESKTOP
#include "arch.h"
#endif
#include "runtime.h"
#include "svga.h"
#include "rtl8139.h"  /* monotonic net_millis() also works without a NIC */

enum {
    PCI_ADDR = 0xcf8, PCI_DATA = 0xcfc,
    SEQ = 0x3c4, GFX = 0x3ce, CRTC = 0x3d4, MISC = 0x3cc,
    ATTR = 0x3c0, STATUS = 0x3da, VIDEO_ON = 0x20,
    DISPI = 0x1ce, DISPI_DATA = 0x1cf,
    ID = 0, XRES = 1, YRES = 2, BPP = 3, ENABLE = 4,
    PITCH = 6, VHEIGHT = 7, XOFF = 8, YOFF = 9, MEM_64K = 10,
    ON = 1, GET_CAPS = 2, LFB = 0x40, NO_CLEAR = 0x80,
    FIFO_WINDOW = 348 << 20, LARGE_PAGE = 2 << 20
};

_Static_assert(FB_BYTES <= LARGE_PAGE && FB_MAX_BYTES <= FB_WINDOW &&
               FB_KERNEL % LARGE_PAGE == 0 && FB_WINDOW % LARGE_PAGE == 0,
               "framebuffer layout exceeds the reserved VRAM window");
#ifdef NATIVE_DESKTOP
_Static_assert(FB_KERNEL % (1UL << 30) == 0 &&
               (FB_KERNEL >> 30) > NATIVE_DISK_ALIAS_GIB &&
               FB_KERNEL + FB_WINDOW <= (512UL << 30), "dedicated VRAM directory");
/* Like fifo_pt, this is in the cleared supervisor-only globals region.
   The directory and each 2 MiB VRAM page deny user access. */
static _Alignas(4096) uint64_t vram_directory[512];
#else
_Static_assert(FB_KERNEL + FB_WINDOW <= (2UL << 30), "legacy VRAM window");
#endif

static volatile uint32_t *const vram = (volatile uint32_t *)FB_KERNEL;
static volatile uint32_t *const fifo = (volatile uint32_t *)FIFO_WINDOW;
static _Alignas(4096) uint64_t fifo_pt[512];
static int vmware;
static unsigned long last_update;
static uintptr_t physical;
static unsigned references, mapped_bytes;
static int mode_width = FB_WIDTH, mode_height = FB_HEIGHT;
static int lost;
static struct {
    uint16_t dispi_index, mode[MEM_64K];
    uint8_t crt_index, seq_index, gfx_index, attr;
    uint8_t crt[25], seq[5], gfx[7];
    uint16_t cells[80 * 25];
    /* The QEMU VRAM BAR interleaves all four VGA planes, including the two font maps
       in plane 2. Saving only the 0xb8000 text cells would lose glyphs. */
    uint32_t planes[(256 * 1024) / sizeof(uint32_t)];
} text;

static inline uint8_t in8(uint16_t port) {
    uint8_t v;
    __asm__ volatile ("inb %1,%0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

static inline uint16_t in16(uint16_t port) {
    uint16_t v;
    __asm__ volatile ("inw %1,%0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

static inline uint32_t in32(uint16_t port) {
    uint32_t v;
    __asm__ volatile ("inl %1,%0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

static inline void out8(uint16_t port, uint8_t v) {
    __asm__ volatile ("outb %0,%1" :: "a"(v), "Nd"(port) : "memory");
}

static inline void out16(uint16_t port, uint16_t v) {
    __asm__ volatile ("outw %0,%1" :: "a"(v), "Nd"(port) : "memory");
}

static inline void out32(uint16_t port, uint32_t v) {
    __asm__ volatile ("outl %0,%1" :: "a"(v), "Nd"(port) : "memory");
}

static uint16_t get_mode(unsigned index) {
    out16(DISPI, index);
    return in16(DISPI_DATA);
}

static void set_mode(unsigned index, unsigned value) {
    out16(DISPI, index);
    out16(DISPI_DATA, value);
}

static uint8_t read_reg(uint16_t port, uint8_t index) {
    out8(port, index);
    return in8(port + 1);
}

static void write_reg(uint16_t port, uint8_t index, uint8_t value) {
    out8(port, index);
    out8(port + 1, value);
}

static uint32_t pci_read(unsigned fn, unsigned offset) {
    out32(PCI_ADDR, 0x80000000u | (fn << 8) | offset);
    return in32(PCI_DATA);
}

static uintptr_t find_vram(unsigned *video_bytes) {
    uint32_t previous = in32(PCI_ADDR), bar = 0;
    for (unsigned fn = 0; fn < 32 * 8; ++fn) {
        if (pci_read(fn, 0) != 0x11111234 || (pci_read(fn, 8) >> 16) != 0x0300)
            continue;
        if (pci_read(fn, 4) & 2) bar = pci_read(fn, 0x10);
        break;
    }
    out32(PCI_ADDR, previous);

    /* Primary VGA with an assigned 32-bit prefetchable BAR outside RAM.
       Read size via DISPI instead of disabling PCI memory decoding. */
    uintptr_t base = bar & ~15u;
    if ((bar & 15) != 8 || base < 0x80000000UL || (base & (LARGE_PAGE - 1)) ||
        base + LARGE_PAGE > 0xfec00000UL || !(in8(MISC) & 1)) return 0;
    uint16_t index = in16(DISPI);
    unsigned id = get_mode(ID);
    unsigned enable = get_mode(ENABLE);
    uintptr_t size = (uintptr_t)get_mode(MEM_64K) << 16;
    out16(DISPI, index);
    if (id < 0xb0c0 || id > 0xb0c5 || (enable & (ON | GET_CAPS))) return 0;
    if (size < LARGE_PAGE || (size & (size - 1)) || (base & (size - 1)) ||
        base + size > 0xfec00000UL) return 0;
    *video_bytes = size;
    return base;
}

/* The bootstrap's page tables live entirely in the kernel below 4 MiB. */
static uint64_t *table(uint64_t entry) {
    uintptr_t addr = entry & 0x000ffffffffff000UL;
    if (addr < (1 << 20) || addr >= (4 << 20)) return NULL;
    return (uint64_t *)addr;
}

#ifdef USHERB_SVGA3_EXPERIMENTAL
#include "svga3_map.inc"
#endif

int display_init(void) {
    if (physical) return 0;
    struct svga_info info = {0};
    uintptr_t base = find_vram(&info.vram_bytes);
    if (!base) {
        if (svga_probe(&info) < 0 || !(in8(MISC) & 1)) return -1;
        base = info.vram;
    }

    uintptr_t cr3;
    __asm__ volatile ("mov %%cr3,%0" : "=r"(cr3));
    uint64_t *pml4 = table(cr3);
    if (!pml4 || !(pml4[0] & 1)) return -1;
    uint64_t *pdpt = table(pml4[0]);
    if (!pdpt || (pdpt[0] & 0x81) != 1) return -1;
    uint64_t *dir = table(pdpt[0]);
#ifdef NATIVE_DESKTOP
    if (pdpt[FB_KERNEL >> 30]) return -1;
    uint64_t *video = vram_directory;
#else
    if ((pdpt[FB_KERNEL >> 30] & 0x87) != 7) return -1;
    uint64_t *video = table(pdpt[FB_KERNEL >> 30]);
#endif
    unsigned slot = (FB_KERNEL / LARGE_PAGE) & 511;
    unsigned pages = info.vram_bytes / LARGE_PAGE;
    if (pages > FB_WINDOW / LARGE_PAGE) pages = FB_WINDOW / LARGE_PAGE;
    if (!pages || !dir || !video || dir[FIFO_WINDOW / LARGE_PAGE] || slot + pages > 512)
        return -1;
    for (unsigned i = 0; i < pages; ++i)
        if (video[slot + i]) return -1;

    uint32_t efer;
    __asm__ volatile ("rdmsr" : "=a"(efer) : "c"(0xc0000080u) : "edx");
    uint64_t nx = (efer & (1u << 11)) ? 1ULL << 63 : 0;
    if (info.fifo_bytes) {
        /* Map just the reported FIFO pages after the last user shm window.
           Neither the directory entry nor any leaf grants user access. */
        if (info.fifo_bytes > LARGE_PAGE || (info.fifo_bytes & 4095)) return -1;
        for (unsigned i = 0; i < info.fifo_bytes / 4096; ++i)
            fifo_pt[i] = (info.fifo + 4096UL * i) | nx | 0x1b;
        dir[FIFO_WINDOW / LARGE_PAGE] = (uintptr_t)fifo_pt | 3;
        __asm__ volatile ("invlpg (%0)" :: "r"((uintptr_t)FIFO_WINDOW) : "memory");
#ifdef USHERB_SVGA3_EXPERIMENTAL
        if (!cb_mapping_ok(fifo, &dir[FIFO_WINDOW / LARGE_PAGE],
                           fifo_pt, info.fifo_bytes / 4096)) return -1;
#endif
        vmware = 1;
    }
#ifdef NATIVE_DESKTOP
    pdpt[FB_KERNEL >> 30] = (uintptr_t)vram_directory | 3;
#endif
    /* Present, writable, PWT+PCD (uncached), 2 MiB page. U/S stays clear. */
    for (unsigned i = 0; i < pages; ++i) {
        uintptr_t offset = i * LARGE_PAGE;
        video[slot + i] = (base + offset) | nx | 0x9b;
        __asm__ volatile ("invlpg (%0)" :: "r"(FB_KERNEL + offset) : "memory");
    }
    mapped_bytes = pages * LARGE_PAGE;
    physical = base;
    return 0;
}

/* Reading STATUS puts the attribute controller into index mode. Blank
   while the shared memory is being repurposed, leaving its palette alone. */
static void attribute_index(uint8_t value) {
    in8(STATUS);
    out8(ATTR, value);
    in8(STATUS);
}

static void save_text(void) {
    if (vmware) {
        /* On VMware, legacy VGA can have a separate text aperture. */
        const volatile uint16_t *cells = (const volatile uint16_t *)0xb8000;
        for (unsigned i = 0; i < 80 * 25; ++i) text.cells[i] = cells[i];
    } else {
        text.dispi_index = in16(DISPI);
        for (unsigned i = 1; i < MEM_64K; ++i) text.mode[i] = get_mode(i);
    }
    text.crt_index = in8(CRTC);
    text.seq_index = in8(SEQ);
    text.gfx_index = in8(GFX);
    for (unsigned i = 0; i < sizeof text.crt; ++i) text.crt[i] = read_reg(CRTC, i);
    for (unsigned i = 2; i <= 4; ++i) text.seq[i] = read_reg(SEQ, i);
    for (unsigned i = 5; i <= 6; ++i) text.gfx[i] = read_reg(GFX, i);
    in8(STATUS);
    text.attr = in8(ATTR);
    for (unsigned i = 0; i < sizeof text.planes / 4; ++i) text.planes[i] = vram[i];
}

static void restore_text(void) {
    attribute_index(text.attr & ~VIDEO_ON);
    for (unsigned i = 0; i < sizeof text.planes / 4; ++i) vram[i] = text.planes[i];

    /* DISPI rewrites legacy VGA registers as long as it remains enabled.
       Restore its disabled state before programming any VGA register. */
    if (!vmware) {
        set_mode(ENABLE, text.mode[ENABLE]);
        for (unsigned i = 1; i < MEM_64K; ++i)
            if (i != ENABLE && i != VHEIGHT) set_mode(i, text.mode[i]);
        out16(DISPI, text.dispi_index);
    }

    for (unsigned i = 2; i <= 4; ++i) write_reg(SEQ, i, text.seq[i]);
    /* Unlock CRTC 0..7, including horizontal width and overflow. Restore
       the original cursor position, scanlines and start address as well. */
    write_reg(CRTC, 0x11, text.crt[0x11] & 0x7f);
    for (unsigned i = 0; i < sizeof text.crt; ++i)
        if (i != 0x11) write_reg(CRTC, i, text.crt[i]);
    write_reg(CRTC, 0x11, text.crt[0x11]);
    write_reg(GFX, 5, text.gfx[5]);
    write_reg(GFX, 6, text.gfx[6]);
    out8(CRTC, text.crt_index);
    out8(SEQ, text.seq_index);
    out8(GFX, text.gfx_index);
    if (vmware) {
        volatile uint16_t *cells = (volatile uint16_t *)0xb8000;
        for (unsigned i = 0; i < 80 * 25; ++i) cells[i] = text.cells[i];
    }
    attribute_index(text.attr);
}

/* Keep distant bands distinct, especially the old and new cursor rows.
   Coalesce adjacent writes and cap the number of UPDATE commands per kick.
   Only touch this state in the serialized kernel, never in the IRQ handler. */
static struct damage_box damage[SVGA_MAX_RECTS];
static unsigned damage_count;

void display_damage(unsigned x, unsigned y, unsigned w, unsigned h) {
    if (!vmware || !w || !h || x >= (unsigned)mode_width || y >= (unsigned)mode_height)
        return;
    if (w > mode_width - x) w = mode_width - x;
    if (h > mode_height - y) h = mode_height - y;
    struct damage_box box = {x, y, x + w, y + h};
    /* At capacity fall back to a covering rectangle. No writes are lost
       if the FIFO stays busy over several refresh intervals. */
    int cover = damage_count == SVGA_MAX_RECTS;
    for (unsigned i = 0; i < damage_count; ) {
        struct damage_box old = damage[i];
        if (!cover && (old.bottom + 4 < box.top || box.bottom + 4 < old.top)) {
            ++i;
            continue;
        }
        if (old.left < box.left) box.left = old.left;
        if (old.top < box.top) box.top = old.top;
        if (old.right > box.right) box.right = old.right;
        if (old.bottom > box.bottom) box.bottom = old.bottom;
        damage[i] = damage[--damage_count];
        i = 0; /* The enlarged box may now touch a previous band. */
    }
    damage[damage_count++] = box;
}

/* Clamp partial last pages to scanout. A contiguous byte range spanning
   multiple rows always touches both horizontal edges. */
void display_written(unsigned offset, unsigned bytes) {
    if (!vmware || !bytes || offset >= display_bytes()) return;
    if (bytes > display_bytes() - offset) bytes = display_bytes() - offset;
    unsigned first = offset / 4, last = (offset + bytes - 1) / 4;
    unsigned top = first / mode_width, bottom = last / mode_width;
    if (top == bottom)
        display_damage(first % mode_width, top, last - first + 1, 1);
    else
        display_damage(0, top, mode_width, bottom - top + 1);
}

static void submit_damage(void) {
    if (damage_count && svga_update_many(damage, damage_count)) damage_count = 0;
}

/* Only pass validated dimensions here. A failed switch leaves the saved
   VGA text snapshot untouched so we can restore the previous scanout. */
static int program_mode(unsigned width, unsigned height, int clear) {
    if (vmware) {
        svga_leave();
        if (svga_enter(fifo, width, height) < 0) return -1;
    } else {
        attribute_index(text.attr & ~VIDEO_ON);
        set_mode(ENABLE, 0);
        set_mode(XRES, width);
        set_mode(YRES, height);
        set_mode(BPP, 32);
        set_mode(ENABLE, ON | LFB | NO_CLEAR);
        /* QEMU clamps unsupported settings and may silently adjust the pitch. */
        if ((get_mode(ENABLE) & (ON | LFB)) != (ON | LFB) ||
            get_mode(XRES) != width || get_mode(YRES) != height ||
            get_mode(BPP) != 32 || get_mode(PITCH) != width ||
            get_mode(XOFF) || get_mode(YOFF)) return -1;
    }
    mode_width = width;
    mode_height = height;
    if (clear) {
        /* Zero the last partial page before a user mapping can expose it. */
        unsigned bytes = (display_bytes() + 4095u) & ~4095u;
        for (unsigned i = 0; i < bytes / 4; ++i) vram[i] = 0;
    }
    if (vmware) {
        damage[0] = (struct damage_box){0, 0, width, height};
        damage_count = 1;
        submit_damage();
        last_update = net_millis();
    } else {
        attribute_index(text.attr | VIDEO_ON);
    }
    return 0;
}

int display_width(void) { return mode_width; }
int display_height(void) { return mode_height; }

int display_mode(unsigned width, unsigned height, int test) {
    if (!display_active()) return -5; /* EIO */
    if (!((width == FB_WIDTH && height == FB_HEIGHT) ||
          (width == 1024 && height == 768) ||
          (width == 1280 && height == 720) ||
          (width == 1920 && height == 1080) ||
          (width == 2560 && height == 1440))) return -22; /* EINVAL */
    if (width * height * 4 > mapped_bytes ||
        (vmware && !svga_supports(width, height))) return -22;
    if (test || (width == (unsigned)mode_width && height == (unsigned)mode_height))
        return 0;
    /* Each separate open, mmap (including inherited maps), and active
       drawing operation holds a reference until its final release. */
    if (references != 1) return -16; /* EBUSY */
    if (program_mode(width, height, 1) == 0) return 0;
    if (program_mode(mode_width, mode_height, 0) < 0) {
        restore_text();
        lost = 1;
    }
    return -5;
}

int display_acquire(void) {
    if (!physical || lost || references == ~0u) return -1;
    if (!references) {
        save_text();
        if (program_mode(FB_WIDTH, FB_HEIGHT, 1) < 0) {
            restore_text();
            return -1;
        }
    }
    ++references;
    return 0;
}

void display_release(void) {
    if (!references || --references) return;
    damage_count = 0;
    if (!lost) {
        if (vmware) svga_leave();
        restore_text();
    }
    lost = 0;
    mode_width = FB_WIDTH;
    mode_height = FB_HEIGHT;
}

/* Direct writes through /dev/fb0 and mmap need no userspace flush ioctl.
   Batch writes across tasks, and never poll the FIFO on idle ticks. */
void display_refresh(void) {
    if (!vmware || !display_active()) return;
    unsigned long now = net_millis();
    if (now - last_update < 20) return;
    last_update = now;
    runtime_fb_damage();
    submit_damage();
}

int display_vmware(void) { return vmware; }
int display_ready(void) { return physical != 0; }
int display_active(void) { return references != 0 && !lost; }
unsigned long display_physical(void) { return physical; }

volatile unsigned char *display_pixels(void) {
    return display_active() ? (volatile unsigned char *)vram : NULL;
}
