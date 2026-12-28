/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_DISPLAY_H
#define USHERB_DISPLAY_H

/* QEMU standard VGA or VMware SVGA II, four bytes per pixel in B, G, R, unused order. */
#define FB_WIDTH  800
#define FB_HEIGHT 600
#define FB_STRIDE (FB_WIDTH * 4)
#define FB_BYTES  (FB_HEIGHT * FB_STRIDE)
#define FB_MAX_BYTES (2560u * 1440u * 4u)

/* Virtual aliases above boot.S's identity map. FB_USER has a separate set
   of pixel PTEs per process. FB_KERNEL is uncached and supervisor-only. */
#define FB_USER   (2016UL << 20)
#define FB_WINDOW (16UL << 20)
#ifdef NATIVE_DESKTOP
/* Dedicated supervisor PDPT slot above the memory and Desktop aliases.
   Leave the last 16 MiB below 2 GiB free for per-process page tables. */
#define FB_KERNEL (81UL << 30)
#else
#define FB_KERNEL (FB_USER + FB_WINDOW)
#endif

/* The first open selects 800x600. A mode change requires a single open
   file description with no live mappings. A probe never switches modes. */
int display_mode(unsigned width, unsigned height, int test);
int display_width(void);
int display_height(void);
static inline unsigned display_stride(void) { return 4u * display_width(); }
static inline unsigned display_bytes(void) { return display_stride() * display_height(); }

int display_init(void);
int display_ready(void);
int display_vmware(void);
/* Kernel writers use the same damage accumulator as user mappings. */
void display_written(unsigned offset, unsigned bytes);
void display_damage(unsigned x, unsigned y, unsigned width, unsigned height);
void display_refresh(void);
int display_acquire(void);
void display_release(void);
int display_active(void);

/* Kernel only. The virtual pointer is valid while a reference is held. */
volatile unsigned char *display_pixels(void);
unsigned long display_physical(void);

#endif
