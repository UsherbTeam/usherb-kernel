/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional Win64 OpenGL 2.1 diagnostic. Resolve the real OpenGL exports
 * through WGL after making the window context current. No driver calls. */
#ifndef USHERB_WINE_WGL_SVGA_H
#define USHERB_WINE_WGL_SVGA_H
#include <GL/glext.h>
#include <stdint.h>

enum { US_SOFTWARE, US_MODEL, US_DEVICE };
static int private_wgl;
static GLuint board_program, board_vbo;

#define BOARD_EXPORTS(X) \
    X(CreateShader, CREATESHADER) \
    X(ShaderSource, SHADERSOURCE) \
    X(CompileShader, COMPILESHADER) \
    X(GetShaderiv, GETSHADERIV) \
    X(DeleteShader, DELETESHADER) \
    X(CreateProgram, CREATEPROGRAM) \
    X(AttachShader, ATTACHSHADER) \
    X(BindAttribLocation, BINDATTRIBLOCATION) \
    X(LinkProgram, LINKPROGRAM) \
    X(GetProgramiv, GETPROGRAMIV) \
    X(UseProgram, USEPROGRAM) \
    X(DeleteProgram, DELETEPROGRAM) \
    X(GetUniformLocation, GETUNIFORMLOCATION) \
    X(Uniform4f, UNIFORM4F) \
    X(GenBuffers, GENBUFFERS) \
    X(BindBuffer, BINDBUFFER) \
    X(BufferData, BUFFERDATA) \
    X(DeleteBuffers, DELETEBUFFERS) \
    X(VertexAttribPointer, VERTEXATTRIBPOINTER) \
    X(EnableVertexAttribArray, ENABLEVERTEXATTRIBARRAY)

#define DECLARE(name, type) static PFNGL##type##PROC gl_##name;
BOARD_EXPORTS(DECLARE)
#undef DECLARE

static void board_exports(void)
{
#define LOAD(name, type) do { \
        union { PROC proc; PFNGL##type##PROC fn; } entry; \
        entry.proc = wglGetProcAddress("gl" #name); \
        if ((uintptr_t)entry.proc <= 3 || (uintptr_t)entry.proc == UINTPTR_MAX) ExitProcess(132); \
        gl_##name = entry.fn; \
    } while (0);
    BOARD_EXPORTS(LOAD)
#undef LOAD
#undef BOARD_EXPORTS
}

static GLuint board_shader(GLenum type, const GLchar *source)
{
    GLint ok = 0;
    GLuint shader = gl_CreateShader(type);
    if (!shader) ExitProcess(133);
    gl_ShaderSource(shader, 1, &source, NULL);
    gl_CompileShader(shader);
    gl_GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) ExitProcess(134);
    return shader;
}

static void board_setup(const char *renderer)
{
    const char *name = private_wgl == US_MODEL ? "Usherb Gallium SVGA (host ioctl model)" :
                                                "Usherb Gallium SVGA (limited)";
    if (!renderer || !strstr(renderer, name) || strstr(renderer, "llvmpipe") ||
        strstr(renderer, "softpipe") || strstr(renderer, "swrast")) ExitProcess(131);
    board_exports();
    GLuint vs = board_shader(GL_VERTEX_SHADER, "#version 120\n"
        "attribute vec4 point, tint; uniform vec4 shift; varying vec4 rgb;\n"
        "void main() { gl_Position = point + shift; rgb = tint; }\n");
    GLuint fs = board_shader(GL_FRAGMENT_SHADER, "#version 120\n"
        "varying vec4 rgb; void main() { gl_FragColor = rgb; }\n");
    board_program = gl_CreateProgram();
    if (!board_program) ExitProcess(135);
    gl_AttachShader(board_program, vs);
    gl_AttachShader(board_program, fs);
    gl_BindAttribLocation(board_program, 0, "point");
    gl_BindAttribLocation(board_program, 1, "tint");
    gl_LinkProgram(board_program);
    GLint ok = 0;
    gl_GetProgramiv(board_program, GL_LINK_STATUS, &ok);
    if (!ok) ExitProcess(136);
    gl_DeleteShader(vs);
    gl_DeleteShader(fs);
    gl_UseProgram(board_program);
    GLint shift = gl_GetUniformLocation(board_program, "shift");
    if (shift < 0) ExitProcess(137);
    gl_Uniform4f(shift, 0.125f, 0, 0, 0);

    /* Each board has its own nine vertices in the same VBO. The uniform
     * translates all triangles to the observer's expected window positions. */
    GLfloat vertices[27][8];
    for (int step = 0; step < 3; ++step) {
        for (int i = 0; i < 3; ++i) {
            DWORD rgb = i == step ? teal : i < step ? gold : blue;
            for (int j = 0; j < 3; ++j) {
                int x = 64 + i * 96 + (j == 0 ? -30 : j == 1 ? 30 : 0);
                int y = j == 2 ? 64 : 124;
                GLfloat *p = vertices[9 * step + 3 * i + j];
                p[0] = 2.0f * x / WIDTH - 1.125f;
                p[1] = 1.0f - 2.0f * y / HEIGHT;
                p[2] = 0;
                p[3] = p[7] = 1;
                for (int c = 0; c < 3; ++c) p[4 + c] = ((rgb >> (16 - 8*c)) & 255) / 255.0f;
            }
        }
    }
    gl_GenBuffers(1, &board_vbo);
    if (!board_vbo) ExitProcess(138);
    gl_BindBuffer(GL_ARRAY_BUFFER, board_vbo);
    gl_BufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);
    for (unsigned i = 0; i < 2; ++i) {
        gl_VertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, sizeof vertices[0],
                               (const void *)(uintptr_t)(i * 4 * sizeof(GLfloat)));
        gl_EnableVertexAttribArray(i);
    }
    glViewport(0, 0, WIDTH, HEIGHT);
    glDisable(GL_DITHER);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDrawBuffer(GL_BACK);
    glReadBuffer(GL_BACK);
    if (glGetError() != GL_NO_ERROR) ExitProcess(139);
}

static void board_swap(void)
{
    glClearColor(13.0f / 255, 27.0f / 255, 50.0f / 255, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 9 * frame, 9);
    GLubyte row[WIDTH][4] = {0};
    glReadPixels(0, HEIGHT - 1 - 96, WIDTH, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
    if (glGetError() != GL_NO_ERROR) ExitProcess(140);
    for (int i = -1; i < 3; ++i) {
        const GLubyte *p = row[i < 0 ? 8 : 64 + 96 * i];
        DWORD rgb = i < 0 ? background : color(i);
        if (p[0] != ((rgb >> 16) & 255) || p[1] != ((rgb >> 8) & 255) ||
            p[2] != (rgb & 255) || p[3] != 255) ExitProcess(141);
    }
    if (!SwapBuffers(dc) || glGetError() != GL_NO_ERROR) ExitProcess(142);
}

static void board_finish(void)
{
    gl_DeleteBuffers(1, &board_vbo);
    gl_UseProgram(0);
    gl_DeleteProgram(board_program);
    if (glGetError() != GL_NO_ERROR) ExitProcess(143);
}
#endif
