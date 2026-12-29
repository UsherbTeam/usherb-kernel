// SPDX-License-Identifier: GPL-2.0 OR MIT
/**************************************************************************
 *
 * Copyright 2009-2023 VMware, Inc., Palo Alto, CA., USA
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDERS, AUTHORS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 **************************************************************************/
/*
 * Copyright 1998-2021 VMware, Inc.
 * Copyright 2012-2021 VMware, Inc.
 * Copyright 2007-2014 VMware, Inc. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use, copy,
 * modify, merge, publish, distribute, sublicense, and/or sell copies
 * of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 */

/* Adapted from Linux v6.8, drivers/gpu/drm/vmwgfx/:
 * vmwgfx_cmd.c (vmw_supports_3d), vmwgfx_devcaps.c (vmw_devcaps_create),
 * vmwgfx_surface.c (vmw_surface_dma_encode), device_include/svga_reg.h
 * and svga3d_{cmd,types,devcaps}.h. Usherb uses private offscreen VRAM
 * and kernel-constructed packets. The optional SVGA 3 transport submits
 * the same restricted packets through a separate command page. */
#include "fb3d.h"
#include "arch.h"
#include "runtime.h"
#include "rtl8139.h"  /* monotonic net_millis() while interrupts are masked */
#include "string.h"

#define SVGA_CAP_GBOBJECTS 0x08000000
#define SVGA_REG_DEV_CAP 52
#define SVGA_GMR_FRAMEBUFFER ((uint32_t)-2)
#define SVGA_FIFO_FENCE 6
#define SVGA_FIFO_3D_HWVERSION 7
#define SVGA_FIFO_3D_HWVERSION_REVISED 17
#define SVGA_FIFO_3D_CAPS 32
#define SVGA3D_FIFO_CAPS_RECORD_DEVCAPS 0x100
#define SVGA_FIFO_CAP_FENCE (1 << 0)
#define SVGA_FIFO_CAP_3D_HWVERSION_REVISED (1 << 8)
#define SVGA3D_DEVCAP_3D 0
#define SVGA3D_DEVCAP_VERTEX_SHADER_VERSION 4
#define SVGA3D_DEVCAP_FRAGMENT_SHADER_VERSION 6
#define SVGA3D_DEVCAP_SURFACEFMT_A8R8G8B8 33
#define SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8 44
#define SVGA3D_DEVCAP_SURFACEFMT_Z_D24X8 45
#define SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8_INT 81
#define SVGA3DFORMAT_OP_TEXTURE 0x01
#define SVGA3DFORMAT_OP_OFFSCREEN_RENDERTARGET 0x08
#define SVGA3DFORMAT_OP_ZSTENCIL 0x40
/* Mesa 24.0.0 src/gallium/drivers/svga/include/svga3d_shaderdefs.h.
 * The VS and PS version fields use different enum scales. */
#define SVGA3DVSVERSION_20 5
#define SVGA3DPSVERSION_20 11

enum {
    SVGA_CMD_FENCE = 30,
    SVGA_3D_CMD_SURFACE_DEFINE = 1040,
    SVGA_3D_CMD_SURFACE_DESTROY = 1041,
    SVGA_3D_CMD_SURFACE_DMA = 1044,
    SVGA_3D_CMD_CONTEXT_DEFINE = 1045,
    SVGA_3D_CMD_CONTEXT_DESTROY = 1046,
    SVGA_3D_CMD_SETZRANGE = 1048,
    SVGA_3D_CMD_SETRENDERSTATE = 1049,
    SVGA_3D_CMD_SETRENDERTARGET = 1050,
    SVGA_3D_CMD_SETTEXTURESTATE = 1051,
    SVGA_3D_CMD_SETVIEWPORT = 1055,
    SVGA_3D_CMD_CLEAR = 1057,
    SVGA_3D_CMD_SHADER_DEFINE = 1059,
    SVGA_3D_CMD_SHADER_DESTROY = 1060,
    SVGA_3D_CMD_SET_SHADER = 1061,
    SVGA_3D_CMD_DRAW_PRIMITIVES = 1063,

    SVGA3D_A8R8G8B8 = 2, SVGA3D_Z_D24S8 = 9, SVGA3D_BUFFER = 37,
    SVGA3D_Z_D24S8_INT = 120, SVGA3D_Z_D24X8 = 38,
    SVGA3D_SURFACE_HINT_VERTEXBUFFER = 1 << 4,
    SVGA3D_SURFACE_HINT_TEXTURE = 1 << 5,
    SVGA3D_SURFACE_HINT_RENDERTARGET = 1 << 6,
    SVGA3D_SURFACE_HINT_DEPTHSTENCIL = 1 << 7,
    SVGA3D_WRITE_HOST_VRAM = 1, SVGA3D_READ_HOST_VRAM = 2,
    SVGA3D_RT_DEPTH = 0, SVGA3D_RT_COLOR0 = 2,
    SVGA3D_SHADERTYPE_VS = 1, SVGA3D_SHADERTYPE_PS = 2,
    SVGA3D_RS_ZENABLE = 1, SVGA3D_RS_ZWRITEENABLE = 2,
    SVGA3D_RS_BLENDENABLE = 5, SVGA3D_RS_CULLMODE = 35, SVGA3D_RS_ZFUNC = 36,
    SVGA3D_RS_COLORWRITEENABLE = 47, SVGA3D_RS_SCISSORTESTENABLE = 55,
    SVGA3D_FACE_NONE = 1, SVGA3D_CMP_LESSEQUAL = 4,
    SVGA3D_CLEAR_COLOR = 1, SVGA3D_CLEAR_DEPTH = 2,
    SVGA3D_DECLTYPE_FLOAT4 = 3, SVGA3D_DECLTYPE_D3DCOLOR = 4,
    SVGA3D_DECLUSAGE_POSITION = 0, SVGA3D_DECLUSAGE_COLOR = 10,
    SVGA3D_DECLTYPE_FLOAT2 = 1, SVGA3D_DECLUSAGE_TEXCOORD = 5,
    SVGA3D_TS_BIND_TEXTURE = 1, SVGA3D_TS_ADDRESSU = 8, SVGA3D_TS_ADDRESSV = 9,
    SVGA3D_TS_MIPFILTER = 10, SVGA3D_TS_MAGFILTER = 11, SVGA3D_TS_MINFILTER = 12,
    SVGA3D_TEX_ADDRESS_CLAMP = 3, SVGA3D_TEX_FILTER_NEAREST = 1,
    SVGA3D_PRIMITIVE_TRIANGLELIST = 1
};

