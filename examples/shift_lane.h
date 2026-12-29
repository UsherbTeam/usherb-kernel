/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared simulation, geometry, controls and texture checks. The desktop
   and X11 front ends own separate event loops. */
#ifndef USHERB_SHIFT_LANE_H
#define USHERB_SHIFT_LANE_H
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <time.h>
#include "../desktop.h"
#include "../fb3d.h"
#include "desktop_surface.h"
#include "svga_texture.h"

enum { GAME_TITLE, GAME_RUN, GAME_PAUSE, GAME_CRASH };
enum { SOLID_TILE, ROAD_TILE, STRIPE_TILE, PANEL_TILE, GLYPH_BASE };
struct game_state {
    int mode, lane, pointer_x;
    float x, shift;
    unsigned score, best, seed;
    struct { int lane; float z; } gates[5];
};
static struct game_state race;
static GLuint game_texture;
static GLint game_matrix;
struct game_point { float x, y, z; };
struct game_vertex { struct game_point p; GLfloat color[3], uv[2]; };
static struct game_vertex game_mesh[3 * FB3D_TEX_TRIANGLES];
static unsigned game_count;
static int game_overflow;

/* Five columns per glyph, LSB at the top. The bottom six rows of tiles
   store the HUD glyphs. The four larger tiles above are material maps. */
static const uint8_t game_font[][5] = {
    {62,81,73,69,62},{0,66,127,64,0},{98,81,73,73,70},{34,65,73,73,54},
    {24,20,18,127,16},{39,69,69,69,57},{62,73,73,73,50},{1,113,9,5,3},
    {54,73,73,73,54},{38,73,73,73,62},
    {126,9,9,9,126},{127,73,73,73,54},{62,65,65,65,34},{127,65,65,34,28},
    {127,73,73,73,65},{127,9,9,9,1},{62,65,73,73,122},{127,8,8,8,127},
    {0,65,127,65,0},{32,64,65,63,1},{127,8,20,34,65},{127,64,64,64,64},
    {127,2,12,2,127},{127,4,8,16,127},{62,65,65,65,62},{127,9,9,9,6},
    {62,65,81,33,94},{127,9,25,41,70},{38,73,73,73,50},{1,1,127,1,1},
    {63,64,64,64,63},{31,32,64,32,31},{127,32,24,32,127},{99,20,8,20,99},
    {3,4,120,4,3},{97,81,73,69,67}
};

static void game_atlas_pixels(GLubyte data[64][64][4])
{
    for (unsigned y = 0; y < 64; ++y) {
        for (unsigned x = 0; x < 64; ++x) {
            unsigned c = 255, u = x % 16;
            if (y >= 16) {
                unsigned k = (y / 8 - 2) * 8 + x / 8, col = x % 8;
                c = k < 36 && col >= 1 && col <= 5 &&
                    (game_font[k][col - 1] & (1u << (y % 8))) ? 255 : 15;
            } else if (x / 16 == ROAD_TILE) {
                c = !u || !y ? 165 : 62 + ((3 * u + 7 * y) % 12);
            } else if (x / 16 == STRIPE_TILE) {
                c = ((u + y) & 4) ? 255 : 45;
            } else if (x / 16 == PANEL_TILE) {
                c = !u || !y || u == 15 || y == 15 ? 124 :
                    y == 1 || u == 1 ? 255 : 195 - 3 * y;
            }
            data[y][x][0] = data[y][x][1] = data[y][x][2] = c;
            data[y][x][3] = 255;
        }
    }
}

