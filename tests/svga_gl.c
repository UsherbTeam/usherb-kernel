/* SPDX-License-Identifier: GPL-2.0-only */
/* Host-side translation and failure paths. No GPU or rendering expected. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../fb3d.h"

static int enabled, draws, complete, render_open = 1, raw_opens;
static int sample_enabled, sample_corrupt, sample_draws;
static uid_t mock_geteuid(void) { return 1000; }
static int mock_open(const char *path, int flags)
{
    assert(flags & O_RDWR);
    if (!strcmp(path, "/dev/fb0")) { ++raw_opens; return 17; }
    assert(!strcmp(path, USHERB_3D_DEVICE));
    return render_open ? 17 : -1;
}

static int mock_close(int fd) { assert(fd == 17); return 0; }

static int mock_ioctl(int fd, unsigned long op, void *arg)
{
    assert(fd == 17);
    if (op == USHERB_FB_3D_TEX) {
        struct fb3d_texture *tex = arg;
        struct fb3d_frame *f = &tex->view.frame;
        if (!f->count) return sample_enabled ? 0 : -1;
        const struct fb3d_tex_vertex *v = (const void *)(uintptr_t)f->vertices;
        const uint32_t *atlas = (const void *)(uintptr_t)tex->texels;
        uint32_t *p = (void *)(uintptr_t)f->pixels;
        assert(sample_enabled && !f->fence && tex->tex_width == 64 && tex->tex_height == 64);
        assert(f->count <= FB3D_TEX_TRIANGLES && f->count > 300);
        assert(tex->view.width == 800 && tex->view.height == 600);
        assert(atlas[64 + 33] == 0x2d2d2d && atlas[64 + 37] == 0xffffff);
        int perspective = 0, overlay = 0;
        for (unsigned i = 0; i < 3 * f->count; ++i) {
            assert(v[i].clip.w > 0 && v[i].clip.rgb);
            assert(v[i].u >= 0 && v[i].u <= 65536 && v[i].v >= 0 && v[i].v <= 65536);
            if (v[i].clip.w > 65536 && v[i].clip.z > 0) ++perspective;
            if (v[i].clip.w == 65536 && !v[i].clip.z && v[i].v > 16384) ++overlay;
        }
        assert(perspective >= 600 && overlay >= 120);
        /* Known HUD samples only. No software rendering or GPU result. */
        p[22 * 800 + 27] = 0xff000000u | atlas[64 + 33];
        p[22 * 800 + 35] = sample_corrupt ? 0 : 0xff000000u | atlas[64 + 37];
        ++sample_draws;
        f->fence = complete ? 100 + sample_draws : 0;
        return 0;
    }
    assert(op == USHERB_FB_3D_SIZE);
    struct fb3d_frame_size *r = arg;
    struct fb3d_frame *f = &r->frame;
    if (!f->count) return enabled ? 0 : -1;
    struct fb3d_clip_vertex *v = (struct fb3d_clip_vertex *)(uintptr_t)f->vertices;
    uint32_t *p = (uint32_t *)(uintptr_t)f->pixels;
    assert(!f->fence);
    if (r->width == 800 && r->height == 600) {
        assert(f->count == 896 && f->background == 0x060a17);
        assert(v[0].w > 0 && v[0].w != v[1].w);
        for (unsigned i = 0; i < 3 * f->count; ++i)
            assert(v[i].z > 0 && v[i].z < v[i].w && v[i].rgb);
        /* Sentinel pattern checks packed BGRX presentation and the client's
           empty-viewport rejection. This mock does not rasterize geometry. */
        for (int i = 0; i < 800 * 600; ++i) p[i] = 0xff060a17;
        for (int i = 80; i < 160; ++i) p[299 * 800 + i] = 0xffee5511;
        p[0] = 0xff112233;
        p[800 * 600 - 1] = 0xff456789;
    } else {
        assert(r->width == 256 && r->height == 256);
        assert(f->count == 1 && f->background == 0x0080ff);
        assert(v[0].x == -32768 && !v[0].y && v[0].z == 16384 && v[0].rgb == 0x102030);
        assert(v[1].x == 32768 && !v[1].y && v[1].z == 32768 && v[1].rgb == 0xffffff);
        assert(!v[2].x && v[2].y == 65536 && v[2].z == 65536 && !v[2].rgb);
        assert(v[0].w == 65536 && v[1].w == 65536 && v[2].w == 65536);
        p[255*256+3] = 0xff012345;
        p[3] = 0xff987654;
    }
    ++draws;
    f->fence = complete ? 99 + draws : 0;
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

#define main window_main
#include "../examples/svga-window.c"
#undef main
#define main game_main
#include "../examples/svga-game.c"
#undef main

static int key_event(unsigned code)
{
    struct input_event e = {.type = EV_KEY, .code = code, .value = 1};
    return game_event(&e);
}

