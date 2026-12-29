/* SPDX-License-Identifier: GPL-2.0-only */
/* Accept only an opaque vec4 color passed unchanged through a matching
 * varying, and a position with an optional mat4 transform. No expression
 * folding, preprocessing, ignored suffixes or guessed shader semantics. */
#ifndef USHERB_SVGA_GLSL_H
#define USHERB_SVGA_GLSL_H
#include <string.h>

enum { SVGA_NAME_BYTES = 48 };
struct svga_vars {
    char position[SVGA_NAME_BYTES], color[SVGA_NAME_BYTES];
    char matrix[SVGA_NAME_BYTES], varying[SVGA_NAME_BYTES];
};

static int word_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '.';
}

static int svga_identifier(const char *s, size_t n)
{
    static const char reserved[] =
        " attribute const uniform varying break continue do for while if else in out inout "
        "float int void bool true false lowp mediump highp precision invariant discard return "
        "mat2 mat3 mat4 vec2 vec3 vec4 ivec2 ivec3 ivec4 bvec2 bvec3 bvec4 "
        "sampler2D samplerCube struct asm class union enum typedef template this packed "
        "goto switch default inline noinline volatile public static extern external interface "
        "long short double half fixed unsigned superp input output hvec2 hvec3 hvec4 "
        "dvec2 dvec3 dvec4 fvec2 fvec3 fvec4 sampler1D sampler3D sampler1DShadow "
        "sampler2DShadow sampler2DRect sampler3DRect sampler2DRectShadow sizeof cast "
        "namespace using main ";
    if (!n || n >= SVGA_NAME_BYTES || (s[0] >= '0' && s[0] <= '9') ||
        !strncmp(s, "gl_", 3) || memchr(s, '.', n)) return 0;
    char token[SVGA_NAME_BYTES + 2] = " ";
    memcpy(token + 1, s, n);
    token[n + 1] = ' ';
    token[n + 2] = 0;
    return !strstr(token, "__") && !strstr(reserved, token);
}

/* $p, $c, $m and $v bind complete identifiers. A second occurrence must
 * refer to exactly the same declaration. Literal keywords also consume
 * complete tokens, so e.g. "attributevec4" cannot match. */
static int svga_pattern(const char *s, const char *rule, struct svga_vars *vars)
{
    if (vars) memset(vars, 0, sizeof *vars);
    for (;;) {
        s += strspn(s, " \t\r\n");
        rule += strspn(rule, " \t\r\n");
        if (!*s || !*rule) return *s == *rule;
        if (vars && *rule == '$') {
            size_t n = 0;
            while (word_char(s[n])) ++n;
            if (!svga_identifier(s, n)) return 0;
            char *slot;
            switch (rule[1]) {
            case 'p': slot = vars->position; break;
            case 'c': slot = vars->color; break;
            case 'm': slot = vars->matrix; break;
            case 'v': slot = vars->varying; break;
            default: return 0;
            }
            if (*slot) {
                if (strlen(slot) != n || memcmp(slot, s, n)) return 0;
            } else {
                memcpy(slot, s, n);
                const char *all[] = {vars->position, vars->color, vars->matrix, vars->varying};
                for (unsigned i = 0; i < sizeof all / sizeof all[0]; ++i)
                    if (all[i] != slot && !strcmp(slot, all[i])) return 0;
            }
            s += n;
            rule += 2;
        } else {
            size_t n = 1;
            if (word_char(*rule)) {
                while (word_char(rule[n])) ++n;
                if (strncmp(s, rule, n) || word_char(s[n])) return 0;
            } else if (*s != *rule) return 0;
            s += n;
            rule += n;
        }
    }
}

static int shader_matches(const char *source, const char *target)
{
    return svga_pattern(source, target, NULL);
}

static int svga_vec4_program(const char *s, int vertex, struct svga_vars *vars)
{
    static const char transformed[] =
        "uniform mat4 $m; attribute vec4 $p; attribute vec4 $c; varying vec4 $v;"
        "void main(){ gl_Position = $m * $p; $v = $c; }";
    static const char direct[] =
        "attribute vec4 $p; attribute vec4 $c; varying vec4 $v;"
        "void main(){ gl_Position = $p; $v = $c; }";
    static const char fragment[] =
        "precision mediump float; varying vec4 $v; void main(){ gl_FragColor = $v; }";
    if (vertex) return svga_pattern(s, transformed, vars) || svga_pattern(s, direct, vars);
    return svga_pattern(s, fragment, vars);
}

#endif
