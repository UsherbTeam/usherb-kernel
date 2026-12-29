/* SPDX-License-Identifier: GPL-2.0-only */
/* VMware SVGA II scanout. Optional offscreen SVGA3D shares its FIFO. */
#include <stddef.h>
#include "svga.h"
#include "display.h"
#include "kernel.h"

enum {
    PCI_ADDRESS = 0xcf8, PCI_DATA = 0xcfc,
    ID = 0, ENABLE = 1, WIDTH = 2, HEIGHT = 3, MAX_WIDTH = 4, MAX_HEIGHT = 5,
    BPP = 7, PSEUDOCOLOR = 8, RED = 9, GREEN = 10, BLUE = 11, PITCH = 12,
    FB_OFFSET = 14, VRAM_SIZE = 15, FB_SIZE = 16, CAPS = 17, MEM_SIZE = 19,
    CONFIG_DONE = 20, SYNC = 21, BUSY = 22, MEM_REGS = 30,
    EXTENDED_FIFO = 1 << 15, CMD_UPDATE = 1,
    Q_MIN = 0, Q_MAX = 1, Q_NEXT = 2, Q_STOP = 3, Q_CAPS = 4,
    Q_RESERVED = 14, SVGA_FIFO_GUEST_3D_HWVERSION = 288, Q_BUSY = 290,
    CAP_RESERVE = 1 << 6,
    PAGE = 4096, WINDOW = 2 << 20, MIN_RING = 10 << 10
};
#define ID_2 0x90000002u
#define SVGA_CAP_3D 0x00004000
#define SVGA3D_HWVERSION_WS8_B1 0x00020001

_Static_assert(FB_STRIDE == FB_WIDTH * 4 && FB_BYTES <= WINDOW, "SVGA layout");

static struct svga_info device;
static uint16_t port;
static unsigned first, next, mode_width, mode_height;
static int extended, reserve, running, pending;
static volatile uint32_t *queue;

#ifdef USHERB_SVGA_TEST
static uint32_t in32(uint16_t p);
static void out32(uint16_t p, uint32_t v);
#else
static inline uint32_t in32(uint16_t p) {
    uint32_t v;
    __asm__ volatile ("inl %1,%0" : "=a"(v) : "Nd"(p) : "memory");
    return v;
}

static inline void out32(uint16_t p, uint32_t v) {
    __asm__ volatile ("outl %0,%1" :: "a"(v), "Nd"(p) : "memory");
}

#endif

#ifdef USHERB_SVGA3_EXPERIMENTAL
static volatile uint32_t *cb_regs;
#ifdef USHERB_SVGA_TEST
static uint32_t cb_read(unsigned index);
static void cb_write(unsigned index, uint32_t value);
#else
static uint32_t cb_read(unsigned index) { return cb_regs[index]; }
static void cb_write(unsigned index, uint32_t value) { cb_regs[index] = value; }
#endif
#endif

/* SVGA II uses adjacent 32-bit I/O ports at BAR0 and BAR0 + 1. */
static uint32_t reg(unsigned index) {
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_regs) return cb_read(index);
#endif
    out32(port, index);
    return in32(port + 1);
}

static void set(unsigned index, uint32_t value) {
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_regs) { cb_write(index, value); return; }
#endif
    out32(port, index);
    out32(port + 1, value);
}

static uint32_t pci_read(unsigned address, unsigned offset) {
    out32(PCI_ADDRESS, address | offset);
    return in32(PCI_DATA);
}

#ifdef NATIVE_DESKTOP
#include "pci_enum.inc"
#endif

#ifdef USHERB_SVGA_TEST
static void pci_command(unsigned address, uint16_t command);
#else
static void pci_command(unsigned address, uint16_t command) {
    out32(PCI_ADDRESS, address | 4);
    /* Only the command halfword. PCI status bits are write-one-to-clear. */
    __asm__ volatile ("outw %0,%1" :: "a"(command), "Nd"((uint16_t)PCI_DATA)
                      : "memory");
}
#endif

#ifdef USHERB_SVGA3_EXPERIMENTAL
#include "svga3_cb.inc"
#endif

