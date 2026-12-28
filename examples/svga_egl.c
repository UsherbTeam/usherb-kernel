/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional, link-time adapter for offscreen, untextured triangles. One thread,
 * one ES pbuffer, one supported shader pair. Do not install as libEGL/libGLES.
 * Only the application translation unit and this file need the Khronos headers. */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../fb3d.h"

enum { EDGE = FB3D_EDGE, POSITION = 0, COLOR = 1 };
static int display_fd = -1;
static int surface, context, current;
static EGLint egl_error = EGL_SUCCESS;
#define DISPLAY ((EGLDisplay)&display_fd)
#define CONFIG ((EGLConfig)&current)
#define SURFACE ((EGLSurface)&surface)
#define CONTEXT ((EGLContext)&context)

struct shader {
    int allocated, compiled;
    char text[1024];
};
struct attribute {
    const unsigned char *ptr;
    unsigned stride;
    GLenum type;
    int enabled;
};
static struct {
    GLenum error, depth_func;
    int depth, cleared, dirty;
    uint32_t clear_color;
    struct shader vs, ps;
    int program, linked, active;
    unsigned attached;
    struct attribute attrs[2];
    struct fb3d_frame frame;
    struct fb3d_vertex vertices[3 * FB3D_TRIANGLES];
    uint32_t pixels[EDGE * EDGE];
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

EGLDisplay eglGetDisplay(EGLNativeDisplayType native)
{
    return native == EGL_DEFAULT_DISPLAY ? DISPLAY : EGL_NO_DISPLAY;
}

EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor)
{
    if (dpy != DISPLAY) return egl_fail(EGL_BAD_DISPLAY);
    if (display_fd < 0) {
        struct fb3d_frame caps = {0};
        /* Desktop clients only use the render node. A standalone root
           diagnostic can own the display while running from the console. */
        int fd = open(USHERB_3D_DEVICE, O_RDWR | O_CLOEXEC);
        if (fd < 0 && !geteuid()) fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
        if (fd < 0) return egl_fail(EGL_NOT_INITIALIZED);
        if (ioctl(fd, USHERB_FB_3D, &caps)) {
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
        case EGL_SURFACE_TYPE: match &= !(val & ~EGL_PBUFFER_BIT); break;
        case EGL_RENDERABLE_TYPE: match &= !(val & ~EGL_OPENGL_ES2_BIT); break;
        case EGL_RED_SIZE: case EGL_GREEN_SIZE: case EGL_BLUE_SIZE: case EGL_ALPHA_SIZE:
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
    if (cfg != CONFIG || surface || w != EDGE || h != EDGE) {
        egl_fail(cfg != CONFIG ? EGL_BAD_CONFIG : surface ? EGL_BAD_ALLOC : EGL_BAD_MATCH);
        return EGL_NO_SURFACE;
    }
    surface = 1;
    g.cleared = g.dirty = 0;
    return SURFACE;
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
        return EGL_TRUE;
    }
    if (!context || ctx != CONTEXT) return egl_fail(EGL_BAD_CONTEXT);
    if (!surface || draw != SURFACE || read != SURFACE) return egl_fail(EGL_BAD_SURFACE);
    current = 1;
    return EGL_TRUE;
}

EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
    if (!ready(dpy)) return EGL_FALSE;
    if (!context || ctx != CONTEXT) return egl_fail(EGL_BAD_CONTEXT);
    if (current) return egl_fail(EGL_BAD_ACCESS);
    context = 0;
    return EGL_TRUE;
}

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface s)
{
    if (!ready(dpy)) return EGL_FALSE;
    if (!surface || s != SURFACE) return egl_fail(EGL_BAD_SURFACE);
    if (current) return egl_fail(EGL_BAD_ACCESS);
    surface = 0;
    return EGL_TRUE;
}

EGLBoolean eglTerminate(EGLDisplay dpy)
{
    if (dpy != DISPLAY) return egl_fail(EGL_BAD_DISPLAY);
    if (display_fd >= 0) close(display_fd);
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

/* The kernel owns the corresponding two SM 2.0 programs. Match the exact
 * supported GLSL tokens. Whitespace can vary but cannot split identifiers,
 * join adjacent tokens, or conceal trailing operations. */
static const char vertex_shader[] =
    "attribute vec3 position; attribute vec3 color; varying lowp vec3 tint;"
    "void main(){ gl_Position = vec4(position, 1.0); tint = color; }";
static const char fragment_shader[] =
    "varying lowp vec3 tint; void main(){ gl_FragColor = vec4(tint, 1.0); }";

static int word_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '.';
}

static int shader_matches(const char *source, const char *target)
{
    for (;;) {
        source += strspn(source, " \t\r\n");
        target += strspn(target, " \t\r\n");
        if (!*source || !*target) return *source == *target;
        unsigned n = 1;
        if (word_char(*target)) {
            while (word_char(target[n])) ++n;
            if (strncmp(source, target, n) || word_char(source[n])) return 0;
        } else if (*source != *target) return 0;
        source += n;
        target += n;
    }
}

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
    if (s) s->compiled = shader_matches(s->text, id == 1 ? vertex_shader : fragment_shader);
}

static const char unsupported[] = "Usherb SVGA3D supports only the position/color shader pair";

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

void glLinkProgram(GLuint prog)
{
    if (prog != 3 || !g.program || !current) gl_fail(GL_INVALID_VALUE);
    else g.linked = g.attached == 3 && g.vs.compiled && g.ps.compiled;
}

void glGetProgramiv(GLuint prog, GLenum pname, GLint *out)
{
    if (prog != 3 || !g.program || !current) gl_fail(GL_INVALID_VALUE);
    else if (pname == GL_LINK_STATUS) *out = g.linked;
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
    return !strcmp(name, "position") ? POSITION : !strcmp(name, "color") ? COLOR : -1;
}