enum {
    CTX3D = 1, COLOR3D = 1, DEPTH3D = 2, VB3D = 3, VS3D = 1, PS3D = 2,
    TEX_VS3D = 3, TEX_PS3D = 4, PLAIN_PAIR = 1, TEX_PAIR = 2,
    TEXTURE3D = 4, PROBE3D = 5, TEX_VERTEX_BYTES = 28,
    TEXTURE_OFFSET = FB_WINDOW - FB3D_TEX_BYTES,
    PROBE_OFFSET = TEXTURE_OFFSET - PAGE,
    VERTEX_BYTES = 20, CHECK_ROWS = 8, ONE_3D = 0x3f800000,
    VERTEX_OFFSET = (FB_MAX_BYTES + PAGE - 1) & ~(PAGE - 1u),
    PIXEL_OFFSET = VERTEX_OFFSET + 16 * PAGE,
    MAX_WORDS = FB3D_MAX_WIDTH * (FB3D_MAX_HEIGHT + CHECK_ROWS)
};

/* display.c maps the first 16 MiB when available. No scratch range
 * intersects the largest legal user mapping, even after page rounding. */
_Static_assert(((FB_MAX_BYTES + PAGE - 1) & ~(PAGE - 1u)) <= VERTEX_OFFSET &&
               (3 * FB3D_MAX_TRIANGLES + 6) * VERTEX_BYTES <= PIXEL_OFFSET - VERTEX_OFFSET &&
               (3 * FB3D_TEX_TRIANGLES + 6) * TEX_VERTEX_BYTES <= PIXEL_OFFSET - VERTEX_OFFSET &&
               PIXEL_OFFSET + MAX_WORDS * 4 <= PROBE_OFFSET, "3D VRAM layout");

struct formats3d {
    uint32_t vs, ps, color, depth, depth_int, depth_x8;
};

static int supports_depth(uint32_t value)
{
    return value != UINT32_MAX && (value & SVGA3DFORMAT_OP_ZSTENCIL);
}

/* On pre-GBOBJECTS devices capabilities are variable-length FIFO records
 * in dwords. Check the entire record before accessing a pair. Register 16
 * (SVGA_FIFO_DEAD) contains arbitrary host data, not a device error bit. */
static int legacy_3d_enabled(struct formats3d *fmt)
{
    unsigned end = SVGA_FIFO_GUEST_3D_HWVERSION;
    for (unsigned pos = SVGA_FIFO_3D_CAPS; pos < end; ) {
        unsigned length = queue[pos];
        if (length < 2 || length > end - pos) return 0;
        if (queue[pos + 1] == SVGA3D_FIFO_CAPS_RECORD_DEVCAPS) {
            if (length & 1) return 0;
            /* The 3D enable bit alone says nothing about the render
               target, depth surface or vertex/fragment programs. */
            int enabled = 0;
            for (unsigned i = pos + 2; i < pos + length; i += 2) {
                uint32_t value = queue[i + 1];
                switch (queue[i]) {
                case SVGA3D_DEVCAP_3D: enabled = value == 1; break;
                case SVGA3D_DEVCAP_VERTEX_SHADER_VERSION: fmt->vs = value; break;
                case SVGA3D_DEVCAP_FRAGMENT_SHADER_VERSION: fmt->ps = value; break;
                case SVGA3D_DEVCAP_SURFACEFMT_A8R8G8B8: fmt->color = value; break;
                case SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8: fmt->depth = value; break;
                case SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8_INT: fmt->depth_int = value; break;
                case SVGA3D_DEVCAP_SURFACEFMT_Z_D24X8: fmt->depth_x8 = value; break;
                }
            }
            return enabled;
        }
        pos += length;
    }
    return 0;
}

static int failed3d;

static uint32_t read_devcap3d(unsigned id)
{
    set(SVGA_REG_DEV_CAP, id);
    return reg(SVGA_REG_DEV_CAP);
}

