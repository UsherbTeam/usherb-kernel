/* SPDX-License-Identifier: GPL-2.0-only */
/* Synthetic PCI, MMIO and command buffer contract. This test never executes
 * port I/O, privileged instructions, DMA, or a hardware graphics workload. */
#include <assert.h>
#include <stdio.h>
#define USHERB_SVGA_TEST
#define USHERB_SVGA3_EXPERIMENTAL
#include "../svga.c"
#include "../svga3_map.inc"

#define SLOT 0x80000800u
#define OLD_SELECTOR 0x80003804u
static uint32_t selector, config[8];
static _Alignas(4096) uint32_t regs[1024];
static _Alignas(8) uint32_t video[FB_WINDOW / 4];
static struct fb3d_frame frame;
static struct fb3d_vertex tri[3];
static uint32_t pixels[FB3D_BYTES / 4];
static unsigned long clock_ms;
static unsigned invalidations, writes, reads, submissions, starts, stops, updates;
static unsigned frames, contexts, retired, messages;
static int high_seen, id_locked, active;
static uint64_t previous_id;
static uint32_t later;
enum result { FINISH, WAIT, LATE_FENCE, NO_FENCE, NO_STATUS, CB_ERROR, BAD_PIXELS };
static enum result response;

unsigned long net_millis(void) { return clock_ms++; }
volatile unsigned char *display_pixels(void) { return (volatile unsigned char *)video; }
int user_ok(unsigned long addr, unsigned long bytes)
{
    return (addr == (uintptr_t)&frame && bytes == sizeof frame) ||
           (addr == (uintptr_t)tri && bytes == sizeof tri);
}
int user_writable(unsigned long addr, unsigned long bytes)
{
    return (addr == (uintptr_t)&frame && bytes == sizeof frame) ||
           (addr == (uintptr_t)pixels && bytes == sizeof pixels);
}

static uint32_t in32(uint16_t p)
{
    if (p == PCI_ADDRESS) return selector;
    assert(p == PCI_DATA);
    if (selector < SLOT || selector >= SLOT + sizeof config) return UINT32_MAX;
    return config[(selector - SLOT) / 4];
}

static void out32(uint16_t p, uint32_t v)
{
    assert(p == PCI_ADDRESS); /* No writes to device config or I/O ports. */
    selector = v;
}

static void pci_command(unsigned address, uint16_t command)
{
    (void)address;
    (void)command;
    assert(!"PCI permissions must be left intact");
}

void console_write(const char *s)
{
    assert(selector == OLD_SELECTOR && s && *s);
    ++messages;
}

static void cb_invalidate(uintptr_t address)
{
    assert(address == (uintptr_t)regs);
    ++invalidations;
}

static uint32_t cb_read(unsigned i)
{
    assert(cb_regs == regs && i < 1024);
    ++reads;
    if (i == 52) {
        switch (regs[i]) {
        case 0: return 1;
        case 4: return 5;
        case 6: return 11;
        case 33: return 9;
        case 44: return 64;
        default: assert(!"unexpected capability");
        }
    }
    if (i == 69 && later && response == LATE_FENCE) {
        uint32_t old = regs[i];
        regs[i] = later;
        later = 0;
        return old;
    }
    return regs[i];
}

/* The 0405 suite separately validates every draw word and shader. Here
 * verify that an intact, bounded batch reaches the new transport, then
 * inject the readback fixture including the driver's private probe rows. */
static void check_3d(const uint32_t *p, unsigned words)
{
    unsigned draws = 0, downloads = 0, destroy = 0;
    while (words) {
        assert(words >= 2 && p[0] >= 1040 && p[0] <= 1063);
        assert(p[1] && !(p[1] & 3) && p[1] / 4 <= words - 2);
        unsigned size = p[1] / 4 + 2;
        if (p[0] == 1045) { assert(!active); active = 1; ++contexts; }
        if (p[0] == 1046) { assert(active); active = 0; ++retired; ++destroy; }
        if (p[0] == 1063) { assert(active); ++draws; }
        if (p[0] == 1044) {
            assert(size == 21 && p[2] == UINT32_MAX - 1);
            if (p[8] == 2) {
                assert(p[3] == PIXEL_OFFSET && p[4] == 4 * 256 && draws == 2);
                ++downloads;
            }
        }
        words -= size;
        p += size;
    }
    if (destroy) {
        assert(!downloads && !draws);
        return;
    }
    assert(active && draws == 2 && downloads == 1);
    uint32_t *out = video + PIXEL_OFFSET / 4;
    for (unsigned i = 0; i < 256 * 264; ++i) out[i] = frame.background | 0xff000000u;
    out[260 * 256 + 128] = video[VERTEX_OFFSET / 4 + 3 * 5 + 4];
    out[256 * 128 + 128] = 0xffcc7733;
    if (response == BAD_PIXELS) out[256 * 256 - 1] = 0;
    ++frames;
}

