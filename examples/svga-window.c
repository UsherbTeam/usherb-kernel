/* SPDX-License-Identifier: GPL-2.0-only */
/* Indexed GLES client for the opt-in Usherb SVGA adapter. Only the device
   generates pixels. The desktop owns scanout and delivers window input. */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>
#include "../desktop.h"
#include "desktop_surface.h"

enum { RINGS = 32, SIDES = 14, COUNT = RINGS * SIDES };
struct vertex { GLfloat point[3], color[3]; };
static struct vertex mesh[COUNT];
static GLushort indices[COUNT * 6];
static GLuint buffers[2];
static GLint mvp;

static GLuint shader(GLenum type, const char *source)
{
    GLuint id = glCreateShader(type);
    if (!id) return 0;
    glShaderSource(id, 1, &source, NULL);
    glCompileShader(id);
    GLint ok = 0;
    glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
    return ok ? id : 0;
}

static int init_scene(void)
{
    GLuint v = shader(GL_VERTEX_SHADER,
        "attribute vec3 position; attribute vec3 color; uniform mat4 mvp;"
        "varying lowp vec3 tint;"
        "void main(){ gl_Position=mvp*vec4(position,1.0); tint=color; }");
    GLuint p = shader(GL_FRAGMENT_SHADER,
        "varying lowp vec3 tint; void main(){ gl_FragColor=vec4(tint,1.0); }");
    if (!v || !p) return 0;
    GLuint program = glCreateProgram();
    glAttachShader(program, v);
    glAttachShader(program, p);
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) return 0;
    glUseProgram(program);
    GLint pos = glGetAttribLocation(program, "position");
    GLint col = glGetAttribLocation(program, "color");
    mvp = glGetUniformLocation(program, "mvp");
    if (pos < 0 || col < 0 || mvp < 0) return 0;

    /* Closed, wavy torus. Share the vertices at both seams. */
    const float tau = 6.28318530718f;
    for (int i = 0; i < RINGS; ++i) {
        float a = tau * i / RINGS;
        for (int j = 0; j < SIDES; ++j) {
            float b = tau * j / SIDES;
            float radius = .90f + .30f * cosf(b);
            float light = .64f + .35f * sinf(b + .7f);
            int k = i * SIDES + j;
            mesh[k] = (struct vertex){
                {radius * cosf(a), radius * sinf(a), .30f * sinf(b) + .21f * sinf(3*a)},
                {light * (.59f + .40f * cosf(a)),
                 light * (.64f + .35f * cosf(a + 2.1f)),
                 light * (.70f + .29f * cosf(a + 4.2f))}
            };
            int right = (i + 1) % RINGS * SIDES, up = (j + 1) % SIDES;
            GLushort *q = indices + 6 * k;
            q[0] = k;
            q[1] = right + j;
            q[2] = right + up;
            q[3] = k;
            q[4] = right + up;
            q[5] = i * SIDES + up;
        }
    }
    glGenBuffers(2, buffers);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof mesh, mesh, GL_STATIC_DRAW);
    glVertexAttribPointer(pos, 3, GL_FLOAT, GL_FALSE, sizeof mesh[0], NULL);
    glVertexAttribPointer(col, 3, GL_FLOAT, GL_FALSE, sizeof mesh[0],
                          (const void *)offsetof(struct vertex, color));
    glEnableVertexAttribArray(pos);
    glEnableVertexAttribArray(col);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glViewport(0, 0, DESKTOP_W, DESKTOP_H);
    glClearColor(.024f, .039f, .090f, 1);
    return glGetError() == GL_NO_ERROR;
}

