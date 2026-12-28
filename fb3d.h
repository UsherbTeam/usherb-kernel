/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_FB3D_H
#define USHERB_FB3D_H
#include <stdint.h>

/* The render node only exists on VMware SVGA II and requires an existing
 * display owner. It cannot change video modes, map or read scanout. */
#define USHERB_3D_DEVICE "/dev/usherb3d"

/* _IOWR('U', 2, struct fb3d_frame), on an O_RDWR render fd or writable /dev/fb0.
 * Zero triangles queries capabilities only. Success on a nonempty frame
 * means that a device fence and the hidden depth test both passed. */
#define USHERB_FB_3D 0xc0285502u
#define FB3D_EDGE 256u
#define FB3D_BYTES (4u * FB3D_EDGE * FB3D_EDGE)
#define FB3D_TRIANGLES 64u

struct fb3d_vertex {
    int32_t x, y, z; /* x, y in [-1024,1024], y up. z in [0,1024], near=0 */
    uint32_t rgb;    /* 0x00RRGGBB */
};

struct fb3d_frame {
    uint32_t count, background;
    uint64_t vertices; /* user pointer to 3 * count vertices */
    uint64_t pixels;   /* user pointer to FB3D_BYTES of packed BGRX output */
    uint32_t caps, fifo_caps, hw_version, fence; /* outputs */
};

_Static_assert(sizeof(struct fb3d_frame) == 40 && sizeof(struct fb3d_vertex) == 16,
               "Usherb 3D request");
/* _IOWR('U', 3, struct fb3d_frame_size). Kept separate from the original
 * 256x256 ABI. The vertex buffer holds 3*count homogeneous clip vertices.
 * Output is width*height tightly packed BGRX pixels, top row first. */
#define USHERB_FB_3D_SIZE 0xc0305503u
#define FB3D_MAX_WIDTH 800u
#define FB3D_MAX_HEIGHT 600u
#define FB3D_MAX_TRIANGLES 1024u
#define FB3D_CLIP_LIMIT (128 * 65536)

struct fb3d_clip_vertex {
    /* Signed 16.16 clip coordinates, positive w. SVGA clips z to [0,w]. */
    int32_t x, y, z, w;
    uint32_t rgb;
};

struct fb3d_frame_size {
    struct fb3d_frame frame;
    uint32_t width, height; /* each at least 64 for a nonempty frame */
};

_Static_assert(sizeof(struct fb3d_frame_size) == 48 &&
               sizeof(struct fb3d_clip_vertex) == 20, "Sized 3D request");

/* _IOWR('U', 4, struct fb3d_texture). Same output and clip coordinates
 * as USHERB_FB_3D_SIZE. The vertex buffer holds 3*count fb3d_tex_vertex.
 * One opaque 64x64 atlas, nearest sampling with edge clamp, no mipmaps. */
#define USHERB_FB_3D_TEX 0xc0405504u
#define FB3D_TEX_EDGE 64u
#define FB3D_TEX_BYTES (4u * FB3D_TEX_EDGE * FB3D_TEX_EDGE)
#define FB3D_TEX_TRIANGLES 768u
struct fb3d_tex_vertex {
    struct fb3d_clip_vertex clip;
    int32_t u, v; /* normalized 16.16 in [0,65536], (0,0) at first texel */
};
/* The final 16 bytes are output-only for a zero-count USHERB_FB_3D_TEX
 * capability query. Refill the texel pointer and dimensions before drawing.
 * A reason of ELIGIBLE only permits a draw attempt, it proves no rendering. */
enum fb3d_reason {
    FB3D_UNKNOWN, FB3D_ELIGIBLE, FB3D_NO_DEVICE, FB3D_NO_3D,
    FB3D_NO_EXTENDED_FIFO, FB3D_NO_RESERVE, FB3D_NO_FENCE, FB3D_LOW_VRAM,
    FB3D_QUARANTINED, FB3D_BAD_PROTOCOL, FB3D_DISABLED, FB3D_BAD_VS, FB3D_BAD_PS,
    FB3D_NO_COLOR, FB3D_NO_DEPTH, FB3D_NO_TEXTURE
};
struct fb3d_diagnostics {
    uint32_t reason, vram_bytes, vs, ps; /* raw SVGA3D version enums */
};
struct fb3d_texture {
    struct fb3d_frame_size view;
    union {
        struct {
            uint64_t texels; /* user pointer to 4096 packed 0x00RRGGBB words */
            uint32_t tex_width, tex_height; /* both FB3D_TEX_EDGE */
        };
        struct fb3d_diagnostics diagnostics;
    };
};
_Static_assert(sizeof(struct fb3d_texture) == 64 &&
               sizeof(struct fb3d_tex_vertex) == 28, "Textured 3D request");
#endif
