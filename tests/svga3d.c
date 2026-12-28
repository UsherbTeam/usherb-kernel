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
enum behavior { COMPLETE, NO_READBACK, BAD_DEPTH, PARTIAL_READBACK, NO_FENCE, BAD_UV, NO_SAMPLER };
static enum behavior behavior;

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
    unsigned shaders = 0, destroyed = 0, views = 0;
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
            assert(draws == 2 && views == 3 && surfaces == 3 + 2 * sampling &&
                   upload && readback && destroyed == surfaces && shaders == 2 &&
                   textures == 2 * sampling && bound == (sampling ? UINT32_MAX : 0));
            uint32_t seq = pop_word();
            assert(seq && seq != ring[6] && ring[2] == ring[3]);
            if (behavior != NO_FENCE) ring[6] = seq;
            ++batches;
            return;
        }
        unsigned bytes = pop_word();
        uint32_t b[48] = {0};
        assert(bytes && !(bytes & 3) && bytes <= sizeof b);
        for (unsigned j = 0; j < bytes / 4; ++j) b[j] = pop_word();
        switch (cmd) {
        case 1040: /* one face and one mip */
            assert(bytes == 48 && b[3] == 1 && b[11] == 1);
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
            assert(bytes == 4);
            ++destroyed;
            break;
        case 1044: /* guest, host, direction, box, suffix */
            assert(bytes == 76 && b[0] == 0xfffffffe && b[12] == 1);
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
            ++shaders;
            break;
        case 1063: {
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
        case 1045: case 1046: case 1048: case 1049: case 1050:
        case 1060: case 1061:
            break;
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

static int sized_request(void)
{
    return svga_render_size_ioctl((uintptr_t)&sized);
}

static int texture_request(void)
{
    return svga_render_tex_ioctl((uintptr_t)&tex);
}

static int request(void) { return svga_render_ioctl((uintptr_t)&frame); }

int main(void)
{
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
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_3D);
    extended = 0;
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_EXTENDED_FIFO);
    extended = 1;
    registers[CAPS] |= SVGA_CAP_3D;
    ring[7] = 0x20000;
    assert(request() == -95);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_BAD_PROTOCOL);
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
    assert(request() == -95 && !failed3d && !batches && !kicks);
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_DEPTH);
    devcaps[44] = 64;
    assert(!request() && !frame.fence);
    reserve = 0;
    assert(texture_request() == -95 && tex.diagnostics.reason == FB3D_NO_RESERVE);
    reserve = 1;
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
    assert(!request() && batches == 2 && frame.fence == 2);
    for (behavior = NO_READBACK; behavior <= NO_FENCE; ++behavior) {
        failed3d = 0; /* simulate a fresh guest */
        pixels[0] = 0;
        pixels[128 * 256 + 7] = 0x19387f4c;
        assert(request() == (behavior == NO_FENCE ? -110 : -5));
        assert(!frame.fence && !pixels[0] && failed3d);
        assert(pixels[128 * 256 + 7] == 0x19387f4c);
        assert(request() == -5);
        assert(texture_request() == -5 && tex.diagnostics.reason == FB3D_QUARANTINED);
        assert(svga_update(0,0,800,600));
    }
    assert(updates == 4 && batches == 6);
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
    for (behavior = BAD_UV; behavior <= NO_SAMPLER; ++behavior) {
        failed3d = 0;
        image[0] = 0x1234;
        assert(texture_request() == -5 && failed3d && !active_frame->fence);
        assert(image[0] == 0x1234 && empty());
    }
    puts("SVGA3D mock texture DMA, sampling, depth and stale-data rejection passed");
    puts("SVGA3D mocked FIFO packet, fence, readback and 2D batch checks passed");
    return 0;
}