static void cb_write(unsigned i, uint32_t v)
{
    assert(cb_regs == regs && i < 1024);
    ++writes;
    if (i == ID && id_locked) return;
    regs[i] = v;
    if (i == ENABLE && v) {
        regs[PITCH] = 4 * regs[WIDTH];
        regs[FB_SIZE] = regs[HEIGHT] * regs[PITCH];
    }
    if (i == 49) {
        assert(!high_seen);
        high_seen = 1;
    }
    if (i != 48) return;
    assert(high_seen && pending);
    high_seen = 0;
    uint64_t address = ((uint64_t)regs[49] << 32) | (v & ~63u);
    assert(address == (uintptr_t)&cb_dma && !(address & 4095u));
    const struct cb_header *h = &cb_dma.header;
    assert(!h->status && !h->error_offset && h->flags == 1 && h->physical == address + 64);
    assert(!h->offset && !h->dx_context && h->id == ++previous_id);
    for (unsigned j = 0; j < 6; ++j) assert(!h->reserved[j]);
    assert(h->length && h->length <= 4096 - 64 && !(h->length & 3));
    unsigned n = h->length / 4;
    const uint32_t *p = cb_dma.words;
    ++submissions;
    if ((v & 63) == 63) {
        assert(n == 3 && p[0] == 1 && !p[2]);
        if (p[1]) { assert(p[1] == 1 && starts == stops); ++starts; }
        else { assert(starts == stops + 1 && !active); ++stops; }
    } else {
        assert(!(v & 63) && n >= 2 && p[n-2] == 30 && p[n-1] && p[n-1] != regs[69]);
        assert(starts == stops + 1);
        if (n > 2 && p[0] == 1) {
            assert(n == 7 && p[1] == 0 && p[2] == 0 && p[3] == 50 && p[4] == 25);
            ++updates;
        } else if (n > 2) check_3d(p, n - 2);
        if (response == LATE_FENCE || response == WAIT) later = p[n-1];
        else if (response != NO_FENCE) regs[69] = p[n-1];
    }
    if (response != WAIT && response != NO_STATUS)
        cb_dma.header.status = response == CB_ERROR ? 3 : 1;
}

static void reset_model(void)
{
    /* A fresh simulated machine. There is deliberately no runtime reset
       path for a timed-out command page in the actual driver. */
    selector = OLD_SELECTOR;
    config[0] = 0x040615ad;
    config[1] = 6;
    config[2] = 0x03000000;
    config[3] = 0;
    config[4] = 0xc1000004;
    config[5] = 0;
    config[6] = 0xd000000c;
    config[7] = 0;
    memset(regs, 0, sizeof regs);
    regs[ID] = 0x90000002;
    regs[MAX_WIDTH] = 2560;
    regs[MAX_HEIGHT] = 1440;
    regs[VRAM_SIZE] = sizeof video;
    regs[RED] = 0xff0000;
    regs[GREEN] = 0xff00;
    regs[BLUE] = 0xff;
    regs[CAPS] = 0x0d204000;
    regs[45] = 1;
    regs[69] = UINT32_MAX;
    device = (struct svga_info){0};
    cb_regs = NULL;
    cb_candidate = cb_rejected = cb_live = cb_started = cb_dead = 0;
    running = pending = programs3d = failed3d = 0;
    cb_id = previous_id = 0;
    invalidations = writes = reads = submissions = starts = stops = updates = 0;
    contexts = retired = frames = messages = 0;
    high_seen = id_locked = active = 0;
    response = FINISH;
    later = 0;
    clock_ms = 0;
    frame = (struct fb3d_frame){0};
    assert(!queue && !port);
}

static int discover_model(void)
{
    struct svga_info info;
    int rc = svga_probe(&info);
    assert(selector == OLD_SELECTOR && !reads && !writes && !port && !queue);
    if (!rc) {
        assert(info.fifo == 0xc1000000 && info.vram == 0xd0000000);
        assert(info.fifo_bytes == 4096 && info.vram_bytes == FB_WINDOW);
    }
    return !rc;
}

static int verify_model(void)
{
    assert(discover_model());
    uint64_t directory = 3, pt[2] = {UINT64_C(0x80000000c100001b), 123};
    int ok = cb_mapping_ok(regs, &directory, pt, 1);
    assert(!submissions && pt[1] == 123 && messages >= 2);
    if (ok) assert(directory && pt[0] && !invalidations && cb_regs == regs);
    else assert(!directory && !pt[0] && invalidations == 1 && !cb_regs && !device.vram);
    return ok;
}

static void enter_model(void)
{
    assert(verify_model());
    assert(!svga_enter(regs, 800, 600));
    assert(!queue && running && !pending && starts == 1 && !stops && !regs[45]);
    assert(submissions == 2 && regs[69] == 1); /* skip zero on wrap */
}

