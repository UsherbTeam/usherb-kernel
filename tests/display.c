/* SPDX-License-Identifier: GPL-2.0-only */
/* Host regression test. Use the actual damage collector and scheduler tick
   with fake PTEs, clock and FIFO. No port I/O or privileged instructions. */
#include <assert.h>
#include <stdio.h>
#include "../display.c"
#include "../framebuffer.c"

typedef unsigned long word;
enum { PAGE = 4096, WRITE = 2, PTE_DIRTY = 1 << 6 };
static struct space {
    struct { int pid; } state;
    struct { word fb_length, fb_prot; } memory;
    word pixels[FB_WINDOW / PAGE];
} spaces[RUNTIME_SLOTS];
#ifdef NATIVE_DESKTOP
static unsigned vm_refs[RUNTIME_SLOTS];
#endif
static unsigned invalidations, flushes;
static word invalidated;
static void flush(void) { ++flushes; }
#define VM_SLOT 1u
#define FB_INVALIDATE(addr) do { invalidated = (addr); ++invalidations; } while (0)
#include "../fb_dirty.inc"

static unsigned long clock_ms;
static unsigned attempts, sent;
static int busy;
static struct damage_box last, batch[SVGA_MAX_RECTS];
static unsigned submitted;

unsigned long net_millis(void) { return clock_ms; }
void svga_leave(void) {}
int svga_probe(struct svga_info *s) { (void)s; return -1; }
int svga_supports(unsigned w, unsigned h) { return w && h; }
int svga_enter(volatile uint32_t *p, unsigned w, unsigned h)
{
    assert(p == fifo && w && h);
    return 0;
}
int svga_update_many(const struct damage_box *boxes, unsigned count)
{
    ++attempts;
    assert(count && count <= SVGA_MAX_RECTS);
    if (busy) return 0;
    ++sent;
    submitted = count;
    for (unsigned i = 0; i < count; ++i) batch[i] = boxes[i];
    last = batch[0];
    return 1;
}

static void tick(void)
{
    clock_ms += 20;
    display_refresh();
}

static void expect_frame(unsigned x, unsigned y, unsigned w, unsigned h)
{
    unsigned before = sent;
    tick();
    assert(sent == before + 1 && submitted == 1);
    assert(last.left == x && last.top == y && last.right == x + w && last.bottom == y + h);
    unsigned submissions = attempts;
    tick();
    assert(attempts == submissions);
}

