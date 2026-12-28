/* SPDX-License-Identifier: GPL-2.0-only */
/* Native pbuffer client. Build with svga_egl.c for Usherb, or link with
 * -lEGL -lGLESv2 to run the same drawing calls against a full GL stack. */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <string.h>

enum { EDGE = 256 };
static unsigned char image[EDGE][EDGE][4];

static GLuint shader(GLenum type, const char *source)
{
    GLuint obj = glCreateShader(type);
    if (!obj) return 0;
    glShaderSource(obj, 1, &source, NULL);
    glCompileShader(obj);
    GLint ok = 0;
    glGetShaderiv(obj, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[256] = {0};
        glGetShaderInfoLog(obj, sizeof log, NULL, log);
        fprintf(stderr, "Shader error %s\n", log);
        return 0;
    }
    return obj;
}

static int render(void)
{
    GLuint vs = shader(GL_VERTEX_SHADER,
        "attribute vec3 position; attribute vec3 color; varying lowp vec3 tint;\n"
        "void main() { gl_Position=vec4(position,1.0); tint=color; }");
    GLuint ps = shader(GL_FRAGMENT_SHADER,
        "varying lowp vec3 tint;\n"
        "void main() { gl_FragColor=vec4(tint,1.0); }");
    if (!vs || !ps) return 0;
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, ps);
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) return 0;
    glUseProgram(program);
    GLint pos = glGetAttribLocation(program, "position");
    GLint col = glGetAttribLocation(program, "color");
    if (pos < 0 || col < 0) return 0;
    static const GLfloat corners[][3] = {
        {-.5f,-.5f,-.5f}, {.5f,-.5f,-.5f}, {0,.5f,-.5f},
        {-.875f,-.875f,.5f}, {.875f,-.875f,.5f}, {0,.875f,.5f}
    };
    static const GLubyte colors[][3] = {
        {0,255,0}, {0,0,255}, {255,0,0},
        {255,204,68}, {255,204,68}, {255,204,68}
    };
    glViewport(0, 0, EDGE, EDGE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glVertexAttribPointer(pos, 3, GL_FLOAT, GL_FALSE, 0, corners);
    glVertexAttribPointer(col, 3, GL_UNSIGNED_BYTE, GL_TRUE, 0, colors);
    glEnableVertexAttribArray(pos);
    glEnableVertexAttribArray(col);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glDrawArrays(GL_TRIANGLES, 3, 3);
    glFinish();
    glReadPixels(0, 0, EDGE, EDGE, GL_RGBA, GL_UNSIGNED_BYTE, image);
    if (glGetError() != GL_NO_ERROR) return 0;
    const unsigned char *center = image[128][128];
    const unsigned char *rim = image[47][128];
    const unsigned char *bg = image[0][0];
    return center[0] >= 121 && center[0] <= 135 && center[1] >= 58 &&
           center[1] <= 70 && center[2] >= 58 && center[2] <= 70 && center[3] == 255 &&
           rim[0] == 255 && rim[1] == 204 && rim[2] == 68 && rim[3] == 255 &&
           !bg[0] && !bg[1] && !bg[2] && bg[3] == 255;
}

static int ppm(void)
{
    unsigned char row[3 * EDGE];
    printf("P6\n%d %d\n255\n", EDGE, EDGE);
    for (int y = EDGE - 1; y >= 0; --y) {
        for (int x = 0; x < EDGE; ++x) memcpy(row + 3*x, image[y][x], 3);
        if (fwrite(row, 1, sizeof row, stdout) != sizeof row) return 1;
    }
    return fflush(stdout) == EOF;
}

int main(int argc, char **argv)
{
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "--ppm"))) {
        fputs("Usage: svga-gl [--ppm]\n", stderr);
        return 2;
    }
    static const EGLint request[] = {
        EGL_SURFACE_TYPE,EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE,8, EGL_GREEN_SIZE,8, EGL_BLUE_SIZE,8, EGL_ALPHA_SIZE,8,
        EGL_DEPTH_SIZE,24, EGL_NONE
    };
    static const EGLint size[] = {EGL_WIDTH,EDGE, EGL_HEIGHT,EDGE, EGL_NONE};
    static const EGLint api[] = {EGL_CONTEXT_CLIENT_VERSION,2, EGL_NONE};
    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (d == EGL_NO_DISPLAY || !eglInitialize(d, NULL, NULL)) {
        fprintf(stderr, "svga-gl unavailable (EGL %04x)\n", (unsigned)eglGetError());
        return 77;
    }
    EGLConfig cfg;
    EGLint n = 0;
    EGLSurface s = EGL_NO_SURFACE;
    EGLContext c = EGL_NO_CONTEXT;
    int success = 0;
    if (eglBindAPI(EGL_OPENGL_ES_API) && eglChooseConfig(d, request, &cfg, 1, &n) && n) {
        s = eglCreatePbufferSurface(d, cfg, size);
        c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, api);
        if (s != EGL_NO_SURFACE && c != EGL_NO_CONTEXT && eglMakeCurrent(d, s, s, c)) {
            success = render();
            eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
    }
    if (c != EGL_NO_CONTEXT) eglDestroyContext(d, c);
    if (s != EGL_NO_SURFACE) eglDestroySurface(d, s);
    eglTerminate(d);
    if (!success) {
        fputs("svga-gl could not verify shader output and depth\n", stderr);
        return 1;
    }
    if (argc == 2) return ppm();
    const unsigned char *p = image[128][128];
    printf("svga-gl readback OK 256x256 RGBA center=%02x%02x%02x%02x\n",
           p[0], p[1], p[2], p[3]);
    return 0;
}