static int discover(unsigned address) {
    uint32_t io = pci_read(address, 0x10);
    uint32_t fb = pci_read(address, 0x14);
    uint32_t mem = pci_read(address, 0x18);
    /* Firmware-assigned I/O BAR0 and 32-bit memory BAR1/BAR2 above RAM. */
    if ((io & 15) != 1 || io < 0x1000 || io > 0xffff || ((fb | mem) & 7))
        return -1;
    uintptr_t vram = fb & ~15u, fifo = mem & ~15u;
    if (vram < 0x80000000UL || (vram & (WINDOW - 1)) ||
        fifo < 0x80000000UL || (fifo & (PAGE - 1))) return -1;

    uint16_t command = pci_read(address, 4);
    if ((command & 3) != 3) {
        pci_command(address, command | 3);
        if ((pci_read(address, 4) & 3) != 3) goto fail;
    }
    port = io & ~3u;
    if (reg(ENABLE) & 1) goto fail;
    set(ID, ID_2);
    if (reg(ID) != ID_2 || reg(MAX_WIDTH) < FB_WIDTH ||
        reg(MAX_HEIGHT) < FB_HEIGHT) goto fail;

    uint32_t video = reg(VRAM_SIZE), bytes = reg(MEM_SIZE);
    if (video < WINDOW || bytes < 4 * PAGE ||
        vram + video > 0xfec00000UL || fifo + bytes > 0xfec00000UL ||
        (vram < fifo + bytes && fifo < vram + video)) goto fail;

    /* Use the PCI addresses and only complete pages of the FIFO aperture.
       A basic FIFO has four registers. Extended devices can reserve more. */
    bytes &= ~(PAGE - 1u);
    if (bytes > WINDOW) bytes = WINDOW;
    extended = !!(reg(CAPS) & EXTENDED_FIFO);
    unsigned words = extended ? reg(MEM_REGS) : 4;
    if (words > (bytes - MIN_RING) / 4) goto fail;
    first = words * 4;
    if (first < PAGE) first = PAGE;
    device = (struct svga_info){ vram, fifo, bytes, video };
    return 0;

fail:
    if ((command & 3) != 3) pci_command(address, command);
    port = 0;
    return -1;
}

int svga_probe(struct svga_info *out) {
    if (!out) return -1;
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_candidate) { *out = device; return 0; }
    unsigned cb_address = 0;
#endif
    if (!port) {
        uint32_t saved = in32(PCI_ADDRESS);
        int saw_svga2 = 0, saw_svga3 = 0;
        /* Both QEMU PC and Workstation place the primary VGA on bus zero.
           Linux v6.8 vmwgfx_drv.h and vmwgfx_drv.c use separate PCI layouts.
           SVGA 3 uses MMIO in BAR0 and VRAM in BAR2. The normal build
           only reads its PCI ID. Always prefer a usable SVGA II. */
        for (unsigned fn = 0; fn < 32 * 8; ++fn) {
            unsigned address = 0x80000000u | (fn << 8);
            uint32_t id = pci_read(address, 0);
            if (id == 0x040615adu) {
#ifdef USHERB_SVGA3_EXPERIMENTAL
                if (!saw_svga3) cb_address = address;
#endif
                saw_svga3 = 1;
                continue;
            }
            if (id != 0x040515adu) continue;
            saw_svga2 = 1;
            if ((pci_read(address, 8) >> 16) != 0x0300) continue;
            if (discover(address) == 0) break;
        }
#ifdef USHERB_SVGA3_EXPERIMENTAL
        if (!port && saw_svga3) (void)cb_discover(cb_address);
#endif
        out32(PCI_ADDRESS, saved);
#ifdef USHERB_SVGA3_EXPERIMENTAL
        if (cb_candidate) {
            console_write("PCI 15ad:0406 VMware SVGA 3 experimental candidate. Checking MMIO.\n");
            *out = device;
            return 0;
        }
        if (saw_svga3 && !port)
            console_write("PCI 15ad:0406 VMware SVGA 3 rejected. Check PCI layout and permissions.\n");
#else
        if (saw_svga3)
            console_write("PCI 15ad:0406 VMware SVGA 3 detected. This adapter is unsupported.\n");
#endif
        if (saw_svga2)
            console_write("PCI 15ad:0405 VMware SVGA II detected. 3D has not been tested.\n");
    }
    if (!port) return -1;
    *out = device;
    return 0;
}

/* At most one batch is outstanding. Both offsets must equal our own
   cursor between frames. Host-written offsets never index guest memory. */
static int empty(void) {
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_regs) return cb_live && cb_poll() == 1;
#endif
    return !(next & 3) && next >= first && next < device.fifo_bytes &&
           queue[Q_MIN] == first && queue[Q_MAX] == device.fifo_bytes &&
           queue[Q_NEXT] == next && queue[Q_STOP] == next;
}

static int sync_fifo(void) {
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_regs) return cb_live && !cb_wait();
#endif
    __asm__ volatile ("mfence" ::: "memory");
    set(SYNC, 1);
    out32(port, BUSY);
    for (unsigned n = 0; n < 8192; ++n) {
        if (!in32(port + 1)) return empty();
        __asm__ volatile ("pause");
    }
    return 0;
}

static void release_3d(void);

void svga_leave(void) {
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_regs) {
        if (cb_live) {
            if (pending) (void)cb_wait();
            release_3d();
            cb_disable();
        }
        return;
    }
#endif
    if (!queue) return;
    if (pending && sync_fifo()) pending = 0;
    release_3d();  /* retire kernel shaders before disabling this FIFO */
    pending = running = reserve = 0;
    set(CONFIG_DONE, 0);
    set(ENABLE, 0);
    queue = NULL;
}

int svga_supports(unsigned width, unsigned height) {
    int present = !!port;
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_regs) present = !cb_dead;
#endif
    return present && width && height && width <= reg(MAX_WIDTH) &&
           height <= reg(MAX_HEIGHT) && height <= device.vram_bytes / 4 / width;
}