static void test_game(void)
{
    game_reset(GAME_TITLE);
    assert(key_event(KEY_SPACE) && race.mode == GAME_RUN);
    for (int i = 0; i < 160; ++i) game_step();
    assert(race.mode == GAME_CRASH && !race.score);
    assert(key_event(KEY_SPACE) && race.mode == GAME_RUN);
    key_event(KEY_LEFT);
    key_event(KEY_LEFT);
    for (int i = 0; i < 180; ++i) game_step();
    assert(race.mode == GAME_RUN && race.x == -2 && race.score == 1 && race.best == 1);
    assert(key_event(KEY_SPACE) && race.mode == GAME_PAUSE);
    float before = race.shift;
    game_step();
    assert(before == race.shift);
    assert(key_event(BTN_LEFT) && race.mode == GAME_RUN);
    struct input_event move = {.type = EV_ABS, .code = ABS_X, .value = 690};
    game_event(&move);
    assert(key_event(BTN_LEFT) && race.lane == 1);
    key_event(KEY_A);
    assert(!race.lane);
    key_event(KEY_RIGHT);
    assert(race.lane == 1);
    struct input_event close_window = {.type = EV_SYN, .code = SYN_CONFIG};
    assert(game_event(&close_window) < 0 && key_event(KEY_ESC) < 0);
}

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
    EGLint requirements[] = {EGL_SURFACE_TYPE,EGL_PIXMAP_BIT,EGL_NONE};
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
    glDrawArrays(GL_TRIANGLES, 0, 3 * (FB3D_MAX_TRIANGLES + 1));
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
    /* A real client builds the mesh, indexed buffers and a perspective
       matrix. Verify that only completed submissions reach the window. */
    assert(eglInitialize(d, NULL, NULL));
    requirements[1] = EGL_WINDOW_BIT;
    assert(eglChooseConfig(d, requirements, &cfg, 1, &n) && n == 1);
    static struct desktop_surface desktop;
    EGLNativeWindowType native = (EGLNativeWindowType)(uintptr_t)&desktop;
    assert(!eglCreateWindowSurface(d, cfg, native, NULL));
    assert(eglGetError() == EGL_BAD_NATIVE_WINDOW);
    desktop.magic = DESKTOP_MAGIC;
    s = eglCreateWindowSurface(d, cfg, native, NULL);
    assert(s && eglQuerySurface(d, s, EGL_WIDTH, &n) && n == 800);
    assert(eglQuerySurface(d, s, EGL_HEIGHT, &n) && n == 600);
    c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, api);
    assert(c && eglMakeCurrent(d, s, s, c));
    assert(init_scene());
    assert(paint(d, s, 0, 1) && draws == 3 && desktop.sequence == 2);
    assert(desktop.pixels[0] == 0xff112233 && desktop.pixels[800*600-1] == 0xff456789);
    complete = 0;
    assert(!paint(d, s, .1f, 0) && draws == 4 && desktop.sequence == 2);
    assert(eglGetError() == EGL_BAD_ACCESS && glGetError() == GL_INVALID_OPERATION);
    complete = 1;
    assert(paint(d, s, .5f, 0) && draws == 5 && desktop.sequence == 4);
    glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_INT, NULL);
    assert(glGetError() == GL_INVALID_ENUM);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, 1, indices, GL_DYNAMIC_DRAW);
    glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, NULL);
    assert(glGetError() == GL_INVALID_OPERATION && draws == 5);
    glDeleteBuffers(2, buffers);
    assert(!glGetError());
    assert(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    assert(eglDestroyContext(d, c) && eglDestroySurface(d, s) && eglTerminate(d));
    assert(eglInitialize(d, NULL, NULL));
    s = eglCreateWindowSurface(d, cfg, native, NULL);
    c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, api);
    assert(s && c && eglMakeCurrent(d, s, s, c));
    assert(!game_init() && !sample_draws); /* texture capability denied */
    assert(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    assert(eglDestroyContext(d, c));
    c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, api);
    assert(c && eglMakeCurrent(d, s, s, c));
    sample_enabled = 1;
    assert(game_init());
    game_reset(GAME_TITLE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    assert(glGetError() == GL_INVALID_ENUM);
    glUniform1i(1, 2);
    assert(glGetError() == GL_INVALID_VALUE);
    static GLubyte rgba[FB3D_TEX_BYTES];
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 63, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    assert(glGetError() == GL_INVALID_VALUE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    assert(glGetError() == GL_INVALID_VALUE); /* nonopaque */
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3 * (FB3D_TEX_TRIANGLES + 1));
    assert(glGetError() == GL_OUT_OF_MEMORY);
    const GLfloat identity[] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    glUniformMatrix4fv(game_matrix, 1, GL_FALSE, identity);
    game_mesh[0].uv[0] = 1.01f;
    glDrawArrays(GL_TRIANGLES, 0, 3);
    assert(glGetError() == GL_INVALID_OPERATION && !sample_draws);
    sample_corrupt = 1;
    assert(!game_paint(d, s, 1) && sample_draws == 1 && desktop.sequence == 4);
    sample_corrupt = 0;
    complete = 0;
    assert(!game_paint(d, s, 1) && sample_draws == 2 && desktop.sequence == 4);
    complete = 1;
    assert(game_paint(d, s, 1) && sample_draws == 3 && desktop.sequence == 6);
    assert(desktop.pixels[22 * 800 + 27] == 0xff2d2d2d);
    test_game();
    assert(game_paint(d, s, 0) && sample_draws == 4 && desktop.sequence == 8);
    /* Pending geometry retains its copied atlas after application deletion. */
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    game_count = 0;
    game_scene();
    game_hud();
    glDeleteTextures(1, &game_texture);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    assert(glGetError() == GL_INVALID_OPERATION);
    assert(eglSwapBuffers(d, s) && sample_draws == 5 && desktop.sequence == 10);
    assert(!glGetError() && !raw_opens);
    assert(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    assert(eglDestroyContext(d, c) && eglDestroySurface(d, s) && eglTerminate(d));
    puts("Shift Lane textures, controls, collision and presentation checked with a mock ioctl");
    puts("EGL/GLES adapter and indexed SVGA window checks passed with a mock ioctl");
    return 0;
}