static int render_caps(struct fb3d_frame *frame, unsigned *depth, int textured,
                       struct fb3d_diagnostics *info)
{
    frame->caps = frame->fifo_caps = frame->hw_version = frame->fence = 0;
    info->reason = FB3D_NO_DEVICE;
    int using_cb = 0;
#ifdef USHERB_SVGA3_EXPERIMENTAL
    using_cb = cb_regs && cb_live && cb_started && !cb_dead;
#endif
    if (!running || (!queue && !using_cb)) return -95; /* EOPNOTSUPP */
    info->vram_bytes = device.vram_bytes;
    frame->caps = reg(CAPS);
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (using_cb) {
        /* No FIFO on SVGA 3. Report the real device capabilities and zero
           FIFO bits. A fence round trip was mandatory on entry. */
        info->reason = FB3D_NO_FENCE;
        if (reg(ID) != CB_ID_3 || !cb_capable(frame->caps)) return -95;
        info->reason = FB3D_NO_3D;
        if (!(frame->caps & SVGA_CAP_3D)) return -95;
    } else
#endif
    {
        info->reason = FB3D_NO_EXTENDED_FIFO;
        if (!extended || first <= 4 * SVGA_FIFO_GUEST_3D_HWVERSION) return -95;
        frame->fifo_caps = queue[Q_CAPS];
        info->reason = FB3D_NO_3D;
        if (!(frame->caps & SVGA_CAP_3D)) return -95;
        info->reason = FB3D_NO_RESERVE;
        if (!reserve || !(frame->fifo_caps & CAP_RESERVE)) return -95;
        info->reason = FB3D_NO_FENCE;
        if (!(frame->fifo_caps & SVGA_FIFO_CAP_FENCE)) return -95;
    }
    info->reason = FB3D_LOW_VRAM;
    if (device.vram_bytes < FB_WINDOW) return -95;
    info->reason = FB3D_QUARANTINED;
    if (failed3d) return -5;

    /* As in Mesa 24.0.0 svga_format.c, the original A8R8G8B8 and D24S8
       operations are implicit when absent from a legacy capability list.
       An explicit zero or an unsupported shader version must be respected. */
    struct formats3d fmt = {.color = SVGA3DFORMAT_OP_TEXTURE |
                                      SVGA3DFORMAT_OP_OFFSCREEN_RENDERTARGET,
                            .depth = SVGA3DFORMAT_OP_ZSTENCIL};
    info->reason = FB3D_DISABLED;
    if (frame->caps & SVGA_CAP_GBOBJECTS) {
        /* Modern hardware reports capabilities through the selector.
         * No MOB mappings or DirectX command buffers are requested. */
        if (read_devcap3d(SVGA3D_DEVCAP_3D) != 1) return -95;
        fmt.vs = read_devcap3d(SVGA3D_DEVCAP_VERTEX_SHADER_VERSION);
        fmt.ps = read_devcap3d(SVGA3D_DEVCAP_FRAGMENT_SHADER_VERSION);
        fmt.color = read_devcap3d(SVGA3D_DEVCAP_SURFACEFMT_A8R8G8B8);
        fmt.depth = read_devcap3d(SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8);
        if (!supports_depth(fmt.depth)) {
            fmt.depth_int = read_devcap3d(SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8_INT);
            if (!supports_depth(fmt.depth_int))
                fmt.depth_x8 = read_devcap3d(SVGA3D_DEVCAP_SURFACEFMT_Z_D24X8);
        }
        frame->hw_version = SVGA3D_HWVERSION_WS8_B1;
    } else {
        unsigned index = (frame->fifo_caps & SVGA_FIFO_CAP_3D_HWVERSION_REVISED)
                         ? SVGA_FIFO_3D_HWVERSION_REVISED : SVGA_FIFO_3D_HWVERSION;
        frame->hw_version = queue[index];
        if (frame->hw_version < SVGA3D_HWVERSION_WS8_B1 ||
            frame->hw_version == UINT32_MAX) {
            info->reason = FB3D_BAD_PROTOCOL;
            return -95;
        }
        if (!legacy_3d_enabled(&fmt)) return -95;
    }
    info->vs = fmt.vs;
    info->ps = fmt.ps;
    info->reason = FB3D_BAD_VS;
    if (fmt.vs < SVGA3DVSVERSION_20 || fmt.vs == UINT32_MAX) return -95;
    info->reason = FB3D_BAD_PS;
    if (fmt.ps < SVGA3DPSVERSION_20 || fmt.ps == UINT32_MAX) return -95;
    info->reason = FB3D_NO_COLOR;
    if (fmt.color == UINT32_MAX || !(fmt.color & SVGA3DFORMAT_OP_OFFSCREEN_RENDERTARGET))
        return -95;
    info->reason = FB3D_NO_DEPTH;
    /* No command uses stencil. D24X8 preserves the EGL adapter's 24-bit
       depth contract when the host explicitly supports depth use. */
    if (supports_depth(fmt.depth)) *depth = SVGA3D_Z_D24S8;
    else if (supports_depth(fmt.depth_int)) *depth = SVGA3D_Z_D24S8_INT;
    else if (supports_depth(fmt.depth_x8)) *depth = SVGA3D_Z_D24X8;
    else return -95;
    info->reason = FB3D_NO_TEXTURE;
    if (textured && !(fmt.color & SVGA3DFORMAT_OP_TEXTURE)) return -95;
    info->reason = FB3D_ELIGIBLE;
    return 0;
}

/* Fixed-point inputs have at most 24 significant bits. Do not touch the user's
 * SSE/x87 state or accept arbitrary floating-point bits in the kernel. */
