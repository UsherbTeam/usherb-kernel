/* SPDX-License-Identifier: GPL-2.0-only */
/* Deterministic FIFO contract test, not a graphics backend or GPU result. */
#include <assert.h>
#include <stdio.h>
#define USHERB_SVGA_TEST
#include "../svga.c"

static uint32_t registers[64], ring[4096], vram[FB_WINDOW / 4];
static uint32_t pixels[FB3D_BYTES / 4];
static struct fb3d_vertex vertices[3 * FB3D_TRIANGLES];
static struct fb3d_frame frame;
static unsigned selected, devcap, batches, updates, kicks;
static uint32_t last_update[4];
enum behavior { COMPLETE, NO_READBACK, BAD_DEPTH, PARTIAL_READBACK, NO_FENCE };
static enum behavior behavior;

int user_ok(unsigned long addr, unsigned long bytes)
{
    return (addr == (uintptr_t)&frame && bytes == sizeof frame) ||
           (addr == (uintptr_t)vertices && bytes <= sizeof vertices);
}

int user_writable(unsigned long addr, unsigned long bytes)
{
    return (addr == (uintptr_t)&frame && bytes == sizeof frame) ||
           (addr == (uintptr_t)pixels && bytes == sizeof pixels);
}

volatile unsigned char *display_pixels(void)
{
    return (volatile unsigned char *)vram;
}

static uint32_t pop_word(void)
{
    unsigned stop = ring[3];
    assert(stop != ring[2] && stop >= PAGE && stop < sizeof ring);
    ring[3] = stop + 4 == sizeof ring ? PAGE : stop + 4;
    return ring[stop / 4];
}

static void consume(void)
{
    unsigned draws = 0, surfaces = 0, upload = 0, readback = 0;
    unsigned shaders = 0, destroyed = 0;
    uint32_t background = 0;
    assert(!ring[14]);
    while (ring[2] != ring[3]) {
        unsigned cmd = pop_word();
        if (cmd == 1) {
            for (unsigned i = 0; i < 4; ++i) last_update[i] = pop_word();
            ++updates;
            continue;
        }
        if (cmd == 30) {
            assert(draws == 2 && surfaces == 3 && upload && readback &&
                   destroyed == 3 && shaders == 2);
            uint32_t seq = pop_word();
            assert(seq && seq != ring[6] && ring[2] == ring[3]);
            if (behavior != NO_FENCE) ring[6] = seq;
            ++batches;
            return;
        }
        unsigned bytes = pop_word();
        uint32_t b[32] = {0};
        assert(bytes && !(bytes & 3) && bytes <= sizeof b);
        for (unsigned j = 0; j < bytes / 4; ++j) b[j] = pop_word();
        switch (cmd) {
        case 1040: /* one face and one mip */
            assert(bytes == 48 && b[3] == 1 && b[11] == 1);
            ++surfaces;
            break;
        case 1041:
            assert(bytes == 4);
            ++destroyed;
            break;
        case 1044: /* guest, host, direction, box, suffix */
            assert(bytes == 76 && b[0] == 0xfffffffe && b[12] == 1);
            assert(b[16] == 12 && b[17] == b[2] * b[11] && b[18] == 0);
            if (b[6] == 1) {
                assert(b[1] == (15u << 20) && b[3] == 3 && b[11] == 1);
                assert(b[10] == (3 * frame.count + 6) * 20 && b[2] == b[10]);
                upload = b[2];
            } else {
                assert(b[6] == 2 && draws == 2 && b[1] == (15u << 20) + 4096);
                assert(b[3] == 1 && b[10] == 256 && b[11] == 264 && b[2] == 1024);
                readback = 1;
                if (behavior != NO_READBACK) {
                    uint32_t *target = vram + b[1] / 4;
                    uint32_t *probe = vram + (15u << 18) + 15 * frame.count;
                    assert(probe[2] == 0x3e800000 && probe[17] == 0x3f400000);
                    assert(probe[4] != background && probe[4] != probe[19]);
                    /* Leave a hole in the visible frame while writing both
                       check pixels and completing the device fence. */
                    for (unsigned k = 0; k < b[10] * b[11]; ++k) {
                        if (behavior == PARTIAL_READBACK && k == 128 * 256 + 7) continue;
                        target[k] = background;
                    }
                    target[0] = 0xffabcdef;
                    target[260 * 256 + 2] = background;
                    target[260 * 256 + 128] = probe[behavior == BAD_DEPTH ? 19 : 4];
                }
            }
            break;
        case 1057:
            assert(bytes == 36 && b[1] == 3 && b[7] == 256 && b[8] == 264);
            background = b[2];
            break;
        case 1059:
            assert((b[2] == 1 && b[3] == 0xfffe0200) ||
                   (b[2] == 2 && b[3] == 0xffff0200));
            assert(b[bytes / 4 - 1] == 0xffff);
            ++shaders;
            break;
        case 1063: /* two vertex declarations, one nonindexed range */
            assert(bytes == 112 && b[1] == 2 && b[2] == 1 && b[21] == 1);
            assert(b[8] == (draws ? 60 * frame.count : 0));
            assert(b[17] == b[8] + 16 && b[9] == 20 && b[18] == 20);
            assert(b[22] == (draws ? 2 : frame.count) && b[23] == UINT32_MAX);
            assert(b[8] + 60 * b[22] <= upload);
            ++draws;
            break;
        case 1045: case 1046: case 1048: case 1049: case 1050:
        case 1055: case 1060: case 1061:
            break;
        default: assert(!"unexpected FIFO command");
        }
    }
}

