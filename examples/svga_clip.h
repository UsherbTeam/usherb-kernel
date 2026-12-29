/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared by the opt-in EGL adapter and the X11 game's native render path. */
#ifndef USHERB_SVGA_CLIP_H
#define USHERB_SVGA_CLIP_H
#include "../fb3d.h"

static inline int clip_fixed(float value)
{
    return (int)(value * 65536 + (value < 0 ? -0.5f : 0.5f));
}

static inline uint32_t svga_color(const float c[3])
{
    uint32_t rgb = 0;
    for (unsigned k = 0; k < 3; ++k)
        rgb = (rgb << 8) | (unsigned)(c[k] * 255 + 0.5f);
    return rgb;
}

static inline int svga_clip_vertex(struct fb3d_clip_vertex *out, const float p[3],
                                   const float c[3], const float *matrix, int depth)
{
    float v[] = {p[0], p[1], p[2], 1};
    if (matrix)
        for (unsigned k = 0; k < 4; ++k)
            v[k] = matrix[k] * p[0] + matrix[k+4] * p[1] +
                   matrix[k+8] * p[2] + matrix[k+12];
    /* Convert GLES clip depth [-w,w] to SVGA [0,w]. The device
       performs the homogeneous divide and interpolates vertex color. */
    v[2] = depth ? (v[2] + v[3]) * 0.5f : 0;
    for (unsigned k = 0; k < 4; ++k)
        if (!(v[k] >= -128 && v[k] <= 128)) return 0;
    if (v[3] < 1.0f/65536) return 0;
    for (unsigned k = 0; k < 3; ++k)
        if (!(c[k] >= 0 && c[k] <= 1)) return 0;
    *out = (struct fb3d_clip_vertex){
        clip_fixed(v[0]), clip_fixed(v[1]), clip_fixed(v[2]), clip_fixed(v[3]), svga_color(c)
    };
    return 1;
}

#endif