static uint32_t fixed3d(int n, unsigned fractional)
{
    if (!n) return 0;
    unsigned magnitude = n < 0 ? (unsigned)-n : (unsigned)n;
    unsigned high = 31u - (unsigned)__builtin_clz(magnitude);
    return ((uint32_t)(n < 0) << 31) | ((127u - fractional + high) << 23) |
           ((magnitude << (23 - high)) & 0x7fffff);
}

static uint32_t normalized(int n)
{
    return fixed3d(n, 10);
}

static void vertex3d(volatile uint32_t *v, int x, int y, int z, uint32_t rgb)
{
    v[0] = normalized(x);
    v[1] = normalized(y);
    v[2] = normalized(z);
    v[3] = ONE_3D;
    v[4] = rgb | 0xff000000u;
}

/* One mip level, one face. The size of each 3D header excludes the header.
 * Count payload bytes at compile time, so contiguous packets cannot drift. */
#define PACKET3D(id, ...) SVGA_3D_CMD_##id, sizeof((uint32_t[]){__VA_ARGS__}), __VA_ARGS__
#define SURFACE3D(sid, flags, format, w, h) \
    PACKET3D(SURFACE_DEFINE, sid, flags, format, 1,0,0,0,0,0, w,h,1)
/* vmw_surface_dma_encode, specialized to a full surface and a fixed VRAM
 * window. The suffix size and maximumOffset are bytes relative to guest.ptr. */
#define DMA3D(offset, pitch, sid, direction, w, h) \
    PACKET3D(SURFACE_DMA, SVGA_GMR_FRAMEBUFFER, offset, pitch, sid,0,0, \
             direction, 0,0,0, w,h,1, 0,0,0, 12, (pitch)*(h), 0)
#define DRAW3D(base, count) \
    PACKET3D(DRAW_PRIMITIVES, CTX3D,2,1, \
             SVGA3D_DECLTYPE_FLOAT4,0,SVGA3D_DECLUSAGE_POSITION,0, \
             VB3D,base,VERTEX_BYTES,0,0, \
             SVGA3D_DECLTYPE_D3DCOLOR,0,SVGA3D_DECLUSAGE_COLOR,0, \
             VB3D,(base)+16,VERTEX_BYTES,0,0, \
             SVGA3D_PRIMITIVE_TRIANGLELIST,count,UINT32_MAX,0,0,0,0)

#define DRAW_TEX3D(base, count) \
    PACKET3D(DRAW_PRIMITIVES, CTX3D,3,1, \
             SVGA3D_DECLTYPE_FLOAT4,0,SVGA3D_DECLUSAGE_POSITION,0, \
             VB3D,base,TEX_VERTEX_BYTES,0,0, \
             SVGA3D_DECLTYPE_D3DCOLOR,0,SVGA3D_DECLUSAGE_COLOR,0, \
             VB3D,(base)+16,TEX_VERTEX_BYTES,0,0, \
             SVGA3D_DECLTYPE_FLOAT2,0,SVGA3D_DECLUSAGE_TEXCOORD,0, \
             VB3D,(base)+20,TEX_VERTEX_BYTES,0,0, \
             SVGA3D_PRIMITIVE_TRIANGLELIST,count,UINT32_MAX,0,0,0,0)

/* Build a complete transaction before publishing anything to the FIFO. */
#define APPEND3D(...) do { \
    const uint32_t part[] = { __VA_ARGS__ }; \
    if (sizeof part > sizeof batch - size) return -5; \
    memcpy((uint8_t *)batch + size, part, sizeof part); \
    size += sizeof part; \
} while (0)

/* The display owns a single kernel context. Only constant, kernel-defined
 * programs survive a frame. Never cache client surfaces or their bindings. */
static unsigned programs3d;

static uint32_t next_fence_3d(void)
{
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_regs) return cb_next_fence();
#endif
    uint32_t value = queue[SVGA_FIFO_FENCE] + 1;
    return value ? value : 1;
}

static int issue_3d(const uint32_t *batch, unsigned bytes, uint32_t sequence)
{
#ifdef USHERB_SVGA3_EXPERIMENTAL
    if (cb_regs) return cb_issue(batch, bytes, sequence);
#endif
    unsigned required = CAP_RESERVE | SVGA_FIFO_CAP_FENCE;
    if (!reserve || (queue[Q_CAPS] & required) != required ||
        !empty() || bytes >= device.fifo_bytes - first) return -5;
    publish(batch, bytes / sizeof batch[0]);

    /* VMware's SVGA_REG_BUSY read causes synchronous host work. Check
       shared memory first and periodically drive older hosts through BUSY.
       The fence follows all DMA and destruction commands. STOP alone can
       advance before DMA completes, and BUSY is not a completion token. */
    unsigned long start = net_millis();
    out32(port, BUSY);  /* index is stable in the serialized driver */
    for (unsigned i = 0; i < (1u << 22); ++i) {
        if (queue[SVGA_FIFO_FENCE] == sequence && empty()) {
            __asm__ volatile ("mfence" ::: "memory");
            pending = 0;
            return 0;
        }
        if (!(i & 63u)) {
            if (net_millis() - start >= 250) break;
            (void)in32(port + 1);
        }
        __asm__ volatile ("pause");
    }
    return -110; /* Leave pending set. The 2D path can drain independently. */
}

