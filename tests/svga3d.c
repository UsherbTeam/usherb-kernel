/* SPDX-License-Identifier: GPL-2.0-only */
/* Deterministic FIFO contract test, not a graphics backend or GPU result. */
#include <assert.h>
#include <stdio.h>
#define USHERB_SVGA_TEST
#include "../svga.c"

static uint32_t registers[64];
static _Alignas(8) uint32_t vram[FB_WINDOW / 4];
static _Alignas(4096) uint32_t ring[4096];
static uint32_t pixels[FB3D_BYTES / 4];
static struct fb3d_vertex vertices[3 * FB3D_TRIANGLES];
static struct fb3d_frame frame;
static struct fb3d_frame_size sized;
static struct fb3d_texture tex;
static struct fb3d_tex_vertex textured[3 * FB3D_TEX_TRIANGLES];
static uint32_t atlas[FB3D_TEX_BYTES / 4];
static struct fb3d_clip_vertex clip[3 * FB3D_MAX_TRIANGLES];
static uint32_t image[800 * 600];
static unsigned want_width = 256, want_height = 256;
static struct fb3d_frame *active_frame = &frame;
static unsigned selected, batches, updates, kicks;
static uint32_t devcaps[82];
static unsigned want_depth = 9;
static uint32_t last_update[4];
enum behavior { COMPLETE, NO_READBACK, BAD_DEPTH, PARTIAL_READBACK, NO_FENCE,
                BAD_UV, NO_SAMPLER, DELAYED_FENCE, NO_STOP, NO_RETIRE_FENCE, PARTIAL_LAST };
static enum behavior behavior;
static unsigned contexts, retirements, shader_defines, shader_destroys;
static unsigned host_context, live_shaders, negotiations, busy_reads;
static uint32_t delayed_fence;
static unsigned long clock_ms;

unsigned long net_millis(void) { return clock_ms++; }

int user_ok(unsigned long addr, unsigned long bytes)
{
    return (addr == (uintptr_t)&frame && bytes == sizeof frame) ||
           (addr == (uintptr_t)&sized && bytes == sizeof sized) ||
           (addr == (uintptr_t)&tex && bytes == sizeof tex) ||
           (addr == (uintptr_t)atlas && bytes == sizeof atlas) ||
           (addr == (uintptr_t)textured && bytes <= sizeof textured) ||
           (addr == (uintptr_t)clip && bytes <= sizeof clip) ||
           (addr == (uintptr_t)vertices && bytes <= sizeof vertices);
}