static uint32_t in32(uint16_t p)
{
    assert(p == port + 1);
    return selected == 52 ? devcap : registers[selected];
}

static void out32(uint16_t p, uint32_t value)
{
    if (p == port) { assert(value < 64); selected = value; return; }
    assert(p == port + 1);
    registers[selected] = value;
    if (selected == 21 && value) { ++kicks; consume(); }
}

static int request(void) { return svga_render_ioctl((uintptr_t)&frame); }

int main(void)
{
    assert(normalized(-1024) == 0xbf800000 && normalized(0) == 0);
    assert(normalized(1024) == 0x3f800000 && normalized(1) == 0x3a800000);
    assert(svga_render_ioctl(0) == -14);
    assert(svga_render_ioctl(UINTPTR_MAX - 2) == -14);
    assert(svga_render_ioctl(FB_USER) == -14);
    assert(svga_render_ioctl(FB_KERNEL) == -14);
    assert(request() == -95);
    port = 0x1050;
    device = (struct svga_info){0,0,sizeof ring,sizeof vram};
    queue = ring;
    first = ring[0] = PAGE;
    ring[1] = sizeof ring;
    next = ring[2] = ring[3] = sizeof ring - 4; /* force header wrap */
    mode_width = 800;
    mode_height = 600;
    running = extended = reserve = 1;
    ring[4] = CAP_RESERVE | SVGA_FIFO_CAP_FENCE;
    registers[CAPS] = EXTENDED_FIFO;
    assert(request() == -95 && !batches);
    registers[CAPS] |= SVGA_CAP_3D;
    ring[7] = 0x20000;
    assert(request() == -95);
    ring[4] |= 1 << 8;
    ring[17] = 0x20001;
    ring[4] |= 1 << 10;
    ring[16] = UINT32_MAX; /* reserved for arbitrary host data */
    ring[32] = 257;
    assert(request() == -95);
    ring[32] = 3;
    ring[33] = 0x100;
    assert(request() == -95);
    ring[32] = 4;
    ring[34] = 0;
    ring[35] = 0;
    assert(request() == -95);
    ring[35] = 1;
    assert(!request() && !frame.fence && !batches);
    registers[CAPS] |= SVGA_CAP_GBOBJECTS;
    assert(request() == -95);
    devcap = 1;
    ring[4] &= ~1u;
    assert(request() == -95);
    ring[4] |= 1;
    device.vram_bytes = 8u << 20;
    assert(request() == -95);
    device.vram_bytes = sizeof vram;
    frame.count = FB3D_TRIANGLES + 1;
    assert(request() == -22);
    frame.count = FB3D_TRIANGLES;
    assert(request() == -14);
    frame.vertices = (uintptr_t)vertices;
    frame.pixels = (uintptr_t)&frame;
    assert(request() == -22);
    frame.pixels = (uintptr_t)pixels;
    vertices[0].x = -1025;
    assert(request() == -22 && !batches);
    vertices[0].x = 0;
    ring[6] = UINT32_MAX;
    assert(!request() && batches == 1 && frame.fence == 1);
    assert(pixels[0] == 0xffabcdef && empty());
    frame.count = 1;
    assert(!request() && batches == 2 && frame.fence == 2);
    for (behavior = NO_READBACK; behavior <= NO_FENCE; ++behavior) {
        failed3d = 0; /* simulate a fresh guest */
        pixels[0] = 0;
        pixels[128 * 256 + 7] = 0x19387f4c;
        assert(request() == (behavior == NO_FENCE ? -110 : -5));
        assert(!frame.fence && !pixels[0] && failed3d);
        assert(pixels[128 * 256 + 7] == 0x19387f4c);
        assert(request() == -5);
        assert(svga_update(0,0,800,600));
    }
    assert(updates == 4 && batches == 6);
    mode_width = 2560;
    mode_height = 1440;
    next = ring[2] = ring[3] = sizeof ring - 12;
    struct damage_box clips[] = {{0, 0, 1024, 1}, {1536, 1439, 2560, 1440}};
    unsigned before = kicks;
    assert(!svga_update_many(clips, SVGA_MAX_RECTS + 1));
    assert(!svga_update(UINT32_MAX, 0, 2, 1));
    ++clips[1].right;
    assert(!svga_update_many(clips, 2) && empty() && updates == 4);
    --clips[1].right;
    registers[BUSY] = 1;
    assert(!svga_update_many(clips, 2) && kicks == before);
    registers[BUSY] = 0;
    assert(svga_update_many(clips, 2) && kicks == before + 1 && updates == 6);
    assert(empty() && last_update[0] == 1536 && last_update[1] == 1439 &&
           last_update[2] == 1024 && last_update[3] == 1);
    puts("SVGA3D mocked FIFO packet, fence, readback and 2D batch checks passed");
    return 0;
}
