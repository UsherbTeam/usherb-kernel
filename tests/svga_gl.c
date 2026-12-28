/* SPDX-License-Identifier: GPL-2.0-only */
/* Host-side translation and failure paths. No GPU or rendering expected. */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../fb3d.h"

static int enabled, draws, complete, render_open = 1, raw_opens;
static uid_t mock_geteuid(void) { return 1000; }
static int mock_open(const char *path, int flags)
{
    assert(flags & O_RDWR);
    if (!strcmp(path, "/dev/fb0")) { ++raw_opens; return 17; }
    assert(!strcmp(path, USHERB_3D_DEVICE));
    return render_open ? 17 : -1;
}

static int mock_close(int fd) { assert(fd == 17); return 0; }

static int mock_ioctl(int fd, unsigned long op, struct fb3d_frame *f)
{
    assert(fd == 17 && op == USHERB_FB_3D);
    if (!f->count) return enabled ? 0 : -1;
    assert(f->count == 1 && f->background == 0x0080ff);
    struct fb3d_vertex *v = (struct fb3d_vertex *)(uintptr_t)f->vertices;
    assert(v[0].x == -512 && v[0].y == 0 && v[0].z == 256 && v[0].rgb == 0x102030);
    assert(v[1].x == 512 && v[1].y == 0 && v[1].z == 512 && v[1].rgb == 0xffffff);
    assert(v[2].x == 0 && v[2].y == 1024 && v[2].z == 1024 && v[2].rgb == 0);
    uint32_t *p = (uint32_t *)(uintptr_t)f->pixels;
    p[255*256+3] = 0xff012345;
    p[3] = 0xff987654;
    ++draws;
    f->fence = complete ? 99 : 0;
    return 0;
}

#define geteuid mock_geteuid
#define open mock_open
#define close mock_close
#define ioctl mock_ioctl
#include "../examples/svga_egl.c"
#undef geteuid
#undef open
#undef close
#undef ioctl

int main(void)
{
    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    assert(!eglInitialize(d, NULL, NULL));
    assert(eglGetError() == EGL_NOT_INITIALIZED && eglGetError() == EGL_SUCCESS);
    enabled = 1;
    render_open = 0;
    assert(!eglInitialize(d, NULL, NULL) && !raw_opens);
    assert(eglGetError() == EGL_NOT_INITIALIZED);
    render_open = 1;
    assert(eglInitialize(d, NULL, NULL));
    EGLConfig cfg;
    EGLint n;
    EGLint requirements[] = {EGL_SURFACE_TYPE,EGL_WINDOW_BIT,EGL_NONE};
    assert(eglChooseConfig(d, requirements, &cfg, 1, &n) && !n);
    requirements[1] = EGL_PBUFFER_BIT;
    assert(eglChooseConfig(d, requirements, &cfg, 1, &n) && n == 1);
    EGLint size[] = {EGL_WIDTH,32,EGL_HEIGHT,256,EGL_NONE};
    assert(eglCreatePbufferSurface(d, cfg, size) == EGL_NO_SURFACE);
    assert(eglGetError() == EGL_BAD_MATCH);
    size[1] = 256;
    EGLSurface s = eglCreatePbufferSurface(d, cfg, size);
    EGLint api[] = {EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE};
    EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, api);
    assert(s && c && eglMakeCurrent(d, s, s, c));
    GLuint vs = glCreateShader(GL_VERTEX_SHADER), ps = glCreateShader(GL_FRAGMENT_SHADER);
    const char *bad = "attributevec3 position; attribute vec3 color; varying lowp vec3 tint;"
                      "void main(){ gl_Position = vec4(position, 1.0); tint = color; }";
    glShaderSource(vs, 1, &bad, NULL);
    glCompileShader(vs);
    GLint ok;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
    assert(!ok);
    const char *parts[] = {"attribute vec3 position;", "attribute vec3 color; varying lowp vec3 tint;",
                           "void main() { gl_Position=vec4(position,1.0); tint=color; }"};
    const char *fragment = "varying lowp vec3 tint; void main(){ gl_FragColor=vec4(tint,1.0); }";
    glShaderSource(vs, 3, parts, NULL);
    glCompileShader(vs);
    glShaderSource(ps, 1, &fragment, NULL);
    glCompileShader(ps);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, ps);
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    assert(ok);
    glUseProgram(prog);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glClearColor(0, .5f, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    const GLfloat xy[][3] = {{-.5f,0,-.5f},{.5f,0,0},{0,1,1}};
    const GLubyte rgb[][3] = {{16,32,48},{255,255,255},{0,0,0}};
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, xy);
    glVertexAttribPointer(1, 3, GL_UNSIGNED_BYTE, GL_TRUE, 0, rgb);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    assert(!glGetError());
    glDrawArrays(GL_TRIANGLES, 0, 3 * (FB3D_TRIANGLES + 1));
    assert(glGetError() == GL_OUT_OF_MEMORY && !draws);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    assert(glGetError() == GL_INVALID_OPERATION && draws == 1);
    complete = 1;
    unsigned char pixel[4] = {0};
    glReadPixels(3, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    assert(!glGetError() && draws == 2);
    assert(!memcmp(pixel, (unsigned char[]){1,35,69,255}, 4));
    glReadPixels(3, 255, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    assert(!glGetError() && draws == 2);
    assert(!memcmp(pixel, (unsigned char[]){152,118,84,255}, 4));
    assert(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    assert(eglDestroyContext(d, c) && eglDestroySurface(d, s) && eglTerminate(d));
    puts("EGL/GLES adapter checks passed with a mock ioctl");
    return 0;
}