#define DROP_PAIR3D(vs, ps) \
    PACKET3D(SHADER_DESTROY, CTX3D,ps,SVGA3D_SHADERTYPE_PS), \
    PACKET3D(SHADER_DESTROY, CTX3D,vs,SVGA3D_SHADERTYPE_VS)

static int destroy_context_3d(void)
{
    uint32_t batch[32];
    unsigned size = 0;
    uint32_t sequence = next_fence_3d();
    if (programs3d & TEX_PAIR) APPEND3D(DROP_PAIR3D(TEX_VS3D, TEX_PS3D));
    if (programs3d & PLAIN_PAIR) APPEND3D(DROP_PAIR3D(VS3D, PS3D));
    APPEND3D(PACKET3D(CONTEXT_DESTROY, CTX3D), SVGA_CMD_FENCE, sequence);
    return issue_3d(batch, size, sequence);
}

#undef DROP_PAIR3D

static void release_3d(void)
{
    if (!programs3d) return;
    /* Never append commands behind a timed-out batch or to a broken ring.
       Quarantine persists across VGA and display mode changes. */
    if (!running || pending || failed3d || destroy_context_3d()) failed3d = 1;
    programs3d = 0;
}

static int submit_3d(unsigned count, uint32_t background, uint32_t sequence,
                     unsigned width, unsigned height, unsigned depth, int textured)
{
    unsigned rows = height + CHECK_ROWS;
    unsigned stride = textured ? TEX_VERTEX_BYTES : VERTEX_BYTES;
    unsigned vertex_bytes = count * 3 * stride;
    unsigned total_bytes = vertex_bytes + 6 * stride;
    uint32_t batch[512];
    unsigned size = 0;
    unsigned pair = textured ? TEX_PAIR : PLAIN_PAIR;
    if (!programs3d) APPEND3D(PACKET3D(CONTEXT_DEFINE, CTX3D));
    APPEND3D(
        SURFACE3D(COLOR3D, SVGA3D_SURFACE_HINT_RENDERTARGET, SVGA3D_A8R8G8B8,
                  width,rows),
        SURFACE3D(DEPTH3D, SVGA3D_SURFACE_HINT_DEPTHSTENCIL, depth,
                  width,rows),
        SURFACE3D(VB3D, SVGA3D_SURFACE_HINT_VERTEXBUFFER, SVGA3D_BUFFER, total_bytes,1),
        DMA3D(VERTEX_OFFSET, total_bytes, VB3D, SVGA3D_WRITE_HOST_VRAM, total_bytes,1),
        PACKET3D(SETRENDERTARGET, CTX3D,SVGA3D_RT_COLOR0,COLOR3D,0,0),
        PACKET3D(SETRENDERTARGET, CTX3D,SVGA3D_RT_DEPTH,DEPTH3D,0,0),
        PACKET3D(SETZRANGE, CTX3D,0,ONE_3D),
        PACKET3D(SETRENDERSTATE, CTX3D,
                 SVGA3D_RS_ZENABLE,1, SVGA3D_RS_ZWRITEENABLE,1,
                 SVGA3D_RS_ZFUNC,SVGA3D_CMP_LESSEQUAL,
                 SVGA3D_RS_CULLMODE,SVGA3D_FACE_NONE,
                 SVGA3D_RS_SCISSORTESTENABLE,0, SVGA3D_RS_BLENDENABLE,0,
                 SVGA3D_RS_COLORWRITEENABLE,15)
    );
    if (textured) {
        /* Shader Model 2.0 tokens follow Mesa 24.0.0 svga3d_shaderdefs.h.
         * v0 -> oPos, v1 -> oD0, v2.xy -> oT0.xy. The pixel shader
         * samples s0 at t0 then multiplies the result by diffuse color. */
        APPEND3D(
            SURFACE3D(TEXTURE3D, SVGA3D_SURFACE_HINT_TEXTURE, SVGA3D_A8R8G8B8,
                      FB3D_TEX_EDGE,FB3D_TEX_EDGE),
            SURFACE3D(PROBE3D, SVGA3D_SURFACE_HINT_TEXTURE, SVGA3D_A8R8G8B8,2,2),
            DMA3D(TEXTURE_OFFSET, FB3D_TEX_EDGE * 4, TEXTURE3D,
                  SVGA3D_WRITE_HOST_VRAM, FB3D_TEX_EDGE,FB3D_TEX_EDGE),
            DMA3D(PROBE_OFFSET, 8, PROBE3D, SVGA3D_WRITE_HOST_VRAM,2,2)
        );
        if (!(programs3d & pair)) APPEND3D(
            PACKET3D(SHADER_DEFINE, CTX3D,TEX_VS3D,SVGA3D_SHADERTYPE_VS,
                     0xfffe0200, 0x0200001f,0x80000000,0x900f0000,
                     0x0200001f,0x8000000a,0x900f0001,
                     0x0200001f,0x80000005,0x900f0002,
                     0x02000001,0xc00f0000,0x90e40000,
                     0x02000001,0xd00f0000,0x90e40001,
                     0x02000001,0xe0030000,0x90e40002, 0x0000ffff),
            PACKET3D(SHADER_DEFINE, CTX3D,TEX_PS3D,SVGA3D_SHADERTYPE_PS,
                     0xffff0200, 0x0200001f,0x80000000,0x900f0000,
                     0x0200001f,0x80000000,0xb0030000,
                     0x0200001f,0x90000000,0xa00f0800,
                     0x03000042,0x800f0000,0xb0e40000,0xa0e40800,
                     0x03000005,0x800f0000,0x80e40000,0x90e40000,
                     0x02000001,0x800f0800,0x80e40000, 0x0000ffff)
        );
    } else if (!(programs3d & pair)) {
        APPEND3D(
            /* vs_2_0: dcl_position v0, dcl_color v1, mov oPos,v0, mov oD0,v1 */
            PACKET3D(SHADER_DEFINE, CTX3D,VS3D,SVGA3D_SHADERTYPE_VS,
                     0xfffe0200, 0x0200001f,0x80000000,0x900f0000,
                     0x0200001f,0x8000000a,0x900f0001,
                     0x02000001,0xc00f0000,0x90e40000,
                     0x02000001,0xd00f0000,0x90e40001, 0x0000ffff),
            /* ps_2_0: dcl v0, mov oC0,v0 */
            PACKET3D(SHADER_DEFINE, CTX3D,PS3D,SVGA3D_SHADERTYPE_PS,
                     0xffff0200, 0x0200001f,0x80000000,0x900f0000,
                     0x02000001,0x800f0800,0x90e40000, 0x0000ffff)
        );
    }
    APPEND3D(
        PACKET3D(SET_SHADER, CTX3D,SVGA3D_SHADERTYPE_VS,textured ? TEX_VS3D : VS3D),
        PACKET3D(SET_SHADER, CTX3D,SVGA3D_SHADERTYPE_PS,textured ? TEX_PS3D : PS3D),
        PACKET3D(SETVIEWPORT, CTX3D,0,0,width,rows),
        PACKET3D(CLEAR, CTX3D,SVGA3D_CLEAR_COLOR | SVGA3D_CLEAR_DEPTH,
                 background,ONE_3D,0, 0,0,width,rows),
        PACKET3D(SETVIEWPORT, CTX3D,0,0,width,height)
    );
    if (textured) {
        APPEND3D(
            PACKET3D(SETTEXTURESTATE, CTX3D,
                     0,SVGA3D_TS_BIND_TEXTURE,TEXTURE3D,
                     0,SVGA3D_TS_ADDRESSU,SVGA3D_TEX_ADDRESS_CLAMP,
                     0,SVGA3D_TS_ADDRESSV,SVGA3D_TEX_ADDRESS_CLAMP,
                     0,SVGA3D_TS_MIPFILTER,0,
                     0,SVGA3D_TS_MAGFILTER,SVGA3D_TEX_FILTER_NEAREST,
                     0,SVGA3D_TS_MINFILTER,SVGA3D_TEX_FILTER_NEAREST),
            DRAW_TEX3D(0,count),
            PACKET3D(SETVIEWPORT, CTX3D,0,height,width,CHECK_ROWS),
            PACKET3D(SETTEXTURESTATE, CTX3D,0,SVGA3D_TS_BIND_TEXTURE,PROBE3D),
            DRAW_TEX3D(vertex_bytes,2),
            PACKET3D(SETTEXTURESTATE, CTX3D,0,SVGA3D_TS_BIND_TEXTURE,UINT32_MAX)
        );
    } else {
        APPEND3D(
            DRAW3D(0,count),
            PACKET3D(SETVIEWPORT, CTX3D,0,height,width,CHECK_ROWS),
            DRAW3D(vertex_bytes,2)
        );
    }
    APPEND3D(
        DMA3D(PIXEL_OFFSET, 4 * width, COLOR3D, SVGA3D_READ_HOST_VRAM,
              width,rows),
        PACKET3D(SET_SHADER, CTX3D,SVGA3D_SHADERTYPE_PS,UINT32_MAX),
        PACKET3D(SET_SHADER, CTX3D,SVGA3D_SHADERTYPE_VS,UINT32_MAX),
        PACKET3D(SETRENDERTARGET, CTX3D,SVGA3D_RT_DEPTH,UINT32_MAX,0,0),
        PACKET3D(SETRENDERTARGET, CTX3D,SVGA3D_RT_COLOR0,UINT32_MAX,0,0)
    );
    if (textured) {
        APPEND3D(PACKET3D(SURFACE_DESTROY, PROBE3D),
                 PACKET3D(SURFACE_DESTROY, TEXTURE3D));
    }
    APPEND3D(
        PACKET3D(SURFACE_DESTROY, VB3D),
        PACKET3D(SURFACE_DESTROY, DEPTH3D),
        PACKET3D(SURFACE_DESTROY, COLOR3D),
        SVGA_CMD_FENCE, sequence
    );
    _Static_assert(sizeof batch < MIN_RING, "SVGA3D batch must fit an empty ring");
    int rc = issue_3d(batch, size, sequence);
    if (!rc) programs3d |= pair;
    return rc;
}