int user_writable(unsigned long addr, unsigned long bytes)
{
    return (addr == (uintptr_t)&frame && bytes == sizeof frame) ||
           (addr == (uintptr_t)&sized && bytes == sizeof sized) ||
           (addr == (uintptr_t)&tex && bytes == sizeof tex) ||
           (addr == (uintptr_t)image && bytes == 4 * want_width * want_height) ||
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
    unsigned sampling = active_frame == &tex.view.frame;
    unsigned stride = sampling ? 28 : 20;
    unsigned bound = 0, textures = 0;
    unsigned destroyed = 0, views = 0, retired = 0;
    unsigned targets = 0, stages = 0, states = 0, range_set = 0;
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
            assert(!targets && !stages);
            if (retired) {
                assert(!host_context && !live_shaders && !surfaces && !draws);
                ++retirements;
            } else {
                assert(host_context && draws == 2 && views == 3 && surfaces == 3 + 2 * sampling &&
                       upload && readback && destroyed == surfaces && states && range_set &&
                       textures == 2 * sampling && bound == (sampling ? UINT32_MAX : 0));
                ++batches;
            }
            unsigned before_seq = ring[3];
            uint32_t seq = pop_word();
            assert(seq && seq != ring[6] && ring[2] == ring[3]);
            if (retired ? behavior != NO_RETIRE_FENCE : behavior != NO_FENCE) {
                if (!retired && behavior == DELAYED_FENCE) delayed_fence = seq;
                else ring[6] = seq;
            }
            if (!retired && behavior == NO_STOP) ring[3] = before_seq;
            return;
        }
        unsigned bytes = pop_word();
        uint32_t b[48] = {0};
        assert(bytes && !(bytes & 3) && bytes <= sizeof b);
        for (unsigned j = 0; j < bytes / 4; ++j) b[j] = pop_word();
        switch (cmd) {
        case 1040: /* one face and one mip */
            assert(host_context && bytes == 48 && b[3] == 1 && b[11] == 1);
            for (unsigned j = 4; j < 9; ++j) assert(!b[j]);
            assert(b[0] == surfaces + 1);
            if (b[0] == 1) assert(b[1] == 64 && b[2] == 2);
            if (b[0] == 2) assert(b[1] == 128 && b[2] == want_depth);
            if (b[0] == 3) assert(b[1] == 16 && b[2] == 37 && b[10] == 1);
            else if (b[0] > 3) {
                unsigned edge = b[0] == 4 ? 64 : 2;
                assert(sampling && b[1] == 32 && b[2] == 2 && b[9] == edge && b[10] == edge);
            } else assert(b[9] == want_width && b[10] == want_height + 8);
            ++surfaces;
            break;
        case 1041:
            assert(readback && !stages && !targets && (!sampling || bound == UINT32_MAX));
            assert(bytes == 4 && b[0] == surfaces - destroyed);
            ++destroyed;
            break;
        case 1044: /* guest, host, direction, box, suffix */
            assert(bytes == 76 && b[0] == 0xfffffffe && b[12] == 1);
            assert(!b[4] && !b[5] && !b[7] && !b[8] && !b[9] &&
                   !b[13] && !b[14] && !b[15]);
            assert(b[16] == 12 && b[17] == b[2] * b[11] && b[18] == 0);
            if (b[6] == 1 && b[3] >= 4) {
                unsigned edge = textures ? 2 : 64;
                assert(sampling && b[3] == 4 + textures && upload);
                assert(b[2] == edge * 4 && b[10] == edge && b[11] == edge);
                assert(b[1] == sizeof vram - (textures ? 20480 : 16384));
                if (!textures) {
                    for (unsigned j = 0; j < edge * edge; ++j)
                        assert(vram[b[1] / 4 + j] == (atlas[j] | 0xff000000u));
                }
                ++textures;
            } else if (b[6] == 1) {
                assert(b[1] == 14745600 && b[3] == 3 && b[11] == 1);
                assert(b[10] == (3 * active_frame->count + 6) * stride && b[2] == b[10]);
                upload = b[2];
            } else {
                assert(b[6] == 2 && draws == 2 && b[1] == 14745600 + 65536);
                assert(b[3] == 1 && b[10] == want_width && b[11] == want_height + 8 &&
                       b[2] == 4 * want_width && b[1] + b[17] <= sizeof vram);
                readback = 1;
                if (behavior != NO_READBACK) {
                    uint32_t *target = vram + b[1] / 4;
                    unsigned tri = 3 * stride / 4;
                    uint32_t *probe = vram + 14745600 / 4 + tri * active_frame->count;
                    assert(probe[2] == 0x3e800000 && probe[tri+2] == 0x3f400000);
                    assert(probe[4] != probe[tri+4]);
                    uint32_t marker = probe[behavior == BAD_DEPTH ? tri+4 : 4];
                    if (sampling) {
                        assert(probe[4] == 0xffffffffu && probe[tri+4] == 0xff000000u);
                        for (unsigned j = 0; j < 6; ++j)
                            assert(probe[j * 7 + 5] == 0x3f400000 && probe[j * 7 + 6] == 0x3f400000);
                        const uint32_t *sample = vram + (sizeof vram - 20480) / 4;
                        if (behavior != NO_SAMPLER)
                            marker &= sample[behavior == BAD_UV ? 0 : 3];
                    }
                    /* Leave a hole in the visible frame while writing both
                       check pixels and completing the device fence. */
                    for (unsigned k = 0; k < b[10] * b[11]; ++k) {
                        if (behavior == PARTIAL_READBACK && k == 128 * 256 + 7) continue;
                        if (behavior == PARTIAL_LAST && k + 1 == want_width * want_height) continue;
                        target[k] = background;
                    }
                    target[0] = 0xffabcdef;
                    target[(want_height + 4) * want_width + 2] = background;
                    target[(want_height + 4) * want_width + want_width / 2] = marker;
                }
            }
            break;
        case 1051:
            assert(sampling && b[0] == 1 && !b[1] && b[2] == 1 && textures == 2);
            bound = b[3];
            if (!draws) {
                assert(bytes == 76 && bound == 4);
                const uint32_t states[] = {0,8,3, 0,9,3, 0,10,0, 0,11,1, 0,12,1};
                for (unsigned j = 0; j < 15; ++j) assert(b[4 + j] == states[j]);
            } else assert(bytes == 16 && bound == (draws == 1 ? 5 : UINT32_MAX));
            break;
        case 1057:
            assert(bytes == 36 && b[1] == 3 && b[7] == want_width && b[8] == want_height + 8);
            background = b[2];
            break;
        case 1059:
            assert(host_context && b[0] == 1 && b[1] == b[2] + 2 * sampling);
            assert((b[2] == 1 && b[3] == 0xfffe0200) ||
                   (b[2] == 2 && b[3] == 0xffff0200));
            assert(b[bytes / 4 - 1] == 0xffff);
            if (sampling && b[2] == 1) {
                assert(bytes == 92 && b[11] == 0x80000005 && b[12] == 0x900f0002);
                assert(b[20] == 0xe0030000 && b[21] == 0x90e40002);
            }
            if (sampling && b[2] == 2) {
                assert(bytes == 100 && b[9] == 0xb0030000 && b[11] == 0x90000000);
                assert(b[12] == 0xa00f0800 && b[13] == 0x03000042 && b[15] == 0xb0e40000);
                assert(b[16] == 0xa0e40800 && b[17] == 0x03000005 && b[20] == 0x90e40000);
            }
            assert(!(live_shaders & (1u << b[1])));
            live_shaders |= 1u << b[1];
            ++shader_defines;
            break;
        case 1063: {
            assert(targets == 5 && stages == 6 && states && range_set);
            unsigned range = sampling ? 30 : 21;
            assert(bytes == 4 * (range + 7) && b[1] == 2 + sampling && b[2] == 1 && b[range] == 1);
            assert(b[8] == (draws ? 3 * stride * active_frame->count : 0));
            assert(b[17] == b[8] + 16 && b[9] == stride && b[18] == stride);
            if (sampling) {
                assert(bound == 4 + draws && b[21] == 1 && b[23] == 5 && b[25] == 3);
                assert(b[26] == b[8] + 20 && b[27] == stride);
            }
            assert(b[range+1] == (draws ? 2 : active_frame->count) && b[range+2] == UINT32_MAX);
            assert(b[8] + 3 * stride * b[range+1] <= upload);
            ++draws;
            break;
        }
        case 1045: /* context definition, once per display lifetime */
            assert(!host_context && !live_shaders && bytes == 4 && b[0] == 1);
            host_context = 1;
            ++contexts;
            break;
        case 1046:
            assert(host_context && !live_shaders && bytes == 4 && b[0] == 1);
            host_context = 0;
            retired = 1;
            break;
        case 1048:
            assert(bytes == 12 && b[0] == 1 && !b[1] && b[2] == 0x3f800000);
            range_set = 1;
            break;
        case 1049: {
            const uint32_t expected[] = {1, 1,1, 2,1, 36,4, 35,1, 55,0, 5,0, 47,15};
            assert(bytes == sizeof expected && !memcmp(b, expected, bytes));
            states = 1;
            break;
        }
        case 1050: { /* bind, then detach both targets before freeing any surface */
            assert(bytes == 20 && b[0] == 1 && (b[1] == 2 || !b[1]) && !b[3] && !b[4]);
            unsigned bit = 1u << b[1];
            if (b[2] == UINT32_MAX) {
                assert(readback && (targets & bit));
                targets &= ~bit;
            } else {
                assert(!draws && !(targets & bit) && b[2] == (b[1] ? 1u : 2u));
                targets |= bit;
            }
            break;
        }
        case 1060:
            assert(host_context && !draws && bytes == 12 && b[0] == 1);
            assert(b[1] >= 1 && b[1] <= 4 && b[2] == ((b[1] - 1) % 2 + 1));
            assert(live_shaders & (1u << b[1]));
            live_shaders &= ~(1u << b[1]);
            ++shader_destroys;
            break;
        case 1061: {
            assert(bytes == 12 && b[0] == 1 && (b[1] == 1 || b[1] == 2));
            unsigned bit = 1u << b[1];
            if (b[2] == UINT32_MAX) {
                assert(readback && (stages & bit));
                stages &= ~bit;
            } else {
                assert(!draws && !(stages & bit) && b[2] == b[1] + 2 * sampling);
                assert(live_shaders & (1u << b[2]));
                stages |= bit;
            }
            break;
        }
        case 1055:
            assert(bytes == 20 && b[0] == 1 && !b[1] && b[3] == want_width);
            assert(b[2] == (views == 2 ? want_height : 0));
            assert(b[4] == (!views ? want_height + 8 : views == 1 ? want_height : 8));
            ++views;
            break;
        default: assert(!"unexpected FIFO command");
        }
    }
}