static int paint(EGLDisplay dpy, EGLSurface surface, float angle, int first)
{
    float tilt = .72f + .32f * sinf(1.7f * angle);
    float c = cosf(angle), s = sinf(angle), a = cosf(tilt), b = sinf(tilt);
    /* Perspective, eye at z=4, near=1, far=9. Column-major as in GLES. */
    const GLfloat matrix[16] = {
        1.8f*c,   0,       1.25f*s,    s,
        1.8f*s*b, 2.4f*a, -1.25f*c*b, -c*b,
        1.8f*s*a,-2.4f*b, -1.25f*c*a, -c*a,
        0,        0,       2.75f,      4
    };
    glUniformMatrix4fv(mvp, 1, GL_FALSE, matrix);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDrawElements(GL_TRIANGLES, COUNT * 6, GL_UNSIGNED_SHORT, NULL);
    if (glGetError() != GL_NO_ERROR) return 0;
    if (first) {
        /* The kernel also checks a separate, hidden depth probe every frame.
           Reject an empty user viewport before the first publication. */
        GLubyte row[DESKTOP_W][4];
        glReadPixels(0, DESKTOP_H / 2, DESKTOP_W, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
        if (glGetError() != GL_NO_ERROR) return 0;
        int visible = 0;
        for (int i = 0; i < DESKTOP_W; ++i)
            visible += row[i][0] + row[i][1] + row[i][2] > 100 && row[i][3] == 255;
        if (visible < 24 || visible > DESKTOP_W - 24) return 0;
    }
    return eglSwapBuffers(dpy, surface);
}

static long now_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int animate(EGLDisplay dpy, EGLSurface surface, int fd)
{
    if (!init_scene() || !paint(dpy, surface, 0, 1)) return 1;
    puts("svga-window SVGA3D readback OK 800x600, 896 triangles");
    fflush(stdout);
    int paused = 0, redraw = 0;
    float angle = 0;
    long last = now_ms();
    if (last < 0) return 1;
    for (;;) {
        struct pollfd input = {fd, POLLIN, 0};
        long now = now_ms();
        if (now < 0) return 1;
        int delay = paused ? -1 : now >= last + 40 ? 0 : (int)(last + 40 - now);
        int ready = poll(&input, 1, delay);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return 1;
        if (ready) {
            struct input_event events[32];
            ssize_t n = read(fd, events, sizeof events);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (n <= 0) return n < 0;
            for (int i = 0; i < (int)(n / sizeof events[0]); ++i) {
                struct input_event *e = &events[i];
                if (e->type == EV_SYN && e->code == SYN_CONFIG) return 0;
                if (e->type != EV_KEY || !e->value) continue;
                if (e->code == KEY_ESC) return 0;
                if ((e->code == KEY_SPACE || e->code == BTN_LEFT) && e->value == 1) {
                    paused = !paused;
                    last = now_ms();
                }
                if (e->code == KEY_LEFT || e->code == KEY_RIGHT) {
                    angle += e->code == KEY_LEFT ? -.09f : .09f;
                    redraw = 1;
                }
            }
        }
        now = now_ms();
        if (!paused && now >= last + 40) {
            long delta = now - last;
            angle += .0009f * (delta > 150 ? 150 : delta);
            last = now;
            redraw = 1;
        }
        if (redraw && !paint(dpy, surface, angle, 0)) return 1;
        redraw = 0;
    }
}

int main(void)
{
    struct desktop_surface *window;
    int input;
    if (geteuid() != DESKTOP_UID || desktop_attach(&window, &input) != 1) {
        fputs("Open svga-window from the YDE applications menu.\n", stderr);
        return 2;
    }
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
        fputs("svga-window unavailable\n", stderr);
        return 77;
    }
    const EGLint request[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                              EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                              EGL_DEPTH_SIZE, 24, EGL_NONE};
    const EGLint api[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLConfig cfg;
    EGLint count;
    int result = 1;
    if (eglBindAPI(EGL_OPENGL_ES_API) &&
        eglChooseConfig(dpy, request, &cfg, 1, &count) && count) {
        EGLSurface surface = eglCreateWindowSurface(
            dpy, cfg, (EGLNativeWindowType)(uintptr_t)window, NULL);
        EGLContext context = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, api);
        if (surface != EGL_NO_SURFACE && context != EGL_NO_CONTEXT &&
            eglMakeCurrent(dpy, surface, surface, context)) {
            result = animate(dpy, surface, input);
            glDeleteBuffers(2, buffers);
            eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        if (surface != EGL_NO_SURFACE) eglDestroySurface(dpy, surface);
        if (context != EGL_NO_CONTEXT) eglDestroyContext(dpy, context);
    }
    eglTerminate(dpy);
    close(input);
    munmap(window, sizeof *window);
    if (result) fputs("svga-window failed to verify or present an SVGA3D frame\n", stderr);
    return result;
}