#undef APPEND3D
#undef DRAW_TEX3D
#undef DRAW3D
#undef DMA3D
#undef SURFACE3D
#undef PACKET3D

/* Use ordinary user buffers. Exclude both display aliases explicitly,
   including callers holding a separate, valid framebuffer mapping. */
static int render_memory(unsigned long addr, unsigned long bytes, int writing)
{
    if (!addr || bytes > UINTPTR_MAX - addr ||
        (addr < FB_USER + FB_WINDOW && addr + bytes > FB_USER) ||
        (addr < FB_KERNEL + FB_WINDOW && addr + bytes > FB_KERNEL)) return 0;
    return writing ? user_writable(addr, bytes) : user_ok(addr, bytes);
}

/* The VRAM mapping is uncached. Check both alpha bytes with a single
 * naturally aligned x86-64 load. No vector or floating-point state is used. */
typedef uint64_t pixel_pair3d __attribute__((__may_alias__));
_Static_assert(!(PIXEL_OFFSET & 7), "aligned SVGA readback");

/* Rendering and copy-out are synchronous on the single CPU. Native uses
   the same snapshot for validation and delivery, avoiding a second read
   of uncached VRAM. The small console build keeps its original path. */
#ifdef USHERB_SVGA_TEST
static _Alignas(8) uint32_t readback3d[FB3D_MAX_WIDTH * FB3D_MAX_HEIGHT];
#elif defined(NATIVE_DESKTOP)
_Static_assert(FB3D_MAX_WIDTH * FB3D_MAX_HEIGHT * 4 <= NATIVE_SVGA_SIZE_MIB * (1UL << 20),
               "SVGA readback before frame metadata");