/* Synthetic PCI config space. This host test cannot issue real I/O. */
static int probing;
static uint32_t pci_selector, pci_id;
static unsigned pci_messages, class_reads;
#define SAVED_SELECTOR 0x80007824u
#define DISPLAY_SLOT 0x80000800u

static void pci_command(unsigned address, uint16_t command)
{
    (void)address;
    (void)command;
    assert(!"PCI command write during identification");
}

void console_write(const char *s)
{
    assert(probing && pci_selector == SAVED_SELECTOR && !pci_messages);
    if (!strcmp(s, "PCI 15ad:0405 VMware SVGA II detected. 3D has not been tested.\n"))
        pci_messages = 2;
    else if (!strcmp(s, "PCI 15ad:0406 VMware SVGA 3 detected. This adapter is unsupported.\n"))
        pci_messages = 3;
    else assert(!"unexpected PCI diagnostic");
}

static uint32_t in32(uint16_t p)
{
    if (probing) {
        if (p == PCI_ADDRESS) return pci_selector;
        assert(p == PCI_DATA);
        if (pci_selector == DISPLAY_SLOT) return pci_id;
        if (pci_selector & 255) {
            /* Only an SVGA II function is eligible for a VGA class check. */
            assert(pci_id == 0x040515adu && pci_selector == DISPLAY_SLOT + 8);
            ++class_reads;
            return 0x03800000u; /* non-VGA, no BAR reads permitted */
        }
        return UINT32_MAX;
    }
    assert(p == port + 1);
    if (selected == 22 && delayed_fence && ++busy_reads == 4) {
        ring[6] = delayed_fence;
        delayed_fence = 0;
    }
    if (selected == 52) {
        assert(registers[52] < 82);
        return devcaps[registers[52]];
    }
    return registers[selected];
}