static void game_atlas(void)
{
    GLubyte data[64][64][4];
    game_atlas_pixels(data);
    glGenTextures(1, &game_texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, game_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
}

static GLuint game_shader(GLenum type, const char *src)
{
    GLuint id = glCreateShader(type);
    if (!id) return 0;
    glShaderSource(id, 1, &src, NULL);
    glCompileShader(id);
    GLint ok = 0;
    glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
    return ok ? id : 0;
}

static const float game_background[] = {.055f, .039f, .145f};

static int game_init(void)
{
    GLuint vs = game_shader(GL_VERTEX_SHADER, svga_texture_vs);
    GLuint ps = game_shader(GL_FRAGMENT_SHADER, svga_texture_ps);
    if (!vs || !ps) return 0;
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, ps);
    glLinkProgram(program);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) return 0;
    glUseProgram(program);
    GLint pos = glGetAttribLocation(program, "position");
    GLint col = glGetAttribLocation(program, "color");
    GLint uv = glGetAttribLocation(program, "uv");
    GLint sampler = glGetUniformLocation(program, "atlas");
    game_matrix = glGetUniformLocation(program, "mvp");
    if (pos < 0 || col < 0 || uv < 0 || sampler < 0 || game_matrix < 0) return 0;
    glUniform1i(sampler, 0);
    game_atlas();
    glVertexAttribPointer(pos, 3, GL_FLOAT, GL_FALSE, sizeof game_mesh[0], &game_mesh[0].p);
    glVertexAttribPointer(col, 3, GL_FLOAT, GL_FALSE, sizeof game_mesh[0], game_mesh[0].color);
    glVertexAttribPointer(uv, 2, GL_FLOAT, GL_FALSE, sizeof game_mesh[0], game_mesh[0].uv);
    glEnableVertexAttribArray(pos);
    glEnableVertexAttribArray(col);
    glEnableVertexAttribArray(uv);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glViewport(0, 0, DESKTOP_W, DESKTOP_H);
    glClearColor(game_background[0], game_background[1], game_background[2], 1);
    return !glGetError();
}

static void game_quad(struct game_point a, struct game_point b,
                      struct game_point c, struct game_point d,
                      unsigned tile, uint32_t top, uint32_t bottom)
{
    if (game_count > 3 * FB3D_TEX_TRIANGLES - 6) { game_overflow = 1; return; }
    unsigned glyph = tile - GLYPH_BASE;
    float edge = tile < GLYPH_BASE ? 16 : 8;
    float u = tile < GLYPH_BASE ? 16 * tile : 8 * (glyph % 8);
    float v = tile < GLYPH_BASE ? 0 : 16 + 8 * (glyph / 8);
    const struct game_point corners[] = {a, b, c, d};
    const int order[] = {0,1,2,0,2,3};
    for (int i = 0; i < 6; ++i) {
        int n = order[i];
        uint32_t rgb = n < 2 ? top : bottom;
        game_mesh[game_count++] = (struct game_vertex){
            corners[n],
            {(rgb >> 16) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f},
            {(u + (n == 1 || n == 2 ? edge - .1f : .1f)) / 64,
             (v + (n >= 2 ? edge - .1f : .1f)) / 64}
        };
    }
}

#define POINT(x,y,z) ((struct game_point){(x),(y),(z)})
static void game_rect(float x, float y, float w, float h, float z,
                      unsigned tile, uint32_t tint)
{
    game_quad(POINT(x,y,z), POINT(x+w,y,z), POINT(x+w,y+h,z), POINT(x,y+h,z),
              tile, tint, tint);
}

static void game_text(int x, int y, int size, const char *str, uint32_t tint)
{
    for (; *str; ++str, x += size) {
        if (*str == ' ') continue;
        unsigned k = *str >= 'A' ? *str - 'A' + 10 : *str - '0';
        if (k < 36) game_rect(x,y,size,size,0,GLYPH_BASE + k,tint);
    }
}

static void game_box(float x, float y, float z, float w, float h, float length,
                     unsigned front, uint32_t color)
{
    float l = x - w / 2, r = l + w, far = z + length;
    game_rect(l,y+h,w,-h,z,front,color);
    game_quad(POINT(l,y+h,far), POINT(r,y+h,far), POINT(r,y+h,z), POINT(l,y+h,z),
              PANEL_TILE, 0xffffff, color);
    for (int side = 0; side < 2; ++side) {
        float a = side ? l : r;
        game_quad(POINT(a,y+h,z), POINT(a,y+h,far), POINT(a,y,far), POINT(a,y,z),
                  PANEL_TILE, color, 0x271944);
    }
}