void glViewport(GLint x, GLint y, GLsizei width, GLsizei height)
{
    if (!current || x || y || width != EDGE || height != EDGE) gl_fail(GL_INVALID_OPERATION);
}

void glClearColor(GLfloat r, GLfloat green, GLfloat b, GLfloat a)
{
    if (!current || !(r >= 0 && r <= 1 && green >= 0 && green <= 1 &&
                      b >= 0 && b <= 1 && a == 1)) {
        gl_fail(GL_INVALID_VALUE);
        return;
    }
    g.clear_color = ((unsigned)(r * 255 + 0.5f) << 16) |
                    ((unsigned)(green * 255 + 0.5f) << 8) | (unsigned)(b * 255 + 0.5f);
}

void glClear(GLbitfield mask)
{
    if (!current || mask != (GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT)) {
        gl_fail(GL_INVALID_OPERATION);
        return;
    }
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

void glEnableVertexAttribArray(GLuint index)
{
    if (!current || index > COLOR) gl_fail(GL_INVALID_VALUE);
    else g.attrs[index].enabled = 1;
}

void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                           GLsizei stride, const void *ptr)
{
    if (!current || index > COLOR || size != 3 || stride < 0 || !ptr) {
        gl_fail(GL_INVALID_VALUE);
        return;
    }
    if (type != GL_FLOAT && !(index == COLOR && type == GL_UNSIGNED_BYTE && normalized)) {
        gl_fail(GL_INVALID_ENUM);
        return;
    }
    g.attrs[index].type = type;
    g.attrs[index].ptr = ptr;
    g.attrs[index].stride = stride ? (unsigned)stride : type == GL_FLOAT ? 12 : 3;
}

static int read_vec(unsigned attr, unsigned index, float out[3])
{
    const struct attribute *a = &g.attrs[attr];
    if (!a->enabled || !a->ptr || index > (UINTPTR_MAX - (uintptr_t)a->ptr) / a->stride)
        return 0;
    const unsigned char *src = a->ptr + (uintptr_t)index * a->stride;
    if (a->type == GL_FLOAT) memcpy(out, src, 3 * sizeof(float));
    else for (unsigned i = 0; i < 3; ++i) out[i] = src[i] / 255.0f;
    float min = attr == POSITION ? -1 : 0;
    for (unsigned i = 0; i < 3; ++i)
        if (!(out[i] >= min && out[i] <= 1)) return 0;
    return 1;
}

static int scale_ndc(float value)
{
    return (int)(value * 1024 + (value < 0 ? -0.5f : 0.5f));
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    if (mode != GL_TRIANGLES) { gl_fail(GL_INVALID_ENUM); return; }
    if (first < 0 || count < 0) { gl_fail(GL_INVALID_VALUE); return; }
    if (!current || !g.active || !g.linked || !g.cleared ||
        (g.depth && g.depth_func != GL_LEQUAL)) {
        gl_fail(GL_INVALID_OPERATION);
        return;
    }
    unsigned triangles = (unsigned)count / 3;
    if (triangles > FB3D_TRIANGLES - g.frame.count) { gl_fail(GL_OUT_OF_MEMORY); return; }
    for (unsigned i = 0; i < 3 * triangles; ++i) {
        float p[3], c[3];
        if (!read_vec(POSITION, (unsigned)first + i, p) ||
            !read_vec(COLOR, (unsigned)first + i, c)) {
            gl_fail(GL_INVALID_OPERATION);
            return;
        }
        uint32_t rgb = 0;
        for (unsigned j = 0; j < 3; ++j) rgb = (rgb << 8) | (unsigned)(c[j] * 255 + 0.5f);
        g.vertices[3 * g.frame.count + i] = (struct fb3d_vertex){
            scale_ndc(p[0]), scale_ndc(p[1]),
            g.depth ? (int)((p[2] + 1) * 512 + 0.5f) : 0, rgb
        };
    }
    g.frame.count += triangles;
    g.dirty |= triangles != 0;
}

static int submit(void)
{
    if (!current || !g.cleared) { gl_fail(GL_INVALID_OPERATION); return 0; }
    if (!g.dirty) return 1;
    struct fb3d_frame frame = g.frame;
    if (!frame.count) {
        /* A clear-only pass uses a zero-area primitive. A count of zero in
           the ioctl would be a capability query and would not clear pixels. */
        memset(g.vertices, 0, 3 * sizeof g.vertices[0]);
        frame.count = 1;
    }
    if (ioctl(display_fd, USHERB_FB_3D, &frame) || !frame.fence) {
        gl_fail(GL_INVALID_OPERATION);
        return 0;
    }
    g.frame.fence = frame.fence;
    g.dirty = 0;
    return 1;
}

void glFinish(void)
{
    if (g.dirty) submit();
}

void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type,
                  void *out)
{
    if (type != GL_UNSIGNED_BYTE || format != GL_RGBA) { gl_fail(GL_INVALID_ENUM); return; }
    if (!out || x < 0 || y < 0 || w < 0 || h < 0 || w > EDGE - x || h > EDGE - y) {
        gl_fail(GL_INVALID_VALUE);
        return;
    }
    if (!submit()) return;
    unsigned char *dst = out;
    for (int j = 0; j < h; ++j) {
        const uint32_t *src = g.pixels + (EDGE - 1 - y - j) * EDGE + x;
        for (int i = 0; i < w; ++i) {
            uint32_t px = src[i];
            *dst++ = px >> 16;
            *dst++ = px >> 8;
            *dst++ = px;
            *dst++ = px >> 24;
        }
    }
}
