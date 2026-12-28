/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_SVGA_TEXTURE_H
#define USHERB_SVGA_TEXTURE_H
/* One tightly scoped GLES shader pair shared by the adapter and example.
   The adapter recognizes these token sequences, it does not compile GLSL. */
static const char svga_texture_vs[] =
    "attribute vec3 position; attribute vec3 color; attribute vec2 uv;"
    "uniform mat4 mvp; varying lowp vec3 tint; varying mediump vec2 coord;"
    "void main(){ gl_Position=mvp*vec4(position,1.0); tint=color; coord=uv; }";
static const char svga_texture_ps[] =
    "uniform lowp sampler2D atlas; varying lowp vec3 tint; varying mediump vec2 coord;"
    "void main(){ gl_FragColor=texture2D(atlas,coord)*vec4(tint,1.0); }";
#endif