/* Camera faces +Z. Clip w = z, near = 1, far = 80. Depth is shared
   by road, vehicles and barriers, independent of submission order. */
static const float game_lens[] = {.96f,0,0,0, 0,1.28f,0,0, 0,.20f,81.f/79,1,
                                  0,-2.944f,-160.f/79,0};
static const float game_ortho[] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,-1,1};

static void game_scene_mesh(void)
{
    game_quad(POINT(-68,40,64), POINT(68,40,64), POINT(68,-6,64), POINT(-68,-6,64),
              SOLID_TILE, 0x130f3d, 0xd74581);
    for (int i = 0; i < 18; ++i) {
        float y = (i - 8.5f) * .78f, x = sqrtf(49 - y*y);
        game_rect(-x,11+y,2*x,.48f+.016f*i,52,SOLID_TILE,0xff5077u + i * 0x0800u);
    }
    for (int i = 0; i < 24; ++i) {
        float h = 2 + (i*37 % 11) * .59f;
        game_rect(-34 + i * 2.85f,h,2.88f,-h,32,PANEL_TILE,0x423764);
    }
    for (int i = 0; i < 19; ++i) {
        float z = 2.5f + 2*i - race.shift;
        for (int lane = -1; lane <= 1; ++lane) {
            float x = 2 * lane;
            game_quad(POINT(x-1,0,z+2), POINT(x+1,0,z+2), POINT(x+1,0,z),
                      POINT(x-1,0,z), ROAD_TILE, 0x7981d5, 0x655eb2);
        }
        for (int side = -1; side <= 1; side += 2) {
            float a = 3 * side, b = 3.13f * side;
            game_quad(POINT(a,0,z+2), POINT(b,0,z+2), POINT(b,0,z), POINT(a,0,z),
                      STRIPE_TILE, 0x49ffda, 0x1dbef4);
        }
    }
    for (int i = 0; i < 5; ++i)
        if (race.gates[i].z < 39)
            game_box(2*race.gates[i].lane,0,race.gates[i].z,1.52f,1.25f,.6f,
                     STRIPE_TILE,0xff793b);
    float x = race.x;
    game_box(x,.10f,3.55f,1.24f,.43f,1.65f,PANEL_TILE,
             race.mode == GAME_CRASH ? 0xff3037 : 0x23ffe1);
    game_box(x,.53f,3.92f,.84f,.30f,.84f,SOLID_TILE,0x2d1f6b);
    game_rect(x-.51f,.41f,.34f,-.09f,3.54f,SOLID_TILE,0xff4c83);
    game_rect(x+.17f,.41f,.34f,-.09f,3.54f,SOLID_TILE,0xff4c83);
}

static void game_scene(void)
{
    glUniformMatrix4fv(game_matrix, 1, GL_FALSE, game_lens);
    game_scene_mesh();
    glDrawArrays(GL_TRIANGLES, 0, game_count);
}

static void game_hud_mesh(void)
{
    unsigned start = game_count;
    game_rect(16,12,262,48,0,SOLID_TILE,0x0d102c);
    game_rect(24,20,32,32,0,STRIPE_TILE,0xffffff);
    game_text(70,26,20,"SHIFT LANE",0x5affea);
    char score[48];
    snprintf(score, sizeof score, "SCORE %05u  BEST %05u", race.score % 100000, race.best % 100000);
    game_rect(400,12,384,48,0,SOLID_TILE,0x0d102c);
    game_text(416,28,16,score,0xffca7c);
    if (race.mode != GAME_RUN) {
        const char *title = race.mode == GAME_TITLE ? "DODGE THE GATES" :
                            race.mode == GAME_PAUSE ? "  GAME PAUSED  " : "    CRASHED    ";
        game_rect(144,144,512,116,0,SOLID_TILE,0x0d102c);
        game_rect(144,144,512,4,0,SOLID_TILE,0x49ffda);
        game_text(175,168,30,title,race.mode == GAME_CRASH ? 0xff7575 : 0xf3eeff);
        game_text(200,218,16,"PRESS SPACE OR LEFT CLICK",0x5affea);
    }
    game_rect(168,552,464,32,0,SOLID_TILE,0x0d102c);
    game_text(184,562,12,"ARROWS MOVE   SPACE PAUSE   ESC EXIT",0xe7dfff);
    for (unsigned i = start; i < game_count; ++i) {
        game_mesh[i].p.x = game_mesh[i].p.x / 400 - 1;
        game_mesh[i].p.y = 1 - game_mesh[i].p.y / 300;
    }
}

