/* SPDX-License-Identifier: GPL-2.0-only */
/* Host-only request checker. The marker pixels below are test fixtures,
 * not a rasterizer. This file must never be linked into the guest. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../fb3d.h"

static int mode(const char *name)
{
    const char *selected = getenv("USHERB_SVGA_MOCK");
    return selected && !strcmp(selected, name);
}

static int render_open(const char *path, int flags)
{
    assert(!strcmp(path, USHERB_3D_DEVICE));
    assert(flags == (O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    return mode("absent") ? -1 : 17;
}

static int render_close(int fd)
{
    assert(fd == 17);
    return 0;
}

static int render_ioctl(int fd, unsigned long op, void *arg)
{
    static unsigned calls;
    struct fb3d_frame_size *r = arg;
    struct fb3d_frame *f = &r->frame;
    assert(fd == 17 && op == USHERB_FB_3D_SIZE && !f->fence);
    if (!f->count) {
        assert(!f->vertices && !f->pixels && !calls);
        if (mode("query-fence")) f->fence = 1;
        return mode("unsupported") ? -1 : 0;
    }
    const struct fb3d_clip_vertex *v = (const void *)(uintptr_t)f->vertices;
    uint32_t *pixels = (void *)(uintptr_t)f->pixels;
    assert(calls < 2 && f->count == 1 && f->background == 0x666666);
    assert(r->width == 300 && r->height == 300);
    int sign = calls ? -1 : 1;
    assert(v[0].x == -32768 * sign && v[0].y == -32768 * sign && v[0].rgb == 0xff0000);
    assert(v[1].x ==  32768 * sign && v[1].y == -32768 * sign && v[1].rgb == 0x00ff00);
    assert(v[2].x == 0 && v[2].y == 32768 * sign && v[2].rgb == 0x0000ff);
    for (int i = 0; i < 3; ++i) assert(!v[i].z && v[i].w == 65536);
    for (int i = 0; i < 300 * 300; ++i) pixels[i] = 0xff666666;
    if (!calls) {
        pixels[199 * 300 + 112] = 0xffaa2a2b;
        pixels[199 * 300 + 187] = 0xff2aaa2b;
        pixels[109 * 300 + 150] = 0xff1c1ec4;
    } else {
        pixels[100 * 300 + 187] = 0xffaa2a2b;
        pixels[100 * 300 + 112] = 0xff2aaa2b;
        pixels[190 * 300 + 149] = mode("corrupt") ? 0 : 0xff1c1ec4;
    }
    ++calls;
    f->fence = mode("missing") ? 0 : mode("stale") ? 47 : 46 + calls;
    return mode("failed") ? -1 : 0;
}

#define USHERB_SVGA_X11 1
#define open render_open
#define close render_close
#define ioctl render_ioctl
#include "../examples/svga_egl.c"
#undef open
#undef close
#undef ioctl

void svga_adapter_checks(void)
{
    struct svga_vars vars;
    const char *valid =
        "attribute vec4 geom;attribute vec4 diffuse;varying vec4 pixel;"
        "void main(){gl_Position=geom;pixel=diffuse;}";
    assert(svga_vec4_program(valid, 1, &vars));
    assert(!strcmp(vars.position, "geom") && !strcmp(vars.color, "diffuse") &&
           !strcmp(vars.varying, "pixel") && !*vars.matrix);
    const char *invalid[] = {
        "attribute vec4 q;attribute vec4 q;varying vec4 v;void main(){gl_Position=q;v=q;}",
        "attribute vec4 a;attribute vec4 b;varying vec4 f;void main(){gl_Position=b;f=a;}",
        "attribute vec4 0;attribute vec4 b;varying vec4 v;void main(){gl_Position=0;v=b;}",
        "attributevec4 a;attribute vec4 b;varying vec4 v;void main(){gl_Position=a;v=b;}",
        "attribute vec4 gl_x;attribute vec4 b;varying vec4 v;void main(){gl_Position=gl_x;v=b;}",
        "attribute vec4 a;attribute vec4 b;varying vec4 v;void main(){gl_Position=a;v=b;}foo",
        "attribute vec4 a;attribute vec4 b;varying vec4 v;void main(){gl_Position=a;v=b*b;}"
    };
    for (unsigned i = 0; i < sizeof invalid / sizeof invalid[0]; ++i)
        assert(!svga_vec4_program(invalid[i], 1, &vars));
    assert(!svga_vec4_program("precision mediump float;varying vec4 color;"
                              "void main(){gl_FragColor=color;discard;}", 0, &vars));
    GLint linked;
    glBindAttribLocation(3, 1, "pos");
    glLinkProgram(3);
    glGetProgramiv(3, GL_LINK_STATUS, &linked);
    assert(!linked);
    glBindAttribLocation(3, 0, "pos");
    const char *mismatch = "precision mediump float; varying vec4 other;"
                           "void main(){gl_FragColor=other;}";
    char saved[sizeof g.ps.text];
    strcpy(saved, g.ps.text);
    glShaderSource(2, 1, &mismatch, NULL);
    glCompileShader(2);
    glLinkProgram(3);
    glGetProgramiv(3, GL_LINK_STATUS, &linked);
    assert(!linked);
    const char *original = saved;
    glShaderSource(2, 1, &original, NULL);
    glCompileShader(2);
    glLinkProgram(3);
    glGetProgramiv(3, GL_LINK_STATUS, &linked);
    assert(linked && glGetAttribLocation(3, "pos") == 0 && glGetAttribLocation(3, "color") == 1 &&
           glGetAttribLocation(3, "position") == -1 && glGetUniformLocation(3, "mvp") == -1);
    assert(glGetUniformLocation(3, "modelviewProjection") == 0);
    assert(!usherb_svga_last_fence() && !glGetError());

    GLuint pbo;
    glGenBuffers(1, &pbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER_NV, pbo);
    glBufferData(GL_PIXEL_PACK_BUFFER_NV, 8, NULL, GL_STREAM_DRAW);
    assert(!glMapBufferRangeEXT(GL_PIXEL_PACK_BUFFER_NV, 2, 7, GL_MAP_READ_BIT_EXT));
    assert(glGetError() == GL_INVALID_VALUE);
    assert(glMapBufferRangeEXT(GL_PIXEL_PACK_BUFFER_NV, 0, 8, GL_MAP_READ_BIT_EXT));
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    assert(glGetError() == GL_INVALID_OPERATION);
    assert(glUnmapBufferOES(GL_PIXEL_PACK_BUFFER_NV));
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, (void *)(uintptr_t)5);
    assert(glGetError() == GL_INVALID_OPERATION);
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, (void *)UINTPTR_MAX);
    assert(glGetError() == GL_INVALID_OPERATION);
    glDeleteBuffers(1, &pbo);
    assert(!g.pack_buffer && !glGetError());
}