static int draw_model(void)
{
    frame.count = 1;
    frame.vertices = (uintptr_t)tri;
    frame.pixels = (uintptr_t)pixels;
    frame.background = 0x428066;
    return svga_render_ioctl((uintptr_t)&frame);
}

int main(void)
{
    struct { unsigned slot; uint32_t value; } bad[] = {
        {0, 0x04061234}, {1, 2}, {1, 4}, {1, 0xffff}, {2, 0x03800000}, {3, 0x10000},
        {4, 0xc1000001}, {4, 0xff000000}, {4, 0xd0000000}, {4, 0xc1000010},
        {4, 0xb0000000}, {5, 1}, {6, 0x80000000}, {6, 0xd0100000}, {7, 1}
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        reset_model();
        config[bad[i].slot] = bad[i].value;
        assert(!discover_model() && !cb_candidate);
    }
    reset_model(); regs[ID] = 0x90000004;
    assert(!verify_model() && !writes);
    reset_model(); regs[ENABLE] = 1;
    assert(!verify_model() && !writes);
    reset_model(); regs[CONFIG_DONE] = 1;
    assert(!verify_model() && !writes);
    reset_model(); id_locked = 1;
    assert(!verify_model() && regs[ID] == 0x90000002);
    reset_model(); regs[CAPS] &= ~0x08000000u;
    assert(!verify_model() && regs[ID] == 0x90000002);
    reset_model(); regs[CAPS] &= ~0x01000000u;
    assert(!verify_model()); /* CMD_BUFFERS_2 alone is insufficient for inline commands. */
    reset_model(); regs[CAPS] &= ~0x05000000u;
    assert(!verify_model());
    reset_model(); regs[VRAM_SIZE] = FB_WINDOW - 1;
    assert(!verify_model());
    reset_model(); regs[MAX_WIDTH] = UINT32_MAX;
    assert(!verify_model());
    reset_model(); regs[MAX_WIDTH] = 799;
    assert(!verify_model());

    reset_model();
    regs[CAPS] = 0x09200000;
    enter_model();
    assert(svga_render_ioctl((uintptr_t)&frame) == -95 && !frame.fence);
    assert(svga_update(0, 0, 50, 25));
    svga_leave();
    assert(stops == 1 && !regs[ENABLE] && regs[45] == 1);

    reset_model();
    enter_model();
    assert(!svga_render_ioctl((uintptr_t)&frame) && !frame.fence && !frame.fifo_caps);
    assert(!svga_update(799, 0, 2, 1));
    response = WAIT;
    assert(svga_update(0, 0, 50, 25) && updates == 1 && pending);
    assert(!svga_update(0, 0, 50, 25) && updates == 1 && pending);
    regs[69] = later;
    later = 0;
    cb_dma.header.status = 1;
    response = FINISH;
    assert(svga_update(0, 0, 50, 25) && updates == 2 && !pending);
    assert(cb_issue(cb_dma.words, sizeof cb_dma, 4) == -5);
    assert(cb_issue(cb_dma.words, 7, 4) == -5);
    assert(submissions == 4);
    response = LATE_FENCE;
    assert(!draw_model() && frame.fence == 4 && !frame.fifo_caps);
    assert(pixels[256 * 128 + 128] == 0xffcc7733);
    response = FINISH;
    assert(!draw_model() && frame.fence == 5 && frames == 2 && contexts == 1);
    svga_leave();
    assert(retired == 1 && !programs3d && stops == 1 && !cb_live && !regs[ENABLE]);
    assert(!svga_enter(regs, 1024, 768) && starts == 2);
    assert(!draw_model() && contexts == 2);
    svga_leave();
    assert(retired == 2 && stops == 2 && !pending && !cb_dead);

    reset_model(); enter_model();
    response = BAD_PIXELS;
    pixels[0] = 0x12345678;
    assert(draw_model() == -5 && !frame.fence && pixels[0] == 0x12345678);
    assert(failed3d && retired == 1 && !cb_dead);
    svga_leave();

    const enum result failures[] = {NO_FENCE, NO_STATUS, CB_ERROR};
    for (unsigned i = 0; i < sizeof failures / sizeof failures[0]; ++i) {
        reset_model(); enter_model();
        response = failures[i];
        pixels[0] = 0x87654321;
        int rc = draw_model();
        assert(rc == (response == CB_ERROR ? -5 : -110));
        assert(!frame.fence && pixels[0] == 0x87654321 && cb_dead && !running);
        struct cb_page before;
        memcpy(&before, &cb_dma, sizeof before);
        unsigned count = submissions;
        assert(!svga_update(0, 0, 50, 25));
        svga_leave();
        assert(svga_enter(regs, 800, 600) < 0 && submissions == count && !stops);
        assert(!memcmp(&before, &cb_dma, sizeof before));
    }
    puts("Experimental SVGA 3 synthetic MMIO, CB, fence and mapping rollback checks passed");
    return 0;
}