static void game_hud(void)
{
    unsigned start = game_count;
    glUniformMatrix4fv(game_matrix, 1, GL_FALSE, game_ortho);
    game_hud_mesh();
    glDrawArrays(GL_TRIANGLES, start, game_count - start);
}
#undef POINT

static int game_paint(EGLDisplay dpy, EGLSurface s, int verify)
{
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    game_count = game_overflow = 0;
    game_scene();
    game_hud();
    if (game_overflow || glGetError()) return 0;
    if (verify) {
        /* Sample interiors of adjacent bands in the striped HUD emblem.
           This checks the actual client texture as well as the kernel probe. */
        GLubyte row[9][4] = {{0}};
        glReadPixels(27, DESKTOP_H - 1 - 22, 9, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
        if (glGetError()) return 0;
        for (int i = 0; i < 3; ++i)
            if (row[0][i] != 45 || row[8][i] != 255) return 0;
        if (row[0][3] != 255 || row[8][3] != 255) return 0;
    }
    return eglSwapBuffers(dpy, s);
}

static void game_reset(int mode)
{
    race = (struct game_state){.mode = mode, .pointer_x = 400, .best = race.best, .seed = 71};
    for (int i = 0; i < 5; ++i) {
        race.gates[i].lane = (i + 1) % 3 - 1;
        race.gates[i].z = 14 + i * 9;
    }
}

/* Fixed 10 ms substeps prevent skipping a barrier during slow readback. */
static void game_step(void)
{
    if (race.mode != GAME_RUN) return;
    float dx = 2 * race.lane - race.x;
    race.x += dx > .135f ? .135f : dx < -.135f ? -.135f : dx;
    float travel = .075f + .002f * (race.score < 40 ? race.score : 40);
    race.shift += travel;
    if (race.shift >= 2) race.shift -= 2;
    for (int i = 0; i < 5; ++i) {
        float z = race.gates[i].z -= travel;
        if (z <= 5.2f && z + .6f >= 3.55f && fabsf(race.x - 2*race.gates[i].lane) < 1.38f) {
            race.mode = GAME_CRASH;
            return;
        }
        if (z < 1.5f) {
            race.gates[i].z += 45;
            race.seed = race.seed * 1664525u + 1013904223u;
            race.gates[i].lane = (int)((race.seed >> 16) % 3) - 1;
            if (++race.score > race.best) race.best = race.score;
        }
    }
}

/* Both front ends translate local user input to these events. */
static int game_event(const struct input_event *e)
{
    if (e->type == EV_SYN && e->code == SYN_CONFIG) return -1;
    if (e->type == EV_ABS && e->code == ABS_X) race.pointer_x = e->value;
    if (e->type != EV_KEY || e->value != 1) return 0;
    if (e->code == KEY_ESC) return -1;
    if (e->code == KEY_SPACE || e->code == BTN_LEFT) {
        if (race.mode == GAME_TITLE || race.mode == GAME_CRASH) game_reset(GAME_RUN);
        else if (race.mode == GAME_PAUSE) race.mode = GAME_RUN;
        else if (e->code == KEY_SPACE) race.mode = GAME_PAUSE;
        else race.lane = race.pointer_x < 300 ? -1 : race.pointer_x > 500 ? 1 : 0;
        return 1;
    }
    if (race.mode == GAME_RUN) {
        if ((e->code == KEY_LEFT || e->code == KEY_A) && race.lane > -1) --race.lane;
        if ((e->code == KEY_RIGHT || e->code == KEY_D) && race.lane < 1) ++race.lane;
    }
    return 0;
}

static long game_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

#endif
