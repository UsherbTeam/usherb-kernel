/* SPDX-License-Identifier: GPL-2.0-only */
/* Opt-in adapter for colored or textured triangles on a pbuffer or an Usherb
 * desktop surface, or on an explicit X display with USHERB_SVGA_X11.
 * One thread, one context. Do not install as libEGL/libGLES.
 * Only the application translation unit and this file need the Khronos headers. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../fb3d.h"
#ifndef USHERB_SVGA_X11
#include "desktop_surface.h"
#else
#include <GLES2/gl2ext.h>
#endif
#include "svga_glsl.h"
#include "svga_texture.h"
#include "svga_clip.h"

enum { POSITION = 0, COLOR = 1, UV = 2, BUFFER_LIMIT = 16 };
static EGLint width, height;
#ifndef USHERB_SVGA_X11
static struct desktop_surface *window;
#endif
static int display_fd = -1;
static int surface, context, current;
static EGLint egl_error = EGL_SUCCESS;
#define DISPLAY ((EGLDisplay)&display_fd)
#define CONFIG ((EGLConfig)&current)
#define SURFACE ((EGLSurface)&surface)
#define CONTEXT ((EGLContext)&context)

struct shader {
    int allocated, compiled, vec4;
    struct svga_vars names;
    char text[1024];
};
struct attribute {
    const unsigned char *ptr;
    unsigned stride, buffer, components;
    GLenum type;
    int enabled;
};
static struct {
    GLenum error, depth_func;
    int depth, cleared, dirty;
    uint32_t clear_color, last_fence;
    struct shader vs, ps;
    int program, linked, active, matrix;
    struct svga_vars program_names;
    struct { char name[SVGA_NAME_BYTES]; GLuint index; } bindings[3];
    GLfloat mvp[16];
    GLuint array_buffer, element_buffer, pack_buffer;
    struct buffer { int live, mapped; unsigned char *data; size_t size; } buffers[BUFFER_LIMIT + 1];
    unsigned attached;
    struct attribute attrs[3];
    int textured, frame_textured, atlas_changed;
    struct {
        unsigned live, bound, valid, params;
        uint32_t texels[FB3D_TEX_BYTES / 4];
    } texture;
    uint32_t frame_texels[FB3D_TEX_BYTES / 4];
    struct fb3d_tex_vertex mapped[3 * FB3D_TEX_TRIANGLES];
    struct fb3d_frame frame;
    struct fb3d_clip_vertex vertices[3 * FB3D_MAX_TRIANGLES];
    uint32_t pixels[FB3D_MAX_WIDTH * FB3D_MAX_HEIGHT];
} g;

static EGLBoolean egl_fail(EGLint code)
{
    egl_error = code;
    return EGL_FALSE;
}

static int ready(EGLDisplay dpy)
{
    if (dpy != DISPLAY) return egl_fail(EGL_BAD_DISPLAY);
    return display_fd >= 0 || egl_fail(EGL_NOT_INITIALIZED);
}

EGLint eglGetError(void)
{
    EGLint ret = egl_error;
    egl_error = EGL_SUCCESS;
    return ret;
}

#ifdef USHERB_SVGA_X11
#include "svga_egl_x11.h"
#else
EGLDisplay eglGetDisplay(EGLNativeDisplayType native)
{
    return native == EGL_DEFAULT_DISPLAY ? DISPLAY : EGL_NO_DISPLAY;
}

#endif

EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor)
{
    if (dpy != DISPLAY) return egl_fail(EGL_BAD_DISPLAY);
#ifdef USHERB_SVGA_X11
    if (!xdisplay) return egl_fail(EGL_BAD_DISPLAY);
#endif
    if (display_fd < 0) {
        struct fb3d_frame_size caps = {0};
        /* Desktop clients only use the render node. A standalone root
           diagnostic can own the display while running from the console. */
        int fd = open(USHERB_3D_DEVICE, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
#ifndef USHERB_SVGA_X11
        if (fd < 0 && !geteuid()) fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
#endif
        if (fd < 0) return egl_fail(EGL_NOT_INITIALIZED);
        if (ioctl(fd, USHERB_FB_3D_SIZE, &caps) || caps.frame.fence) {
            close(fd);
            return egl_fail(EGL_NOT_INITIALIZED);
        }
        display_fd = fd;
    }
    if (major) *major = 1;
    if (minor) *minor = 4;
    return EGL_TRUE;
}

EGLBoolean eglBindAPI(EGLenum api)
{
    return api == EGL_OPENGL_ES_API || egl_fail(EGL_BAD_PARAMETER);
}

EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrs, EGLConfig *configs,
                           EGLint size, EGLint *count)
{
    if (!ready(dpy)) return EGL_FALSE;
    if (!count || size < 0) return egl_fail(EGL_BAD_PARAMETER);
    int match = 1;
    for (; attrs && *attrs != EGL_NONE; attrs += 2) {
        EGLint val = attrs[1];
        if (val == EGL_DONT_CARE) continue;
        switch (*attrs) {
        case EGL_SURFACE_TYPE: match &= !(val & ~(EGL_PBUFFER_BIT | EGL_WINDOW_BIT)); break;
        case EGL_RENDERABLE_TYPE: match &= !(val & ~EGL_OPENGL_ES2_BIT); break;
        case EGL_ALPHA_SIZE:
#ifdef USHERB_SVGA_X11
            match &= !val;
            break;
#endif
        case EGL_RED_SIZE: case EGL_GREEN_SIZE: case EGL_BLUE_SIZE:
            match &= val >= 0 && val <= 8;
            break;
        case EGL_DEPTH_SIZE: match &= val >= 0 && val <= 24; break;
        case EGL_STENCIL_SIZE: case EGL_SAMPLE_BUFFERS: case EGL_SAMPLES:
            match &= !val;
            break;
        default: return egl_fail(EGL_BAD_ATTRIBUTE);
        }
    }
    *count = match && (!configs || size);
    if (*count && configs) configs[0] = CONFIG;
    return EGL_TRUE;
}

EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig cfg, const EGLint *attrs)
{
    if (!ready(dpy)) return EGL_NO_SURFACE;
    EGLint w = 0, h = 0;
    for (; attrs && *attrs != EGL_NONE; attrs += 2) {
        if (*attrs == EGL_WIDTH) w = attrs[1];
        else if (*attrs == EGL_HEIGHT) h = attrs[1];
        else { egl_fail(EGL_BAD_ATTRIBUTE); return EGL_NO_SURFACE; }
    }
    if (cfg != CONFIG || surface || w < 64 || h < 64 ||
        w > (int)FB3D_MAX_WIDTH || h > (int)FB3D_MAX_HEIGHT) {
        egl_fail(cfg != CONFIG ? EGL_BAD_CONFIG : surface ? EGL_BAD_ALLOC : EGL_BAD_MATCH);
        return EGL_NO_SURFACE;
    }
    width = w;
    height = h;
    window = 0;
    surface = 1;
    g.cleared = g.dirty = 0;
    return SURFACE;
}

#ifndef USHERB_SVGA_X11
/* The native handle is a desktop_attach() mapping in this process.
   Only user space sees the handle. The kernel gets an ordinary pixel buffer. */
EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig cfg,
                                  EGLNativeWindowType handle, const EGLint *attrs)
{
    if (!ready(dpy)) return EGL_NO_SURFACE;
    struct desktop_surface *s = (void *)(uintptr_t)handle;
    if (cfg != CONFIG || surface || (attrs && *attrs != EGL_NONE)) {
        egl_fail(cfg != CONFIG ? EGL_BAD_CONFIG : surface ? EGL_BAD_ALLOC : EGL_BAD_ATTRIBUTE);
        return EGL_NO_SURFACE;
    }
    if (!s || s->magic != DESKTOP_MAGIC) {
        egl_fail(EGL_BAD_NATIVE_WINDOW);
        return EGL_NO_SURFACE;
    }
    width = DESKTOP_W;
    height = DESKTOP_H;
    window = s;
    surface = 1;
    g.cleared = g.dirty = 0;
    return SURFACE;
}

#endif

EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface s, EGLint attr, EGLint *out)
{
    if (!ready(dpy)) return EGL_FALSE;
    if (s != SURFACE || !surface) return egl_fail(EGL_BAD_SURFACE);
    if (!out) return egl_fail(EGL_BAD_PARAMETER);
    if (attr == EGL_WIDTH) *out = width;
    else if (attr == EGL_HEIGHT) *out = height;
    else return egl_fail(EGL_BAD_ATTRIBUTE);
    return EGL_TRUE;
}

EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig cfg, EGLContext shared,
                            const EGLint *attrs)
{
    if (!ready(dpy)) return EGL_NO_CONTEXT;
    int version = 1;
    for (; attrs && *attrs != EGL_NONE; attrs += 2) {
        if (*attrs != EGL_CONTEXT_CLIENT_VERSION) {
            egl_fail(EGL_BAD_ATTRIBUTE);
            return EGL_NO_CONTEXT;
        }
        version = attrs[1];
    }
    if (cfg != CONFIG || context || shared != EGL_NO_CONTEXT || version != 2) {
        egl_fail(cfg != CONFIG ? EGL_BAD_CONFIG : context ? EGL_BAD_ALLOC : EGL_BAD_MATCH);
        return EGL_NO_CONTEXT;
    }
    context = 1;
    memset(&g, 0, sizeof g);
    g.depth_func = GL_LESS;
    return CONTEXT;
}

EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
    if (!ready(dpy)) return EGL_FALSE;
    if (ctx == EGL_NO_CONTEXT && draw == EGL_NO_SURFACE && read == EGL_NO_SURFACE) {
        current = 0;
#ifdef USHERB_SVGA_X11
        if (release_context) eglDestroyContext(dpy, CONTEXT);
        if (release_surface) eglDestroySurface(dpy, SURFACE);
#endif
        return EGL_TRUE;
    }
    if (!context || ctx != CONTEXT) return egl_fail(EGL_BAD_CONTEXT);
    if (!surface || draw != SURFACE || read != SURFACE) return egl_fail(EGL_BAD_SURFACE);
    current = 1;
    return EGL_TRUE;
}

static void free_buffers(void)
{
    for (unsigned i = 1; i <= BUFFER_LIMIT; ++i) free(g.buffers[i].data);
    memset(g.buffers, 0, sizeof g.buffers);
}

EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
    if (!ready(dpy)) return EGL_FALSE;
    if (!context || ctx != CONTEXT) return egl_fail(EGL_BAD_CONTEXT);
#ifdef USHERB_SVGA_X11
    if (current) { release_context = 1; return EGL_TRUE; }
    release_context = 0;
#else
    if (current) return egl_fail(EGL_BAD_ACCESS);
#endif
    free_buffers();
    context = 0;
    return EGL_TRUE;
}

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface s)
{
    if (!ready(dpy)) return EGL_FALSE;
    if (!surface || s != SURFACE) return egl_fail(EGL_BAD_SURFACE);
#ifdef USHERB_SVGA_X11
    if (current) { release_surface = 1; return EGL_TRUE; }
    release_surface = 0;
    x11_release();
#else
    if (current) return egl_fail(EGL_BAD_ACCESS);
    window = NULL;
#endif
    surface = 0;
    return EGL_TRUE;
}

EGLBoolean eglTerminate(EGLDisplay dpy)
{
    if (dpy != DISPLAY) return egl_fail(EGL_BAD_DISPLAY);
    if (display_fd >= 0) close(display_fd);
    free_buffers();
#ifdef USHERB_SVGA_X11
    x11_release();
    release_context = release_surface = 0;
    xdisplay = NULL;
#else
    window = NULL;
#endif
    display_fd = -1;
    surface = context = current = 0;
    return EGL_TRUE;
}

static void gl_fail(GLenum code)
{
    if (!g.error) g.error = code;
}

GLenum glGetError(void)
{
    GLenum ret = g.error;
    g.error = GL_NO_ERROR;
    return ret;
}

/* The kernel owns the corresponding SM 2.0 programs. Match the exact
 * supported GLSL tokens. Whitespace can vary but cannot split identifiers,
 * join adjacent tokens, or conceal trailing operations. */
static const char vertex_shader[] =
    "attribute vec3 position; attribute vec3 color; varying lowp vec3 tint;"
    "void main(){ gl_Position = vec4(position, 1.0); tint = color; }";
/* Matrix multiplication is performed in this translation unit. The GPU
   receives homogeneous vertices, clips them and interpolates colors. */
static const char matrix_shader[] =
    "attribute vec3 position; attribute vec3 color; uniform mat4 mvp;"
    "varying lowp vec3 tint;"
    "void main(){ gl_Position = mvp * vec4(position, 1.0); tint = color; }";
static const char fragment_shader[] =
    "varying lowp vec3 tint; void main(){ gl_FragColor = vec4(tint, 1.0); }";

#ifdef USHERB_SVGA_X11
const GLubyte *glGetString(GLenum key)
{
    if (!current) { gl_fail(GL_INVALID_OPERATION); return NULL; }
    switch (key) {
    case GL_VENDOR: return (const GLubyte *)"Usherb";
    case GL_RENDERER: return (const GLubyte *)"Usherb SVGA3D X11 adapter";
    case GL_VERSION: return (const GLubyte *)"OpenGL ES 2.0 Usherb subset";
    case GL_SHADING_LANGUAGE_VERSION: return (const GLubyte *)"Usherb fixed shader patterns";
    case GL_EXTENSIONS: return (const GLubyte *)"";
    default: gl_fail(GL_INVALID_ENUM); return NULL;
    }
}
#endif

static struct shader *get_shader(GLuint id)
{
    if (current && id == 1 && g.vs.allocated) return &g.vs;
    if (current && id == 2 && g.ps.allocated) return &g.ps;
    gl_fail(GL_INVALID_VALUE);
    return NULL;
}

GLuint glCreateShader(GLenum type)
{
    if (!current) { gl_fail(GL_INVALID_OPERATION); return 0; }
    if (type != GL_VERTEX_SHADER && type != GL_FRAGMENT_SHADER) {
        gl_fail(GL_INVALID_ENUM);
        return 0;
    }
    struct shader *s = type == GL_VERTEX_SHADER ? &g.vs : &g.ps;
    if (s->allocated) { gl_fail(GL_OUT_OF_MEMORY); return 0; }
    s->allocated = 1;
    return type == GL_VERTEX_SHADER ? 1 : 2;
}

void glShaderSource(GLuint id, GLsizei count, const GLchar *const *strings,
                    const GLint *lengths)
{
    struct shader *s = get_shader(id);
    if (!s) return;
    if (count < 0 || !strings) { gl_fail(GL_INVALID_VALUE); return; }
    s->compiled = 0;
    size_t used = 0;
    for (GLsizei i = 0; i < count; ++i) {
        if (!strings[i]) { gl_fail(GL_INVALID_VALUE); return; }
        size_t n = lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
        if (n >= sizeof s->text - used || memchr(strings[i], 0, n)) {
            s->text[0] = 0;
            gl_fail(GL_INVALID_VALUE);
            return;
        }
        memcpy(s->text + used, strings[i], n);
        used += n;
    }
    s->text[used] = 0;
}

void glCompileShader(GLuint id)
{
    struct shader *s = get_shader(id);
    if (!s) return;
    s->vec4 = svga_vec4_program(s->text, id == 1, &s->names);
    s->compiled = s->vec4 || shader_matches(s->text, id == 1 ? vertex_shader : fragment_shader) ||
                  (id == 1 && shader_matches(s->text, matrix_shader)) ||
                  shader_matches(s->text, id == 1 ? svga_texture_vs : svga_texture_ps);
}

