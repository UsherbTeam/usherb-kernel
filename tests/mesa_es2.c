/* SPDX-License-Identifier: GPL-2.0-only */
/* Only public Khronos interfaces. No private driver or kernel headers. */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#ifdef US_DESKTOP_GL
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#define PROFILE "OpenGL"
#define VERSION "#version 120\n"
#define PRECISION ""
#else
#include <GLES2/gl2.h>
#define PROFILE "GLES2"
#define VERSION "#version 100\n"
#define PRECISION "precision mediump float;\n"
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok, const char *what)
{
#ifdef US_HOST_MODEL
    if (ok && getenv("USHERB_MESA_TEST") && !strcmp(getenv("USHERB_MESA_TEST"), "valid"))
        fprintf(stderr, PROFILE " passed %s\n", what);
#endif
    if (!ok) {
        fprintf(stderr, PROFILE " check failed at %s (EGL %#x, GL %#x)\n",
                what, (unsigned)eglGetError(), (unsigned)glGetError());
        exit(1);
    }
}

static GLuint compile(GLenum type, const char *code)
{
    GLuint id = glCreateShader(type);
    check(id != 0, "glCreateShader");
    glShaderSource(id, 1, &code, NULL);
    glCompileShader(id);
    GLint ok = 0;
    glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        glGetShaderInfoLog(id, sizeof log, NULL, log);
        fprintf(stderr, "Shader error: %s\n", log);
        exit(1);
    }
    return id;
}

struct vertex { GLfloat pos[4], rgb[4]; };
enum { W = 128, H = 128 };

static void pixel(const uint8_t *image, int x, int y, int r, int g, int b, int tolerance)
{
    const uint8_t *p = image + 4*(y*W+x);
    if (abs((int)p[0] - r) > tolerance || abs((int)p[1] - g) > tolerance ||
        abs((int)p[2] - b) > tolerance || p[3] != 255) {
        fprintf(stderr, PROFILE " bad pixel (%d,%d) = (%d,%d,%d,%d), expected (%d,%d,%d,255)\n",
                x, y, p[0], p[1], p[2], p[3], r, g, b);
        exit(1);
    }
}

int main(int argc, char **argv)
{
    int nonlinear = argc == 2 && !strcmp(argv[1], "--nonlinear");
    int mixed = argc == 2 && !strcmp(argv[1], "--mixed-depth");
    if (argc != 1 && !nonlinear && !mixed)
        return 2;
    EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                          EGL_DEFAULT_DISPLAY, NULL);
    if (d == EGL_NO_DISPLAY || !eglInitialize(d, NULL, NULL)) {
        fputs(PROFILE " private EGL initialization unavailable\n", stderr);
        return 77;
    }
#ifdef US_DESKTOP_GL
    check(eglBindAPI(EGL_OPENGL_API), "desktop EGL API");
    const EGLint attr[] = {EGL_CONTEXT_MAJOR_VERSION, 2, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE};
#else
    check(eglBindAPI(EGL_OPENGL_ES_API), "GLES EGL API");
    const EGLint attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
#endif
    EGLContext ctx = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attr);
    check(ctx != EGL_NO_CONTEXT, "eglCreateContext");
    check(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx), "eglMakeCurrent");
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    const char *version = (const char *)glGetString(GL_VERSION);
    check(renderer && version && strstr(version, "Mesa 26.0.0"), "pinned Mesa");
#ifdef US_HOST_MODEL
    check(strstr(renderer, "Usherb Gallium SVGA (host ioctl model)") != NULL, "model renderer");
#else
    check(strstr(renderer, "Usherb Gallium SVGA (limited)") != NULL, "private renderer");
