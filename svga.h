/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_SVGA_H
#define USHERB_SVGA_H

#include <stdint.h>

#ifdef NATIVE_DESKTOP
/* Read-only PCI identity snapshot for the guest's sysfs view. */
struct pci_identity {
    unsigned short bdf;
    unsigned short subsystem_valid;
    uint32_t id, class_revision, subsystem;
};
unsigned pci_inventory(struct pci_identity *list, unsigned capacity);
#endif

struct svga_info {
    uintptr_t vram, fifo;
    unsigned fifo_bytes, vram_bytes;
};

/* Physical addresses. Map up to 16 MiB of VRAM and fifo_bytes of FIFO memory
   uncached. Only the pixel pages may be exposed to a user process. */
int svga_probe(struct svga_info *out);

#ifdef USHERB_SVGA3_EXPERIMENTAL
/* On SVGA 3 only, the FIFO window holds one page of BAR0 registers.
   Confirm the firmware layout before installing any VRAM mappings. */
int svga_verify_registers(volatile uint32_t *mapping);
#endif

/* One CPU, serialized by the caller. Save VGA text before entering,
   publish a frame after clearing the pixels and restore text on exit. */
int svga_supports(unsigned width, unsigned height);
int svga_enter(volatile uint32_t *fifo, unsigned width, unsigned height);
/* A busy FIFO returns zero. Retain all damage until a later submission. */
enum { SVGA_MAX_RECTS = 8 };
struct damage_box { unsigned left, top, right, bottom; }; /* half-open */
int svga_update_many(const struct damage_box *boxes, unsigned count);
int svga_update(unsigned x, unsigned y, unsigned width, unsigned height);
void svga_leave(void);
/* USHERB_FB_3D on a writable framebuffer. User memory is checked inside. */
int svga_render_ioctl(unsigned long arg);
int svga_render_size_ioctl(unsigned long arg);
int svga_render_tex_ioctl(unsigned long arg);

#endif