static const char unsupported[] = "Usherb SVGA3D supports position/color with optional mvp and one 64x64 atlas";

void glGetShaderiv(GLuint id, GLenum pname, GLint *out)
{
    struct shader *s = get_shader(id);
    if (!s) return;
    if (pname == GL_COMPILE_STATUS) *out = s->compiled;
    else if (pname == GL_INFO_LOG_LENGTH) *out = s->compiled ? 0 : (GLint)sizeof unsupported;
    else gl_fail(GL_INVALID_ENUM);
}

void glGetShaderInfoLog(GLuint id, GLsizei size, GLsizei *length, GLchar *log)
{
    struct shader *s = get_shader(id);
    if (!s) return;
    if (size < 0) { gl_fail(GL_INVALID_VALUE); return; }
    GLsizei n = s->compiled ? 0 : (GLsizei)sizeof unsupported - 1;
    if (n >= size) n = size ? size - 1 : 0;
    if (size) { memcpy(log, unsupported, n); log[n] = 0; }
    if (length) *length = n;
}

GLuint glCreateProgram(void)
{
    if (!current || g.program) { gl_fail(GL_INVALID_OPERATION); return 0; }
    g.program = 1;
    return 3;
}

void glAttachShader(GLuint prog, GLuint shader)
{
    if (!get_shader(shader)) return;
    if (prog != 3 || !g.program || (g.attached & shader)) gl_fail(GL_INVALID_OPERATION);
    else g.attached |= shader;
}

void glBindAttribLocation(GLuint prog, GLuint index, const GLchar *name)
{
    if (!current || prog != 3 || !g.program || !name || index > UV) {
        gl_fail(GL_INVALID_VALUE);
        return;
    }
    if (!svga_identifier(name, strlen(name))) { gl_fail(GL_INVALID_OPERATION); return; }
    for (unsigned i = 0; i <= UV; ++i) {
        if (!g.bindings[i].name[0] || !strcmp(name, g.bindings[i].name)) {
            strcpy(g.bindings[i].name, name);
            g.bindings[i].index = index;
            return;
        }
    }
    gl_fail(GL_OUT_OF_MEMORY);
}

static GLint attribute_index(const char *name)
{
    return !strcmp(name, g.program_names.position) ? POSITION :
           !strcmp(name, g.program_names.color) ? COLOR :
           g.textured && !strcmp(name, "uv") ? UV : -1;
}

void glLinkProgram(GLuint prog)
{
    if (prog != 3 || !g.program || !current) gl_fail(GL_INVALID_VALUE);
    else {
        int textured = shader_matches(g.vs.text, svga_texture_vs);
        g.linked = g.attached == 3 && g.vs.compiled && g.ps.compiled &&
                   g.vs.vec4 == g.ps.vec4 &&
                   (!g.vs.vec4 || !strcmp(g.vs.names.varying, g.ps.names.varying)) &&
                   textured == shader_matches(g.ps.text, svga_texture_ps);
        g.program_names = g.vs.vec4 ? g.vs.names :
            (struct svga_vars){.position = "position", .color = "color", .matrix = "mvp"};
        g.textured = textured;
        /* The kernel shaders have fixed attribute slots. Fail linking if
           a requested active binding cannot be honored. */
        for (unsigned i = 0; i <= UV; ++i) {
            GLint index = attribute_index(g.bindings[i].name);
            if (index >= 0 && (GLuint)index != g.bindings[i].index) g.linked = 0;
        }
        if (g.linked && textured) {
            struct fb3d_texture caps = {0};
            g.linked = ioctl(display_fd, USHERB_FB_3D_TEX, &caps) == 0;
        }
        g.textured = g.linked && textured;
        g.matrix = g.linked && (textured || shader_matches(g.vs.text, matrix_shader) ||
                                (g.vs.vec4 && *g.program_names.matrix));
        memset(g.mvp, 0, sizeof g.mvp);
    }
}

static const char link_error[] = "Incompatible shader pair, attribute binding or SVGA3D capability";

void glGetProgramInfoLog(GLuint prog, GLsizei size, GLsizei *length, GLchar *log)
{
    if (prog != 3 || !g.program || !current || size < 0 || (size && !log)) {
        gl_fail(GL_INVALID_VALUE);
        return;
    }
    GLsizei n = g.linked ? 0 : (GLsizei)sizeof link_error - 1;
    if (n >= size) n = size ? size - 1 : 0;
    if (size) { memcpy(log, link_error, n); log[n] = 0; }
    if (length) *length = n;
}

void glGetProgramiv(GLuint prog, GLenum pname, GLint *out)
{
    if (prog != 3 || !g.program || !current) gl_fail(GL_INVALID_VALUE);
    else if (pname == GL_LINK_STATUS) *out = g.linked;
    else if (pname == GL_INFO_LOG_LENGTH) *out = g.linked ? 0 : (GLint)sizeof link_error;
    else gl_fail(GL_INVALID_ENUM);
}