#endif
    fprintf(stderr, PROFILE " renderer=%s version=%s\n", renderer, version);

    const char *vs = VERSION
        "attribute vec4 point, tint; uniform vec4 shift; varying vec4 rgb;\n"
        "void main() { gl_Position = point + shift; rgb = tint; }\n";
    const char *fs = nonlinear ?
        VERSION PRECISION "varying vec4 rgb; void main() { gl_FragColor = rgb*rgb; }\n" :
        VERSION PRECISION "varying vec4 rgb; void main() { gl_FragColor = rgb; }\n";
    GLuint vert = compile(GL_VERTEX_SHADER, vs), frag = compile(GL_FRAGMENT_SHADER, fs);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vert);
    glAttachShader(prog, frag);
    glBindAttribLocation(prog, 0, "point");
    glBindAttribLocation(prog, 1, "tint");
    glLinkProgram(prog);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    check(linked, "glLinkProgram");
    glUseProgram(prog);
    GLint shift = glGetUniformLocation(prog, "shift");
    check(shift >= 0, "uniform location");

    struct vertex data[6] = {0};
    for (int i = 0; i < 6; ++i) {
        data[i].pos[0] = i % 3 == 2 ? 0 : (i % 3 ? 0.375f : -0.375f);
        data[i].pos[1] = i % 3 == 2 ? 0.5f : -0.5f;
        /* Set 0 is farther away. Frame 2 draws it last, so a missing
         * depth test would overwrite the foreground with other colors. */
        data[i].pos[2] = i < 3 ? 0.5f : -0.5f;
        data[i].pos[3] = 1;
        data[i].rgb[(i + i/3) % 3] = 1;
        data[i].rgb[3] = 1;
    }
    GLuint vbo, fbo, rbo;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof data, data, GL_STATIC_DRAW);
    for (int i = 0; i < 2; ++i) {
        glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, sizeof data[0],
                              (void *)(uintptr_t)(i * sizeof data[0].pos));
        glEnableVertexAttribArray(i);
    }
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenRenderbuffers(1, &rbo);
    glBindRenderbuffer(GL_RENDERBUFFER, rbo);
    glRenderbufferStorage(GL_RENDERBUFFER, 0x8058 /* GL_RGBA8 */, W, H);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
    check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "RGBA8 FBO");
    glViewport(0, 0, W, H);
    glDisable(GL_DITHER);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    check(glGetError() == GL_NO_ERROR, "VBO and FBO setup");
    GLuint ebo[2], zbo = 0;
    glGenBuffers(2, ebo);
    const GLushort idx16[] = {0, 0, 4, 5, 3};
    const GLuint idx32[] = {0, 5, 3, 4, 2, 0, 1};
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo[0]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof idx16, idx16, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof idx32, idx32, GL_STATIC_DRAW);
    for (int frame = 0; frame < 4; frame++) {
        if (frame == 2) {
            glGenRenderbuffers(1, &zbo);
            glBindRenderbuffer(GL_RENDERBUFFER, zbo);
            glRenderbufferStorage(GL_RENDERBUFFER, 0x81a6 /* GL_DEPTH_COMPONENT24 */, W, H);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, zbo);
            check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "depth FBO");
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_LEQUAL);
        }
        int center = frame ? 88 : 40;
        glClearColor(11.0f/255, 27.0f/255, (49.0f + frame*24)/255, 1);
        glClear(GL_COLOR_BUFFER_BIT | (frame >= 2 ? GL_DEPTH_BUFFER_BIT : 0));
        glUniform4f(shift, frame ? 0.375f : -0.375f, 0, 0, 0);
        if (frame == 3) {
            /* Keep one scene across explicit flushes. Different uniforms,
             * draw types and VBO offsets must not rewrite earlier vertices. */
            glUniform4f(shift, -0.375f, 0, 0, 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            if (mixed) glDisable(GL_DEPTH_TEST);
            glUniform4f(shift, 0.375f, 0, 0, 0);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo[0]);
            glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, (void *)(uintptr_t)4);
            glFinish();
            /* The far primitive overlaps only the right (near) one. */
            glDrawArrays(GL_TRIANGLES, 0, 3);
        } else if (!frame) {
            glDrawArrays(GL_TRIANGLES, 0, 3);
        } else {
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo[frame - 1]);
            glDrawElements(GL_TRIANGLES, frame == 1 ? 3 : 6,
                           frame == 1 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT, (void *)(uintptr_t)4);
        }
        glFinish();
        uint8_t image[W * H * 4] = {0};
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, image);
        check(glGetError() == GL_NO_ERROR, "draw and readback");
        pixel(image, 3, 5, 11, 27, 49 + frame*24, 1);
        if (frame == 3) {
            pixel(image, 40, 64, 64, 64, 128, 12);
            pixel(image, 28, 44, 167, 40, 48, 12);
            pixel(image, 64, 64, 11, 27, 49 + frame*24, 1);
        } else {
            pixel(image, W - center, 64, 11, 27, 49 + frame*24, 1);
        }
        if (!frame) {
            pixel(image, center, 64, 64, 64, 128, 12);
            pixel(image, center - 12, 44, 167, 40, 48, 12);
        } else {
            pixel(image, center, 64, 128, 64, 64, 12);
            pixel(image, center - 12, 44, 48, 167, 40, 12);
        }
    }
    glDeleteBuffers(2, ebo);
    glDeleteRenderbuffers(1, &zbo);
    glDeleteRenderbuffers(1, &rbo);
    glDeleteFramebuffers(1, &fbo);
    glDeleteBuffers(1, &vbo);
    glDeleteShader(vert);
    glDeleteShader(frag);
    glUseProgram(0);
    glDeleteProgram(prog);
    check(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT), "unbind");
    check(eglDestroyContext(d, ctx) && eglTerminate(d), "release EGL");
    check(!nonlinear, "unexpected nonlinear shader acceptance");
    check(!mixed, "unexpected depth state transition");
#ifdef US_HOST_MODEL
    puts(PROFILE " Mesa host ioctl model GLSL VBO FBO glReadPixels OK");
#else
    puts(PROFILE " Mesa SVGA3D GLSL VBO FBO glReadPixels OK");
#endif
    return 0;
}