static uint32_t *const readback3d = (void *)(NATIVE_SVGA_MIB * (1UL << 20));
#endif

static const void *snapshot_3d(const volatile uint32_t *pixels, unsigned count)
{
    const volatile pixel_pair3d *pairs = (const volatile pixel_pair3d *)pixels;
    const uint64_t alpha = 0xff000000ff000000ULL;
    if (!count || count > FB3D_MAX_WIDTH * FB3D_MAX_HEIGHT) return NULL;
    for (unsigned i = 0; i < count / 2; ++i) {
        uint64_t value = pairs[i];
        if ((value & alpha) != alpha) return NULL;
#if defined(USHERB_SVGA_TEST) || defined(NATIVE_DESKTOP)
        ((pixel_pair3d *)readback3d)[i] = value;
#endif
    }
    if (count & 1) {
        uint32_t value = pixels[count - 1];
        if ((value >> 24) != 255) return NULL;
#if defined(USHERB_SVGA_TEST) || defined(NATIVE_DESKTOP)
        readback3d[count - 1] = value;
#endif
    }
#if defined(USHERB_SVGA_TEST) || defined(NATIVE_DESKTOP)
    return readback3d;
#else
    return (const void *)pixels;
#endif
}

static int render_frame(struct fb3d_frame *frame, unsigned width, unsigned height,
                        unsigned depth, int sized, const struct fb3d_texture *tex)
{
    unsigned limit = tex ? FB3D_TEX_TRIANGLES : sized ? FB3D_MAX_TRIANGLES : FB3D_TRIANGLES;
    if (frame->count > limit) return -22;
    if (tex) {
        if (tex->tex_width != FB3D_TEX_EDGE || tex->tex_height != FB3D_TEX_EDGE)
            return -22;
        if (!render_memory(tex->texels, FB3D_TEX_BYTES, 0)) return -14;
    }
    unsigned stride = tex ? sizeof(struct fb3d_tex_vertex) :
                      sized ? sizeof(struct fb3d_clip_vertex) : sizeof(struct fb3d_vertex);
    unsigned words = (tex ? TEX_VERTEX_BYTES : VERTEX_BYTES) / 4;
    unsigned pixels = width * height;
    unsigned vertex_count = frame->count * 3;
    if (!render_memory(frame->vertices, vertex_count * stride, 0) ||
        !render_memory(frame->pixels, pixels * 4, 1)) return -14;
    if (pending && !sync_fifo()) return -16;
    pending = 0;
    if (!empty()) return -5;
    volatile uint32_t *vram3d = (volatile uint32_t *)display_pixels();
    if (!vram3d) return -5;
    volatile uint32_t *upload = vram3d + VERTEX_OFFSET / 4;
    volatile uint32_t *output = vram3d + PIXEL_OFFSET / 4;
    for (unsigned i = 0; i < vertex_count; ++i) {
        const void *src = (const void *)(frame->vertices + i * stride);
        volatile uint32_t *dst = upload + i * words;
        if (sized) {
            /* Preserve clip w for perspective-correct interpolation. Integer
               limits keep NaNs, infinities and untrusted shader code out. */
            struct fb3d_tex_vertex input;
            memcpy(&input, src, tex ? sizeof input : sizeof input.clip);
            struct fb3d_clip_vertex v = input.clip;
            if (tex) {
                if ((uint32_t)input.u > 65536 || (uint32_t)input.v > 65536) return -22;
                dst[5] = fixed3d(input.u, 16);
                dst[6] = fixed3d(input.v, 16);
            }
            if (v.x < -FB3D_CLIP_LIMIT || v.x > FB3D_CLIP_LIMIT ||
                v.y < -FB3D_CLIP_LIMIT || v.y > FB3D_CLIP_LIMIT ||
                v.z < -FB3D_CLIP_LIMIT || v.z > FB3D_CLIP_LIMIT ||
                v.w <= 0 || v.w > FB3D_CLIP_LIMIT) return -22;
            dst[0] = fixed3d(v.x, 16);
            dst[1] = fixed3d(v.y, 16);
            dst[2] = fixed3d(v.z, 16);
            dst[3] = fixed3d(v.w, 16);
            dst[4] = v.rgb | 0xff000000u;
        } else {
            struct fb3d_vertex v;
            memcpy(&v, src, sizeof v);
            if (v.x < -1024 || v.x > 1024 || v.y < -1024 || v.y > 1024 ||
                v.z < 0 || v.z > 1024) return -22;
            vertex3d(dst, v.x, v.y, v.z, v.rgb);
        }
    }
    uint32_t sequence = next_fence_3d();
    uint32_t background = frame->background | 0xff000000u;
    /* Draw near, then far, into the private eight-row viewport. A clear,
       a stale buffer, or an implementation ignoring depth must all fail. */
    uint32_t marker = background ^ (0x0080ff55u ^ (sequence & 0x7fffu));
    if (tex) {
        volatile uint32_t *atlas = vram3d + TEXTURE_OFFSET / 4;
        for (unsigned i = 0; i < FB3D_TEX_BYTES / 4; ++i) {
            uint32_t pixel;
            memcpy(&pixel, (const void *)(tex->texels + 4 * i), 4);
            atlas[i] = pixel | 0xff000000u;
        }
        /* The caller doesn't supply the hidden texture. White near vertices
           must sample texel (1,1) and black far vertices must fail depth.
           A pass-through shader or a missing sampler cannot pass the test. */
        if (marker == 0xff000000u || marker == 0xffffffffu) marker ^= 0x00336699u;
        volatile uint32_t *probe = vram3d + PROBE_OFFSET / 4;
        probe[0] = marker ^ 0x00ff0000u;
        probe[1] = marker ^ 0x0000ff00u;
        probe[2] = marker ^ 0x000000ffu;
        probe[3] = marker;
    }
    uint32_t far = marker ^ 0x00ffffffu;
    for (unsigned i = 0; i < 2; ++i) {
        volatile uint32_t *p = upload + words * (vertex_count + 3 * i);
        unsigned z = i ? 768 : 256;
        uint32_t color = i ? far : marker;
        if (tex) color = i ? 0xff000000u : 0xffffffffu;
        vertex3d(p,             -1024,-1024,z,color);
        vertex3d(p + words,      1024,-1024,z,color);
        vertex3d(p + 2 * words,     0, 1024,z,color);
        if (tex)
            for (unsigned j = 0; j < 3; ++j)
                p[j * words + 5] = p[j * words + 6] = 0x3f400000; /* 0.75 */
    }
    /* Clear old data before any DMA so a short write cannot expose a
       previous client's frame. The marker has a nonzero alpha byte. */
    memset((void *)output, 0, width * (height + CHECK_ROWS) * 4);
    int rc = submit_3d(frame->count, background, sequence, width, height, depth, tex != NULL);
    unsigned check = (height + CHECK_ROWS / 2) * width;
    if (!rc && (output[check + width / 2] != marker ||
                output[check + 2] != background)) rc = -5;
    /* The clear and every vertex carry alpha 255, the pixel shader passes
       it through and blending is disabled. A zero left by the pre-DMA wipe
       proves an incomplete copy, even if the hidden depth probe passed.
       Validate the whole visible image before touching caller memory. */
    const void *verified = rc ? NULL : snapshot_3d(output, pixels);
    if (!rc && !verified) rc = -5;
    if (rc) {
        /* A bad readback with a completed fence permits orderly teardown.
           On timeout release_3d submits nothing. Never retry failed work. */
        release_3d();
        failed3d = 1;
        return rc;
    }
    /* The completed fence and mfence above precede this packed copy.
       string.c uses rep movsq and handles unaligned destinations and tails.
       Never expose the hidden probe rows or the unused part of the window. */
    memcpy((void *)frame->pixels, verified, pixels * 4);
    frame->fence = sequence;
    return 0;
}