void glUseProgram(GLuint prog)
{
    if (!current || (prog && (prog != 3 || !g.linked))) gl_fail(GL_INVALID_OPERATION);
    else g.active = !!prog;
}

GLint glGetAttribLocation(GLuint prog, const GLchar *name)
{
    if (!current || prog != 3 || !g.linked) { gl_fail(GL_INVALID_OPERATION); return -1; }
    return attribute_index(name);
}

GLint glGetUniformLocation(GLuint prog, const GLchar *name)
{
    if (!current || prog != 3 || !g.linked) { gl_fail(GL_INVALID_OPERATION); return -1; }
    return g.matrix && !strcmp(name, g.program_names.matrix) ? 0 :
           g.textured && !strcmp(name, "atlas") ? 1 : -1;
}

void glUniform1i(GLint loc, GLint value)
{
    if (loc == -1) return;
    if (!current || !g.active || !g.textured || loc != 1) gl_fail(GL_INVALID_OPERATION);
    else if (value) gl_fail(GL_INVALID_VALUE);
}

void glUniformMatrix4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v)
{
    if (loc == -1) return;
    if (!current || !g.active || !g.matrix || loc) { gl_fail(GL_INVALID_OPERATION); return; }
    if (count != 1 || transpose || !v) { gl_fail(GL_INVALID_VALUE); return; }
    memcpy(g.mvp, v, sizeof g.mvp);
}

void glViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
    if (!current || x || y || w != width || h != height) gl_fail(GL_INVALID_OPERATION);
}

void glClearColor(GLfloat r, GLfloat green, GLfloat b, GLfloat a)
{
    if (!current || !(r >= 0 && r <= 1 && green >= 0 && green <= 1 &&
                      b >= 0 && b <= 1 && a >= 0 && a <= 1)
#ifndef USHERB_SVGA_X11
        || a != 1
#endif
    ) {
        gl_fail(GL_INVALID_VALUE);
        return;
    }
    g.clear_color = ((unsigned)(r * 255 + 0.5f) << 16) |
                    ((unsigned)(green * 255 + 0.5f) << 8) | (unsigned)(b * 255 + 0.5f);
}

void glClear(GLbitfield mask)
{
    if (!current || (mask != (GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT) &&
                     (mask != GL_COLOR_BUFFER_BIT || g.depth))) {
        gl_fail(GL_INVALID_OPERATION);
        return;
    }
    g.frame_textured = 0;
    g.frame = (struct fb3d_frame){.background = g.clear_color,
                                  .vertices = (uintptr_t)g.vertices,
                                  .pixels = (uintptr_t)g.pixels};
    g.cleared = g.dirty = 1;
}

void glEnable(GLenum cap)
{
    if (cap != GL_DEPTH_TEST) gl_fail(GL_INVALID_ENUM);
    else if (!current || (!g.depth && g.frame.count)) gl_fail(GL_INVALID_OPERATION);
    else g.depth = 1;
}

void glDepthFunc(GLenum func)
{
    if (!current || func != GL_LEQUAL) gl_fail(GL_INVALID_OPERATION);
    else g.depth_func = func;
}

/* A single explicitly configured 2D texture. Client memory is copied at
   upload. The first draw snapshots the atlas for its frame, so deleting or
   replacing a texture before glFinish does not alter pending triangles. */
void glActiveTexture(GLenum unit)
{
    if (!current) gl_fail(GL_INVALID_OPERATION);
    else if (unit != GL_TEXTURE0) gl_fail(GL_INVALID_ENUM);
}

void glGenTextures(GLsizei n, GLuint *ids)
{
    if (!current) { gl_fail(GL_INVALID_OPERATION); return; }
    if (n < 0 || (n && !ids)) { gl_fail(GL_INVALID_VALUE); return; }
    if (!n) return;
    if (n != 1 || g.texture.live) { gl_fail(GL_OUT_OF_MEMORY); return; }
    g.texture.live = 1;
    *ids = 1;
}

void glDeleteTextures(GLsizei n, const GLuint *ids)
{
    if (!current) { gl_fail(GL_INVALID_OPERATION); return; }
    if (n < 0 || (n && !ids)) { gl_fail(GL_INVALID_VALUE); return; }
    for (int i = 0; i < n; ++i) {
        if (ids[i] == 1 && g.texture.live) {
            memset(&g.texture, 0, sizeof g.texture);
            g.atlas_changed = 1;
        }
    }
}

void glBindTexture(GLenum target, GLuint id)
{
    if (target != GL_TEXTURE_2D) gl_fail(GL_INVALID_ENUM);
    else if (!current || id > 1 || (id && !g.texture.live)) gl_fail(GL_INVALID_OPERATION);
    else g.texture.bound = id;
}

void glTexParameteri(GLenum target, GLenum pname, GLint value)
{
    if (target != GL_TEXTURE_2D) { gl_fail(GL_INVALID_ENUM); return; }
    if (!current || !g.texture.bound) { gl_fail(GL_INVALID_OPERATION); return; }
    unsigned bit;
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER: bit = 1; break;
    case GL_TEXTURE_MAG_FILTER: bit = 2; break;
    case GL_TEXTURE_WRAP_S: bit = 4; break;
    case GL_TEXTURE_WRAP_T: bit = 8; break;
    default: gl_fail(GL_INVALID_ENUM); return;
    }
    if (value != (bit < 4 ? GL_NEAREST : GL_CLAMP_TO_EDGE)) gl_fail(GL_INVALID_ENUM);
    else g.texture.params |= bit;
}

void glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h,
                  GLint border, GLenum format, GLenum type, const void *pixels)
{
    if (!current || !g.texture.bound) { gl_fail(GL_INVALID_OPERATION); return; }
    if (target != GL_TEXTURE_2D || internal != GL_RGBA || format != GL_RGBA ||
        type != GL_UNSIGNED_BYTE) { gl_fail(GL_INVALID_ENUM); return; }
    if (level || border || w != (int)FB3D_TEX_EDGE || h != (int)FB3D_TEX_EDGE || !pixels) {
        gl_fail(GL_INVALID_VALUE);
        return;
    }
    const GLubyte *src = pixels;
    for (unsigned i = 3; i < FB3D_TEX_BYTES; i += 4) {
        if (src[i] != 255) { gl_fail(GL_INVALID_VALUE); return; }
    }
    for (unsigned i = 0; i < FB3D_TEX_BYTES; i += 4)
        g.texture.texels[i / 4] = src[i] * 65536u + src[i + 1] * 256u + src[i + 2];
    g.texture.valid = 1;
    g.atlas_changed = 1;
}

/* Small, bounded client-side buffer objects. No buffer ID or offset is
   interpreted as a guest physical address or a device resource handle. */
void glGenBuffers(GLsizei n, GLuint *ids)
{
    if (!current) { gl_fail(GL_INVALID_OPERATION); return; }
    if (n < 0 || (n && !ids)) { gl_fail(GL_INVALID_VALUE); return; }
    GLsizei available = 0;
    for (unsigned i = 1; i <= BUFFER_LIMIT; ++i) available += !g.buffers[i].live;
    if (n > available) { gl_fail(GL_OUT_OF_MEMORY); return; }
    for (unsigned i = 1; n && i <= BUFFER_LIMIT; ++i) {
        if (g.buffers[i].live) continue;
        g.buffers[i].live = 1;
        *ids++ = i;
        --n;
    }
}

static GLuint *binding(GLenum target)
{
    if (!current) { gl_fail(GL_INVALID_OPERATION); return NULL; }
    if (target == GL_ARRAY_BUFFER) return &g.array_buffer;
    if (target == GL_ELEMENT_ARRAY_BUFFER) return &g.element_buffer;
#ifdef USHERB_SVGA_X11
    if (target == GL_PIXEL_PACK_BUFFER_NV) return &g.pack_buffer;
#endif
    gl_fail(GL_INVALID_ENUM);
    return NULL;
}

void glBindBuffer(GLenum target, GLuint id)
{
    GLuint *slot = binding(target);
    if (!slot) return;
    if (id > BUFFER_LIMIT || (id && !g.buffers[id].live)) gl_fail(GL_INVALID_OPERATION);
    else *slot = id;
}

void glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
    GLuint *slot = binding(target);
    if (!slot) return;
    if (!*slot) { gl_fail(GL_INVALID_OPERATION); return; }
    if (usage != GL_STATIC_DRAW && usage != GL_DYNAMIC_DRAW && usage != GL_STREAM_DRAW) {
        gl_fail(GL_INVALID_ENUM);
        return;
    }
    if (size < 0) { gl_fail(GL_INVALID_VALUE); return; }
    if (g.buffers[*slot].mapped) { gl_fail(GL_INVALID_OPERATION); return; }
    GLsizeiptr limit = 1024 * 1024;
#ifdef USHERB_SVGA_X11
    if (target == GL_PIXEL_PACK_BUFFER_NV) limit = 2 * 1024 * 1024;
#endif
    if (size > limit) { gl_fail(GL_OUT_OF_MEMORY); return; }
    unsigned char *copy = size ? calloc(1, size) : NULL;
    if (size && !copy) { gl_fail(GL_OUT_OF_MEMORY); return; }
    if (size && data) memcpy(copy, data, size);
    struct buffer *b = &g.buffers[*slot];
    free(b->data);
    b->data = copy;
    b->size = size;
}

void glDeleteBuffers(GLsizei n, const GLuint *ids)
{
    if (!current) { gl_fail(GL_INVALID_OPERATION); return; }
    if (n < 0 || (n && !ids)) { gl_fail(GL_INVALID_VALUE); return; }
    for (int i = 0; i < n; ++i) {
        GLuint id = ids[i];
        if (!id || id > BUFFER_LIMIT || !g.buffers[id].live) continue;
        if (g.array_buffer == id) g.array_buffer = 0;
        if (g.element_buffer == id) g.element_buffer = 0;
        if (g.pack_buffer == id) g.pack_buffer = 0;
        for (unsigned j = 0; j <= UV; ++j)
            if (g.attrs[j].buffer == id) g.attrs[j] = (struct attribute){0};
        free(g.buffers[id].data);
        g.buffers[id] = (struct buffer){0};
    }
}

void glEnableVertexAttribArray(GLuint index)
{
    if (!current || index > UV) gl_fail(GL_INVALID_VALUE);
    else g.attrs[index].enabled = 1;
}