static void out32(uint16_t p, uint32_t value)
{
    if (probing) {
        assert(p == PCI_ADDRESS);
        pci_selector = value;
        return;
    }
    if (p == port) { assert(value < 64); selected = value; return; }
    assert(p == port + 1);
    registers[selected] = value;
    if (selected == 20 && value) {
        /* The host samples the guest protocol exactly at CONFIG_DONE. */
        assert(registers[1] == 1 && ring[0] == PAGE && ring[1] == sizeof ring);
        assert(ring[2] == PAGE && ring[3] == PAGE && !ring[17]);
        if ((registers[17] & 0xc000) == 0xc000) {
            assert(ring[288] == 0x20001);
            ring[17] = 0x20001;
            ++negotiations;
        } else assert(!ring[288]);
    }
    if (selected == 21 && value) { ++kicks; consume(); }
}

static void check_pci(uint32_t id, unsigned expected)
{
    struct svga_info info = {0};
    probing = 1;
    pci_selector = SAVED_SELECTOR;
    pci_id = id;
    pci_messages = class_reads = 0;
    assert(svga_probe(&info) == -1 && !port && !queue);
    assert(pci_selector == SAVED_SELECTOR && pci_messages == expected);
    assert(class_reads == (expected == 2 ? 1u : 0u));
    probing = 0;
}

