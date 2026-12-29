/* SPDX-License-Identifier: GPL-2.0-only */
/* Draw through the standard GLX client ABI. Compare the actual X11 window
 * after swap to its shader inputs. No reading the root window or keyboard. */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/glx.h>
#include <X11/Xutil.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "Private GLX check failed at %s\n", what);
        exit(1);
    }
}

static GLuint shader(GLenum kind, const char *code)
{
    GLuint obj = glCreateShader(kind);
    GLint ok = 0;
    check(!!obj, "create shader");
    glShaderSource(obj, 1, &code, NULL);
    glCompileShader(obj);
    glGetShaderiv(obj, GL_COMPILE_STATUS, &ok);
    check(ok, "compile shader");
    return obj;
}

static void pixel(XImage *img, int x, int y, int r, int g, int b, int tolerance)
{
    unsigned v = (unsigned)XGetPixel(img, x, y);
    if (abs((int)(v >> 16 & 255) - r) > tolerance ||
        abs((int)(v >> 8 & 255) - g) > tolerance ||
        abs((int)(v & 255) - b) > tolerance) {
        fprintf(stderr, "Private GLX board sample %d,%d = %06x\n", x, y, v & 0xffffff);
        exit(1);
    }
}

int main(int argc, char **argv)
{
    if (argc != 2 || strcmp(argv[1], "--verify")) return 2;
    Display *d = XOpenDisplay(NULL);
    check(d != NULL, "open display");
    int screen = DefaultScreen(d);
    int attr[] = {GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
                  GLX_BLUE_SIZE, 8, GLX_ALPHA_SIZE, 8, None};
    XVisualInfo *v = glXChooseVisual(d, screen, attr);
    check(v && v->class == TrueColor && v->red_mask == 0xff0000 &&
          v->green_mask == 0xff00 && v->blue_mask == 0xff, "double-buffer RGB8");
    Window root = RootWindow(d, screen);
    XSetWindowAttributes wa = {
        .colormap = XCreateColormap(d, root, v->visual, AllocNone),
        .border_pixel = 0, .override_redirect = True
    };
    Window w = XCreateWindow(d, root, 21, 33, 128, 128, 0, v->depth, InputOutput,
                             v->visual, CWColormap | CWBorderPixel | CWOverrideRedirect, &wa);
    check(w != None, "create window");
    XStoreName(d, w, "Usherb Mesa GLX");
    XMapRaised(d, w);
    XSync(d, False);
    GLXContext ctx = glXCreateContext(d, v, NULL, True);
    check(ctx && glXIsDirect(d, ctx) && glXMakeCurrent(d, w, ctx), "direct context");
    const char *renderer = (const char *)glGetString(GL_RENDERER);
#ifdef US_HOST_MODEL
    check(renderer && strstr(renderer, "Usherb Gallium SVGA (host ioctl model)"), "model renderer");
#else
    check(renderer && strstr(renderer, "Usherb Gallium SVGA (limited)"), "device renderer");
#endif
    fprintf(stderr, "GLX private renderer=%s\n", renderer);
    GLuint vs = shader(GL_VERTEX_SHADER, "#version 120\n"
        "attribute vec4 point, tint; uniform vec4 shift; varying vec4 rgb;\n"
        "void main() { gl_Position = point + shift; rgb = tint; }\n");
    GLuint fs = shader(GL_FRAGMENT_SHADER, "#version 120\n"
        "varying vec4 rgb; void main() { gl_FragColor = rgb; }\n");
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "point");
    glBindAttribLocation(program, 1, "tint");
    glLinkProgram(program);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    check(ok, "link program");
    glUseProgram(program);
    GLint shift = glGetUniformLocation(program, "shift");
    check(shift >= 0, "uniform");
    const GLfloat triangle[3][8] = {
        {-.375f, -.5f, 0, 1, 1, 0, 0, 1},
        { .375f, -.5f, 0, 1, 0, 1, 0, 1},
        {     0,  .5f, 0, 1, 0, 0, 1, 1}
    };
    GLuint vbo;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof triangle, triangle, GL_STATIC_DRAW);
    for (unsigned i = 0; i < 2; ++i) {
        glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, sizeof triangle[0],
                              (const void *)(uintptr_t)(i * 4 * sizeof(GLfloat)));
        glEnableVertexAttribArray(i);
    }
    glViewport(0, 0, 128, 128);
    glDisable(GL_DITHER);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    check(glGetError() == GL_NO_ERROR, "set up VBO");
    for (int i = 0; i < 2; ++i) {
        int center = i ? 88 : 40;
        glClearColor(11.0f/255, 27.0f/255, (49.0f + i*24)/255, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glUniform4f(shift, i ? .375f : -.375f, 0, 0, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glXSwapBuffers(d, w);
        XSync(d, False);
        check(glGetError() == GL_NO_ERROR, "draw and swap");
        XImage *img = XGetImage(d, w, 0, 0, 128, 128, AllPlanes, ZPixmap);
        check(img != NULL, "window readback");
        pixel(img, 4, 4, 11, 27, 49 + i*24, 1);
        pixel(img, 128 - center, 64, 11, 27, 49 + i*24, 1);
        pixel(img, center, 64, 64, 64, 128, 12);
        pixel(img, center - 12, 84, 167, 40, 48, 12);
        XDestroyImage(img);
    }
    glDeleteBuffers(1, &vbo);
    glUseProgram(0);
    glDeleteProgram(program);
    glDeleteShader(fs);
    glDeleteShader(vs);
    glXMakeCurrent(d, None, NULL);
    glXDestroyContext(d, ctx);
    XDestroyWindow(d, w);
    XFreeColormap(d, wa.colormap);
    XFree(v);
    XCloseDisplay(d);
#ifdef US_HOST_MODEL
    puts("Private GLX host model two X11 swaps OK");
#else
    puts("Private GLX SVGA3D two X11 swaps OK");
#endif
    return 0;
}