static int render_request(unsigned long arg, int abi)
{
    struct fb3d_texture request = {.view = {.width = FB3D_EDGE, .height = FB3D_EDGE}};
    struct fb3d_frame *frame = &request.view.frame;
    unsigned bytes = abi == 2 ? sizeof request : abi == 1 ? sizeof request.view : sizeof *frame;
    if (!render_memory(arg, bytes, 0) || !render_memory(arg, bytes, 1)) return -14;
    memcpy(&request, (const void *)arg, bytes);
    unsigned depth = 0;
    struct fb3d_diagnostics info = {0};
    int rc = render_caps(frame, &depth, abi == 2, &info);
    if (abi == 2 && !frame->count) request.diagnostics = info;
    if (!rc && frame->count) {
        unsigned w = request.view.width, h = request.view.height;
        if (w < 64 || w > FB3D_MAX_WIDTH || h < 64 || h > FB3D_MAX_HEIGHT)
            rc = -22;
        /* Do not overwrite part of the image with the returned status. */
        else if (frame->pixels >= arg ? frame->pixels - arg < bytes
                                      : arg - frame->pixels < 4 * w * h)
            rc = -22;
        else
            rc = render_frame(frame, w, h, depth, abi != 0, abi == 2 ? &request : NULL);
    }
    memcpy((void *)arg, &request, bytes);
    return rc;
}

int svga_render_ioctl(unsigned long arg)
{
    return render_request(arg, 0);
}

int svga_render_size_ioctl(unsigned long arg)
{
    return render_request(arg, 1);
}

int svga_render_tex_ioctl(unsigned long arg)
{
    return render_request(arg, 2);
}