int main(void)
{
    vmware = 1;
    references = 1;
    assert(!program_mode(FB_WIDTH, FB_HEIGHT, 0));
    assert(sent == 1 && !last.left && !last.top && last.right == 800 && last.bottom == 600);
    for (unsigned i = 0; i < 3; ++i) {
        spaces[i].memory.fb_length = FB_BYTES;
        spaces[i].memory.fb_prot = WRITE;
#ifdef NATIVE_DESKTOP
        vm_refs[i] = i ? 2 : 0; /* two processes in each live VM */
#else
        spaces[i].state.pid = i;
#endif
    }
    spaces[0].pixels[0] = PTE_DIRTY; /* stale, no live mapping */
    for (unsigned i = 0; i < 100; ++i) tick();
    assert(attempts == 1);

    /* A byte write crossing a pixel boundary, then a busy FIFO. */
    display_written(10 * FB_STRIDE + 15, 2);
    clock_ms += 19;
    display_refresh();
    assert(attempts == 1);
    busy = 1;
    tick();
    assert(attempts == 2 && sent == 1);
    busy = 0;
    display_written(12 * FB_STRIDE + 20, 1);
    expect_frame(3, 10, 3, 3);

    /* One active and one switched-out alias. Preserve all other PTE bits. */
    spaces[1].pixels[2] = 0x201f | PTE_DIRTY;
    spaces[2].pixels[2] = spaces[2].pixels[3] = PTE_DIRTY;
    expect_frame(0, 2, 800, 4);
    assert(spaces[1].pixels[2] == 0x201f && !spaces[2].pixels[2] && !spaces[2].pixels[3]);
    assert(invalidations == 1 && invalidated == FB_USER + 2 * PAGE && !flushes);
    spaces[1].pixels[2] |= PTE_DIRTY;
    expect_frame(0, 2, 800, 2);
    assert(invalidations == 2);

    /* No further writes after unmap. Clip the final page to visible pixels. */
    spaces[1].pixels[FB_BYTES / PAGE] = PTE_DIRTY;
    collect_fb_damage(1, 1);
    spaces[1].memory.fb_length = 0;
    expect_frame(32, 599, 768, 1);
    assert(invalidations == 2);
    spaces[1].memory.fb_length = FB_BYTES;
    for (unsigned i = 0; i * PAGE < FB_BYTES; ++i) spaces[1].pixels[i] = PTE_DIRTY;
    expect_frame(0, 0, 800, 600);
    assert(flushes == 1 && invalidations == 2);

    static uint32_t scanout[FB_WIDTH * FB_HEIGHT];
    pixels = scanout;
    framebuffer_rect(799, 598, 20, 20, 1);
    framebuffer_rect(-20, 30, 2, 2, 1);
    expect_frame(799, 598, 1, 2);
    framebuffer_pixel(50, 20, 123);
    expect_frame(50, 20, 1, 1);
    framebuffer_clear(7);
    expect_frame(0, 0, 800, 600);
    assert(scanout[20 * FB_WIDTH + 50] == 7);

    unsigned previous = attempts;
    display_written(FB_BYTES, PAGE);
    vmware = 0;
    framebuffer_pixel(7, 8, 1);
    tick();
    vmware = 1;
    tick();
    assert(attempts == previous);
    /* A QHD jump between opposite corners used to include all 3,600
       pages. Keep both bands on a busy FIFO, then send them together. */
    assert(!program_mode(2560, 1440, 0));
    spaces[1].memory.fb_length = FB_MAX_BYTES;
    spaces[1].pixels[0] = PTE_DIRTY;
    spaces[1].pixels[FB_MAX_BYTES / PAGE - 1] = PTE_DIRTY;
    previous = sent;
    busy = 1;
    tick();
    assert(sent == previous);
    busy = 0;
    tick();
    assert(sent == previous + 1 && submitted == 2);
    assert(!batch[0].left && !batch[0].top &&
           batch[0].right == 1024 && batch[0].bottom == 1);
    assert(batch[1].left == 1536 && batch[1].top == 1439 &&
           batch[1].right == 2560 && batch[1].bottom == 1440);

    /* A narrow 24-row cursor at two distant positions. Each dirty run
       spans multiple pages per row. The clean middle must stay clean. */
    for (unsigned row = 0; row < 24; ++row) {
        spaces[1].pixels[(row + 20) * 2560 * 4 / PAGE] |= PTE_DIRTY;
        spaces[1].pixels[(row + 1200) * 2560 * 4 / PAGE] |= PTE_DIRTY;
    }
    tick();
    assert(submitted == 2 && batch[0].top == 20 && batch[0].bottom == 44 &&
           batch[1].top == 1200 && batch[1].bottom == 1224);
    for (unsigned i = 0; i <= SVGA_MAX_RECTS; ++i)
        display_damage(i, i * 50, 1, 1);
    expect_frame(0, 0, SVGA_MAX_RECTS + 1, SVGA_MAX_RECTS * 50 + 1);
    display_damage(0, 1000, 10, 10);
    assert(!program_mode(800, 600, 0));
    assert(submitted == 1 && last.right == 800 && last.bottom == 600);
    previous = attempts;
    tick();
    assert(previous == attempts);
    puts("display: idle, partial updates, retry, shared VRAM, QHD cursor and unmap OK");
    return 0;
}