static int valid_mode(unsigned width, unsigned height) {
    uint32_t bytes = reg(FB_SIZE);
    return (reg(ENABLE) & 1) && reg(CONFIG_DONE) == 1 &&
           reg(WIDTH) == width && reg(HEIGHT) == height &&
           reg(BPP) == 32 && !reg(PSEUDOCOLOR) && reg(PITCH) == width * 4 &&
           reg(RED) == 0xff0000 && reg(GREEN) == 0xff00 && reg(BLUE) == 0xff &&
           !reg(FB_OFFSET) && bytes >= width * height * 4 && bytes <= reg(VRAM_SIZE);
}

int svga_enter(volatile uint32_t *fifo, unsigned width, unsigned height) {
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_regs) return cb_enter(fifo, width, height);
#endif
    if (!svga_supports(width, height) || queue || !fifo ||
        ((uintptr_t)fifo & (PAGE - 1)) ||
        (uintptr_t)fifo > UINTPTR_MAX - device.fifo_bytes ||
        reg(ID) != ID_2 || (reg(ENABLE) & 1)) return -1;
    set(CONFIG_DONE, 0);
    queue = fifo;
    next = first;
    queue[Q_MIN] = first;
    queue[Q_MAX] = device.fifo_bytes;
    queue[Q_NEXT] = first;
    queue[Q_STOP] = first;
    if (extended) {
        queue[Q_RESERVED] = 0;
        queue[Q_BUSY] = 0;
        /* VMware SVGA Device Interface, FIFO initialization. The host
           samples the guest protocol at CONFIG_DONE, before any draw or
           capability query. This advertises only our own supported version. */
        if (first > 4 * SVGA_FIFO_GUEST_3D_HWVERSION && (reg(CAPS) & SVGA_CAP_3D))
            queue[SVGA_FIFO_GUEST_3D_HWVERSION] = SVGA3D_HWVERSION_WS8_B1;
    }
    __asm__ volatile ("mfence" ::: "memory");
    set(WIDTH, width);
    set(HEIGHT, height);
    set(BPP, 32);
    set(ENABLE, 1);
    set(CONFIG_DONE, 1);
    if (!valid_mode(width, height) || !empty() || !sync_fifo()) {
        svga_leave();
        return -1;
    }
    reserve = extended && (queue[Q_CAPS] & CAP_RESERVE);
    mode_width = width;
    mode_height = height;
    running = 1;
    return 0;
}

/* Caller has drained the FIFO, checked available space and validated the
   batch. Publish an entire reserved batch with one NEXT_CMD change. */
static void publish(const uint32_t *words, unsigned count) {
    __asm__ volatile ("sfence" ::: "memory");
    if (reserve) {
        queue[Q_RESERVED] = count * 4;
        __asm__ volatile ("sfence" ::: "memory");
    }
    for (unsigned i = 0; i < count; ++i) {
        queue[next / 4] = words[i];
        next += 4;
        if (next == device.fifo_bytes) next = first;
        /* Uncached writes are ordered on x86. Legacy hosts checkpoint
           each word. A host supporting reservations gets one commit. */
        if (!reserve) queue[Q_NEXT] = next;
    }
    if (reserve) {
        __asm__ volatile ("sfence" ::: "memory");
        queue[Q_NEXT] = next;
        queue[Q_RESERVED] = 0;
    }
    __asm__ volatile ("mfence" ::: "memory");
    set(SYNC, 1);
    pending = 1;
}

/* Clip list to UPDATE batch adapted from vmw_kms_ldu_do_bo_dirty in Linux
   v6.8 drivers/gpu/drm/vmwgfx/vmwgfx_ldu.c (GPL-2.0 OR MIT, GPL option).
   Copyright 2009-2023 VMware, Inc., Palo Alto, CA., USA.
   Check the entire list before publishing even its first command. */
int svga_update_many(const struct damage_box *boxes, unsigned count) {
    if (!running || !boxes || !count || count > SVGA_MAX_RECTS) return 0;
    uint32_t update[5 * SVGA_MAX_RECTS];
    for (unsigned i = 0; i < count; ++i) {
        const struct damage_box *b = boxes + i;
        if (b->left >= b->right || b->top >= b->bottom ||
            b->right > mode_width || b->bottom > mode_height) return 0;
        uint32_t *cmd = update + 5 * i;
        cmd[0] = CMD_UPDATE;
        cmd[1] = b->left;
        cmd[2] = b->top;
        cmd[3] = b->right - b->left;
        cmd[4] = b->bottom - b->top;
    }
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_regs) return cb_update(update, 5 * count);
#endif
    /* The VMware renderer can consume commands asynchronously. Never wait
       in the scheduler or submit twice when a frame is still in flight. */
    if (pending && reg(BUSY)) return 0;
    pending = 0;
    if (!empty()) {
        running = 0;
        return 0;
    }
    publish(update, 5 * count);
    return 1;
}

int svga_update(unsigned x, unsigned y, unsigned width, unsigned height) {
    const struct damage_box box = {x, y, x + width, y + height};
    /* Any unsigned wrap makes the corresponding half-open range invalid. */
    return svga_update_many(&box, 1);
}

#include "svga3d.inc"