static void enter_mode(unsigned width, unsigned height, uint32_t caps)
{
    assert(!queue && !running && !programs3d && !registers[ENABLE]);
    registers[ID] = ID_2;
    registers[MAX_WIDTH] = 2560;
    registers[MAX_HEIGHT] = 1440;
    registers[CAPS] = caps;
    registers[PITCH] = 4 * width;
    registers[RED] = 0xff0000;
    registers[GREEN] = 0xff00;
    registers[BLUE] = 0xff;
    registers[FB_SIZE] = 4 * width * height;
    registers[VRAM_SIZE] = sizeof vram;
    first = PAGE;
    extended = !!(caps & EXTENDED_FIFO);
    ring[4] = extended ? 0x141 : 0; /* revised version, reserve, fence */
    ring[17] = ring[288] = 0;
    assert(!svga_enter(ring, width, height) && running && empty());
    assert(registers[CONFIG_DONE] == 1 && mode_width == width && mode_height == height);
}

static int sized_request(void)
{
    return svga_render_size_ioctl((uintptr_t)&sized);
}

static int texture_request(void)
{
    return svga_render_tex_ioctl((uintptr_t)&tex);
}

static int request(void) { return svga_render_ioctl((uintptr_t)&frame); }

static void snapshot_test(void)
{
    volatile uint32_t *src = vram + PIXEL_OFFSET / 4;
    unsigned n = FB3D_MAX_WIDTH * FB3D_MAX_HEIGHT;
    for (unsigned i = 0; i < n; ++i) src[i] = 0xff000000u | i;
    assert(!snapshot_3d(src, n + 1) && !snapshot_3d(src, 0));
    const uint32_t *frozen = snapshot_3d(src, n);
    assert(frozen && frozen != src);
    for (unsigned i = 0; i < n; ++i) src[i] = 0;
    for (unsigned i = 0; i < n; ++i) assert(frozen[i] == (0xff000000u | i));
    for (unsigned i = 0; i < 7; ++i) src[i] = 0xff327bc4u;
    assert(!snapshot_3d(src, 8));
    frozen = snapshot_3d(src, 7);
    src[6] = 0;
    assert(frozen && frozen[6] == 0xff327bc4u);
    assert(!snapshot_3d(src, 7));
    puts("SVGA3D single-read snapshot, odd tail and capacity checks passed");
}