void glDisableVertexAttribArray(GLuint index)
{
    if (!current || index > UV) gl_fail(GL_INVALID_VALUE);
    else g.attrs[index].enabled = 0;
}

void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                           GLsizei stride, const void *ptr)
{
    if (!current || index > UV || (size != (index == UV ? 2 : 3) &&
        !(index == POSITION && size == 2)) || stride < 0 || (!ptr && !g.array_buffer)) {
        gl_fail(GL_INVALID_VALUE);
        return;
    }
    if (type != GL_FLOAT && !(index == COLOR && type == GL_UNSIGNED_BYTE && normalized)) {
        gl_fail(GL_INVALID_ENUM);
        return;
    }
    g.attrs[index].buffer = g.array_buffer;
    g.attrs[index].components = (unsigned)size;
    g.attrs[index].type = type;
    g.attrs[index].ptr = ptr;
    g.attrs[index].stride = stride ? (unsigned)stride : type == GL_FLOAT ? (unsigned)size * 4 : 3;
}

static const unsigned char *source(GLuint id, uintptr_t offset, size_t bytes)
{
    if (!id) return offset && bytes <= UINTPTR_MAX - offset ? (const unsigned char *)offset : NULL;
    const struct buffer *b = &g.buffers[id];
    if (!b->data || b->mapped || offset > b->size || bytes > b->size - offset) return NULL;
    return b->data + offset;
}

static int read_vec(unsigned attr, unsigned index, float out[3])
{
    const struct attribute *a = &g.attrs[attr];
    if (!a->enabled || !a->stride || index > (UINTPTR_MAX - (uintptr_t)a->ptr) / a->stride)
        return 0;
    unsigned components = a->components;
    out[2] = 0; /* Default z for two-component position arrays. */
    const unsigned char *src = source(a->buffer, (uintptr_t)a->ptr + index * (uintptr_t)a->stride,
                                      a->type == GL_FLOAT ? components * 4 : 3);
    if (!src) return 0;
    if (a->type == GL_FLOAT) memcpy(out, src, components * sizeof(float));
    else for (unsigned i = 0; i < 3; ++i) out[i] = src[i] / 255.0f;
    float min = attr == POSITION ? -128 : 0, max = attr == POSITION ? 128 : 1;
    for (unsigned i = 0; i < components; ++i)
        if (!(out[i] >= min && out[i] <= max)) return 0;
    return 1;
}

static void draw(GLenum mode, GLint first, GLsizei count, GLenum type, const void *indices)
{
    if (mode != GL_TRIANGLES) { gl_fail(GL_INVALID_ENUM); return; }
    if (first < 0 || count < 0) { gl_fail(GL_INVALID_VALUE); return; }
    if (!current || !g.active || !g.linked || !g.cleared ||
        (g.depth && g.depth_func != GL_LEQUAL)) {
        gl_fail(GL_INVALID_OPERATION);
        return;
    }
    unsigned triangles = (unsigned)count / 3;
    if (!triangles) return;
    if ((g.frame.count && (g.textured != g.frame_textured || (g.textured && g.atlas_changed))) ||
        (g.textured && (!g.texture.bound || !g.texture.valid || g.texture.params != 15))) {
        gl_fail(GL_INVALID_OPERATION);
        return;
    }
    unsigned limit = g.textured ? FB3D_TEX_TRIANGLES : FB3D_MAX_TRIANGLES;
    if (triangles > limit - g.frame.count) { gl_fail(GL_OUT_OF_MEMORY); return; }
    const unsigned char *idx = NULL;
    if (type) {
        unsigned bytes = type == GL_UNSIGNED_SHORT ? 2 : 1;
        idx = source(g.element_buffer, (uintptr_t)indices, 3 * triangles * bytes);
        if (!idx) { gl_fail(GL_INVALID_OPERATION); return; }
    }
    for (unsigned i = 0; i < 3 * triangles; ++i) {
        unsigned j = (unsigned)first + i;
        if (type == GL_UNSIGNED_BYTE) j = idx[i];
        if (type == GL_UNSIGNED_SHORT) {
            uint16_t index;
            memcpy(&index, idx + 2 * i, sizeof index);
            j = index;
        }
        float p[3], c[3];
        if (!read_vec(POSITION, j, p) || !read_vec(COLOR, j, c)) {
            gl_fail(GL_INVALID_OPERATION);
            return;
        }
        unsigned slot = 3 * g.frame.count + i;
        struct fb3d_clip_vertex vertex;
        if (!svga_clip_vertex(&vertex, p, c, g.matrix ? g.mvp : NULL, g.depth)) {
            gl_fail(GL_INVALID_VALUE);
            return;
        }
        if (g.textured) {
            float uv[3];
            if (!read_vec(UV, j, uv)) { gl_fail(GL_INVALID_OPERATION); return; }
            g.mapped[slot] = (struct fb3d_tex_vertex){vertex, clip_fixed(uv[0]), clip_fixed(uv[1])};
        } else g.vertices[slot] = vertex;
    }
    if (!g.frame.count && g.textured) {
        memcpy(g.frame_texels, g.texture.texels, sizeof g.frame_texels);
        g.atlas_changed = 0;
    }
    g.frame_textured = g.textured;
    g.frame.count += triangles;
    g.dirty = 1;
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    draw(mode, first, count, 0, NULL);
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
    if (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT) {
        gl_fail(GL_INVALID_ENUM);
        return;
    }
    draw(mode, 0, count, type, indices);
}