int main(void)
{
    snapshot_test();
    check_pci(0x04061234u, 0); /* another vendor */
    check_pci(0x040615adu, 3); /* unsupported MMIO adapter */
    check_pci(0x040515adu, 2); /* SVGA II, deliberately wrong PCI class */
    assert(normalized(-1024) == 0xbf800000 && normalized(0) == 0);
    assert(normalized(1024) == 0x3f800000 && normalized(1) == 0x3a800000);
    assert(svga_render_ioctl(0) == -14);
    assert(svga_render_ioctl(UINTPTR_MAX - 2) == -14);
    assert(svga_render_ioctl(FB_USER) == -14);
    assert(svga_render_ioctl(FB_KERNEL) == -14);
    assert(request() == -95);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_DEVICE);
    port = 0x1050;
    device = (struct svga_info){0,0,sizeof ring,sizeof vram};
    enter_mode(800, 600, 0);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_EXTENDED_FIFO);
    svga_leave();
    enter_mode(800, 600, EXTENDED_FIFO);
    assert(request() == -95 && !batches);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_3D);
    svga_leave();
    enter_mode(800, 600, EXTENDED_FIFO | SVGA_CAP_3D);
    assert(negotiations == 1 && ring[17] == 0x20001);
    unsigned idle_kicks = kicks;
    next = ring[2] = ring[3] = sizeof ring - 4; /* force header wrap */
    ring[4] &= ~(1u << 8);
    ring[7] = 0x20000;
    assert(request() == -95);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_BAD_PROTOCOL);
    ring[4] |= 1 << 8;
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
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_DISABLED);
    ring[35] = 1;
    assert(request() == -95); /* no shader versions */
    ring[32] = 8;
    ring[36] = 4;
    ring[37] = 5;  /* VS 2.0 */
    ring[38] = 6;
    ring[39] = 9;  /* PS 1.4 */
    assert(request() == -95);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_BAD_PS &&
           tex.diagnostics.vs == 5 && tex.diagnostics.ps == 9);
    ring[39] = 11; /* PS 2.0, default legacy color/depth ops */
    assert(!request() && !frame.fence && !batches);
    assert(!texture_request() && !tex.view.frame.fence); /* implicit legacy texture op */
    ring[32] = 10;
    ring[40] = 33;
    ring[41] = 1; /* A8R8G8B8 sampled only */
    assert(request() == -95);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_COLOR);
    ring[41] = 8;
    assert(!request());
    assert(texture_request() == -95); /* target only */
    assert(tex.diagnostics.reason == FB3D_NO_TEXTURE);
    ring[40] = 44;
    ring[41] = 0;
    assert(request() == -95 && !failed3d);
    ring[32] = 12;
    ring[42] = 45; /* explicit legacy D24X8 */
    ring[43] = 64;
    assert(!request() && !frame.fence);
    ring[43] = UINT32_MAX;
    assert(request() == -95);
    registers[CAPS] |= SVGA_CAP_GBOBJECTS;
    assert(request() == -95);
    devcaps[0] = 1;
    devcaps[4] = 3;
    devcaps[6] = 11;
    devcaps[33] = 8;
    devcaps[44] = 64;
    assert(request() == -95); /* VS 1.1 cannot execute vs_2_0 */
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_BAD_VS);
    devcaps[4] = 5;
    devcaps[6] = UINT32_MAX;
    assert(request() == -95);
    devcaps[6] = 11;
    devcaps[33] = 1;
    assert(request() == -95);
    devcaps[33] = 8;
    devcaps[44] = 0;
    assert(request() == -95 && !failed3d && !batches && kicks == idle_kicks);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_DEPTH);
    devcaps[44] = 64;
    assert(!request() && !frame.fence);
    reserve = 0;
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_RESERVE);
    reserve = 1;
    ring[4] &= ~0x40u;
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_RESERVE);
    ring[4] |= 0x40u;
    ring[4] &= ~1u;
    assert(request() == -95);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_FENCE);
    ring[4] |= 1;
    device.vram_bytes = 8u << 20;
    assert(request() == -95);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_LOW_VRAM &&
           tex.diagnostics.vram_bytes == (8u << 20));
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
    behavior = DELAYED_FENCE;
    assert(!request() && batches == 2 && frame.fence == 2);
    assert(busy_reads == 4 && !delayed_fence && !pending);
    assert(contexts == 1 && shader_defines == 2 && !shader_destroys && !retirements);
    for (behavior = NO_READBACK; behavior <= NO_FENCE; ++behavior) {
        failed3d = 0; /* simulate a fresh guest */
        pixels[0] = 0;
        pixels[128 * 256 + 7] = 0x19387f4c;
        unsigned prior = kicks + !!pending; /* a pending 2D batch drains first */
        unsigned long then = clock_ms;
        assert(request() == (behavior == NO_FENCE ? -110 : -5));
        assert(!frame.fence && !pixels[0] && failed3d && !programs3d);
        if (behavior == NO_FENCE) {
            assert(pending && kicks == prior + 1 && clock_ms - then >= 250);
            assert(host_context && live_shaders); /* no unsafe teardown */
        } else {
            assert(!host_context && !live_shaders && !pending && kicks == prior + 2);
        }
        assert(pixels[128 * 256 + 7] == 0x19387f4c);
        assert(request() == -5);
        assert(texture_request() == -5 && tex.diagnostics.reason == FB3D_QUARANTINED);
        assert(svga_update(0,0,800,600));
    }
    assert(updates == 4 && batches == 6);
    host_context = live_shaders = 0; /* simulated reboot after NO_FENCE */
    /* Sized clip coordinates preserve w. Both the largest frame and an
       odd pitch must fit after the QHD scanout and before the aperture end. */
    failed3d = 0;
    behavior = COMPLETE;
    active_frame = &sized.frame;
    assert(!sized_request() && !sized.frame.fence && batches == 6);
    assert(svga_render_size_ioctl((uintptr_t)&frame) == -14);
    sized.width = want_width = 800;
    sized.height = want_height = 600;
    sized.frame.count = FB3D_MAX_TRIANGLES + 1;
    sized.frame.vertices = (uintptr_t)clip;
    sized.frame.pixels = (uintptr_t)image;
    assert(sized_request() == -22);
    --sized.frame.count;
    ++sized.width;
    assert(sized_request() == -22);
    --sized.width;
    sized.height = UINT32_MAX;
    assert(sized_request() == -22);
    sized.height = 63;
    assert(sized_request() == -22);
    sized.height = 600;
    sized.frame.pixels = (uintptr_t)&sized + 44;
    assert(sized_request() == -22);
    sized.frame.pixels = UINT64_MAX - 100;
    assert(sized_request() == -14);
    sized.frame.pixels = (uintptr_t)image;
    assert(sized_request() == -22 && batches == 6); /* w = 0 */
    for (unsigned i = 0; i < 3 * FB3D_MAX_TRIANGLES; ++i) clip[i].w = 2 * 65536;
    clip[0].x = FB3D_CLIP_LIMIT + 1;
    assert(sized_request() == -22 && !sized.frame.fence && batches == 6);
    clip[0].x = -65536;
    vram[FB_MAX_BYTES / 4 - 1] = 0xaaff00aa;
    assert(!sized_request() && batches == 7 && sized.frame.fence);
    assert(vram[FB_MAX_BYTES / 4 - 1] == 0xaaff00aa &&
           vram[FB_MAX_BYTES / 4] == 0xbf800000 &&
           vram[FB_MAX_BYTES / 4 + 3] == 0x40000000);
    assert(image[0] == 0xffabcdef && image[800 * 600 - 1] == 0xff000000);
    devcaps[44] = 0;
    devcaps[81] = 64; /* only the alternate 24/8 format permits depth use */
    want_depth = 120;
    sized.width = want_width = 513;
    sized.height = want_height = 257;
    sized.frame.count = 1;
    image[513 * 257] = 0x12345678;
    assert(!sized_request() && batches == 8 && image[513 * 257] == 0x12345678);
    assert(empty());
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
    pending = 1; /* simulate previously published 2D work */
    registers[BUSY] = 1;
    assert(!svga_update_many(clips, 2) && kicks == before);
    registers[BUSY] = 0;
    assert(svga_update_many(clips, 2) && kicks == before + 1 && updates == 6);
    assert(empty() && last_update[0] == 1536 && last_update[1] == 1439 &&
           last_update[2] == 1024 && last_update[3] == 1);
    /* Exercise the final byte of a 16 MiB aperture without touching QHD. */
    active_frame = &tex.view.frame;
    assert(texture_request() == -95 && !failed3d);
    devcaps[33] = 9;
    devcaps[44] = UINT32_MAX; /* invalid primary depth record, valid alternate */
    assert(!texture_request() && !active_frame->fence);
    assert(tex.diagnostics.reason == FB3D_ELIGIBLE &&
           tex.diagnostics.vram_bytes == sizeof vram && !failed3d);
    assert(svga_render_tex_ioctl((uintptr_t)&sized) == -14);
    tex.view.width = want_width = 800;
    tex.view.height = want_height = 600;
    tex.tex_width = tex.tex_height = 64;
    tex.texels = (uintptr_t)atlas;
    active_frame->count = FB3D_TEX_TRIANGLES + 1;
    active_frame->vertices = (uintptr_t)textured;
    active_frame->pixels = (uintptr_t)image;
    assert(texture_request() == -22);
    --active_frame->count;
    --tex.tex_width;
    assert(texture_request() == -22);
    ++tex.tex_width;
    tex.texels = UINT64_MAX - 100;
    assert(texture_request() == -14);
    tex.texels = FB_USER;
    assert(texture_request() == -14);
    tex.texels = (uintptr_t)atlas;
    active_frame->pixels = (uintptr_t)&tex + 63;
    assert(texture_request() == -22);
    active_frame->pixels = (uintptr_t)image;
    for (unsigned i = 0; i < 3 * FB3D_TEX_TRIANGLES; ++i) textured[i].clip.w = 65536;
    textured[0].u = -1;
    assert(texture_request() == -22);
    textured[0].u = 65536;
    textured[1].v = 65537;
    assert(texture_request() == -22 && batches == 8);
    textured[1].v = 32768;
    for (unsigned i = 0; i < 4096; ++i) atlas[i] = i * 0x015e45bu;
    assert(!texture_request() && active_frame->fence && batches == 9);
    assert(vram[14745600 / 4 + 5] == 0x3f800000 && vram[14745600 / 4 + 13] == 0x3f000000);
    assert(vram[14745600 / 4 - 1] == 0xaaff00aa && image[0] == 0xffabcdef);
    /* Alternate two client requests with different sizes and programs.
       No per-frame surface can survive the fence, and each program should
       have been defined only once in this display lifetime. */
    unsigned old_shaders = shader_defines, old_contexts = contexts;
    unsigned old_retired = retirements, old_destroyed = shader_destroys;
    assert(live_shaders == 0x1e && programs3d == 3);
    uint32_t previous = active_frame->fence;
    for (unsigned i = 0; i < 12; ++i) {
        active_frame = &sized.frame;
        want_width = sized.width;
        want_height = sized.height;
        active_frame->background = 0x405060 + i;
        assert(!sized_request() && active_frame->fence != previous && empty());
        assert(image[1] == (0xff405060u + i));
        previous = active_frame->fence;
        active_frame = &tex.view.frame;
        want_width = tex.view.width;
        want_height = tex.view.height;
        atlas[0] ^= 0x00ffffff;
        assert(!texture_request() && active_frame->fence != previous && empty());
        assert(image[1] == 0xff000000);
        previous = active_frame->fence;
    }
    assert(shader_defines == old_shaders && contexts == old_contexts);
    assert(svga_update(0,0,800,600)); /* queued 2D work before teardown */
    svga_leave();
    assert(!failed3d && !queue && !pending && !running && !programs3d);
    assert(!registers[CONFIG_DONE] && !registers[ENABLE] && !host_context && !live_shaders);
    assert(retirements == old_retired + 1 && shader_destroys == old_destroyed + 4);
    assert(texture_request() == -95 && !active_frame->fence);
    /* A new display owner must renegotiate and rebuild the context. */
    uint32_t modern = EXTENDED_FIFO | SVGA_CAP_3D | SVGA_CAP_GBOBJECTS;
    enter_mode(1024, 768, modern);
    assert(negotiations == 2);
    devcaps[81] = 0;
    devcaps[45] = 1; /* D24X8 sample-only cannot serve as depth */
    assert(texture_request() == -95 && !host_context);
    devcaps[45] = 64;
    want_depth = 38;
    assert(!texture_request() && active_frame->fence);
    assert(contexts == old_contexts + 1 && shader_defines == old_shaders + 2);
    assert(live_shaders == 0x18 && programs3d == 2);
    for (behavior = BAD_UV; behavior <= NO_SAMPLER; ++behavior) {
        failed3d = 0;
        image[0] = 0x1234;
        assert(texture_request() == -5 && failed3d && !active_frame->fence);
        assert(image[0] == 0x1234 && empty() && !host_context && !live_shaders);
    }
    /* A missing final unpaired pixel in an odd-sized frame fails before
       the caller receives even the first byte. */
    failed3d = 0;
    behavior = PARTIAL_LAST;
    active_frame = &sized.frame;
    want_width = sized.width;
    want_height = sized.height;
    image[0] = 0x4400;
    image[513 * 257 - 1] = 0x5500;
    assert(sized_request() == -5 && failed3d && !active_frame->fence);
    assert(image[0] == 0x4400 && image[513 * 257 - 1] == 0x5500);
    active_frame = &tex.view.frame;
    want_width = tex.view.width;
    want_height = tex.view.height;
    /* A completed fence without a drained FIFO is insufficient. */
    failed3d = 0;
    behavior = COMPLETE;
    assert(!texture_request() && active_frame->fence);
    behavior = NO_STOP;
    before = kicks;
    image[0] = 0xa5;
    assert(texture_request() == -110 && !active_frame->fence && failed3d);
    assert(image[0] == 0xa5 && pending && !empty() && !programs3d && kicks == before + 1);
    ring[3] = ring[2]; /* the host finally drains after the timeout */
    assert(svga_update(0,0,800,600));
    svga_leave();
    host_context = live_shaders = 0; /* simulated device reset */
    enter_mode(800, 600, modern);
    assert(texture_request() == -5 && !active_frame->fence); /* still quarantined */
    failed3d = 0; /* simulate a fresh guest */
    behavior = NO_RETIRE_FENCE;
    assert(!texture_request() && active_frame->fence);
    svga_leave();
    assert(failed3d && !queue && !running && !programs3d && !registers[ENABLE]);
    puts("SVGA3D mock negotiation, context lifetime and delayed fence checks passed");
    puts("SVGA3D mock texture DMA, sampling, depth and stale-data rejection passed");
    puts("SVGA3D mocked FIFO packet, fence, readback and 2D batch checks passed");
    return 0;
}