static int submit(void)
{
    if (!current || !g.cleared) { gl_fail(GL_INVALID_OPERATION); return 0; }
    if (!g.dirty) return 1;
    struct fb3d_frame_size request = {.frame = g.frame, .width = width, .height = height};
    request.frame.fence = 0;
    if (!request.frame.count) {
        /* A clear-only pass uses a zero-area primitive. A count of zero in
           the ioctl would be a capability query and would not clear pixels. */
        memset(g.vertices, 0, 3 * sizeof g.vertices[0]);
        for (int i = 0; i < 3; ++i) g.vertices[i].w = 65536;
        request.frame.count = 1;
    }
    int result;
    if (g.frame_textured) {
        struct fb3d_texture tex = {.view = request, .texels = (uintptr_t)g.frame_texels,
                                   .tex_width = FB3D_TEX_EDGE, .tex_height = FB3D_TEX_EDGE};
        tex.view.frame.vertices = (uintptr_t)g.mapped;
        result = ioctl(display_fd, USHERB_FB_3D_TEX, &tex);
        request.frame.fence = tex.view.frame.fence;
    } else result = ioctl(display_fd, USHERB_FB_3D_SIZE, &request);
    if (result || !request.frame.fence || request.frame.fence == g.last_fence) {
        gl_fail(GL_INVALID_OPERATION);
        return 0;
    }
    g.frame.fence = g.last_fence = request.frame.fence;
    g.dirty = 0;
    return 1;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface s)
{
    if (!ready(dpy)) return EGL_FALSE;
    if (!surface || s != SURFACE) return egl_fail(EGL_BAD_SURFACE);
    if (!current || !submit()) return egl_fail(EGL_BAD_ACCESS);
#ifdef USHERB_SVGA_X11
    if (window) return x11_present();
#else
    if (window) {
        /* Publish the completed frame in one packed copy. Keep the old
           image visible until submit() has checked the device fence. */
        desktop_begin(window);
        memcpy(window->pixels, g.pixels, sizeof window->pixels);
        desktop_end(window);
    }
#endif
    return EGL_TRUE;
}

void glFinish(void)
{
    if (g.dirty) submit();
}

#ifdef USHERB_SVGA_X11
/* The small pixel-pack path is synchronous. Only expose explicit,
   read-only ranges of client-owned memory after the device readback.
   This subset is not advertised as a full GLES extension. */
void *glMapBufferRangeEXT(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access)
{
    if (target != GL_PIXEL_PACK_BUFFER_NV) { gl_fail(GL_INVALID_ENUM); return NULL; }
    if (!current || !g.pack_buffer || access != GL_MAP_READ_BIT_EXT) {
        gl_fail(GL_INVALID_OPERATION);
        return NULL;
    }
    struct buffer *b = &g.buffers[g.pack_buffer];
    if (b->mapped) { gl_fail(GL_INVALID_OPERATION); return NULL; }
    if (offset < 0 || length <= 0 || (size_t)offset > b->size ||
        (size_t)length > b->size - (size_t)offset) {
        gl_fail(GL_INVALID_VALUE);
        return NULL;
    }
    b->mapped = 1;
    return b->data + offset;
}

GLboolean glUnmapBufferOES(GLenum target)
{
    if (target != GL_PIXEL_PACK_BUFFER_NV) { gl_fail(GL_INVALID_ENUM); return GL_FALSE; }
    if (!current || !g.pack_buffer || !g.buffers[g.pack_buffer].mapped) {
        gl_fail(GL_INVALID_OPERATION);
        return GL_FALSE;
    }
    g.buffers[g.pack_buffer].mapped = 0;
    return GL_TRUE;
}

/* Diagnostic accessor, private to the explicitly linked adapter. */
uint32_t usherb_svga_last_fence(void)
{
    return current && g.cleared && !g.dirty ? g.last_fence : 0;
}
#endif

void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type,
                  void *out)
{
    if (type != GL_UNSIGNED_BYTE || format != GL_RGBA) { gl_fail(GL_INVALID_ENUM); return; }
    if ((!g.pack_buffer && !out) || x < 0 || y < 0 || w < 0 || h < 0 ||
        w > width - x || h > height - y) {
        gl_fail(GL_INVALID_VALUE);
        return;
    }
    unsigned char *dst = out;
    if (g.pack_buffer) {
        struct buffer *b = &g.buffers[g.pack_buffer];
        uintptr_t offset = (uintptr_t)out;
        size_t bytes = (size_t)w * h * 4;
        if (b->mapped || !b->data || offset > b->size || bytes > b->size - offset) {
            gl_fail(GL_INVALID_OPERATION);
            return;
        }
        dst = b->data + offset;
    }
    if (!submit()) return;
    for (int j = 0; j < h; ++j) {
        const uint32_t *src = g.pixels + (height - 1 - y - j) * width + x;
        for (int i = 0; i < w; ++i) {
            uint32_t px = src[i];
            *dst++ = px >> 16;
            *dst++ = px >> 8;
            *dst++ = px;
            *dst++ = px >> 24;
        }
    }
}
