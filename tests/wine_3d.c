/* SPDX-License-Identifier: GPL-2.0-only */
/* Three original Win32 frames, drawn with WGL or Direct3D 9. The Unix
 * observer verifies the actual X11 surface before sending each click. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <GL/gl.h>
#include <string.h>
#include <wchar.h>

enum { WIDTH = 320, HEIGHT = 192 };
static HDC dc;
static HGLRC context;
static IDirect3D9 *d3d;
static IDirect3DDevice9 *device;
static int ready, use_d3d, frame, painted = -1;
static const DWORD teal = 0xff49dcca, gold = 0xffffb938, blue = 0xff243756;
static const DWORD background = 0xff0d1b32;

static DWORD color(int index)
{
    return index == frame ? teal : index < frame ? gold : blue;
}

#include "wine_wgl_svga.h"

static void wgl_start(HWND window)
{
    PIXELFORMATDESCRIPTOR request = {0};
    request.nSize = sizeof request;
    request.nVersion = 1;
    request.dwFlags = PFD_DRAW_TO_WINDOW | PFD_DOUBLEBUFFER | PFD_SUPPORT_OPENGL;
    request.iPixelType = PFD_TYPE_RGBA;
    request.cColorBits = 24;
    if (private_wgl) request.cAlphaBits = 8;
    request.iLayerType = PFD_MAIN_PLANE;
    dc = GetDC(window);
    int format = dc ? ChoosePixelFormat(dc, &request) : 0;
    if (!format || !SetPixelFormat(dc, format, &request)) ExitProcess(110);
    context = wglCreateContext(dc);
    if (!context || !wglMakeCurrent(dc, context)) ExitProcess(111);
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    if (private_wgl) {
        board_setup(renderer);
        return;
    }
    if (!renderer || !strstr(renderer, "llvmpipe")) ExitProcess(112);
    glDisable(GL_DITHER);
    glViewport(0, 0, WIDTH, HEIGHT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, WIDTH, HEIGHT, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glReadBuffer(GL_BACK);
    glDrawBuffer(GL_BACK);
}

static void wgl_draw(void)
{
    glClearColor(13.0f / 255, 27.0f / 255, 50.0f / 255, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_TRIANGLES);
    for (int i = 0; i < 3; ++i) {
        GLint x = 64 + i * 96;
        DWORD rgb = color(i);
        glColor3ub((GLubyte)(rgb >> 16), (GLubyte)(rgb >> 8), (GLubyte)rgb);
        glVertex2i(x - 30, 124);
        glVertex2i(x + 30, 124);
        glVertex2i(x, 64);
    }
    glEnd();
    GLubyte pixel[4];
    glReadPixels(64 + frame * 96, HEIGHT - 1 - 96, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    if (glGetError() != GL_NO_ERROR || pixel[0] != 73 || pixel[1] != 220 || pixel[2] != 202)
        ExitProcess(113);
    if (!SwapBuffers(dc)) ExitProcess(114);
}

static void d3d_start(HWND window)
{
    /* Load the real WineD3D adapter only after selecting the X11 driver.
     * The separate WGL run has no dependency on d3d9 or wined3d. */
    HMODULE module = LoadLibraryW(L"d3d9.dll");
    union {
        FARPROC address;
        IDirect3D9 *(WINAPI *create)(UINT);
    } api;
    if (!module || !GetModuleHandleW(L"wined3d.dll")) ExitProcess(115);
    api.address = GetProcAddress(module, "Direct3DCreate9");
    if (!api.address || !(d3d = api.create(D3D_SDK_VERSION))) ExitProcess(116);
    D3DPRESENT_PARAMETERS params = {0};
    params.BackBufferWidth = WIDTH;
    params.BackBufferHeight = HEIGHT;
    params.BackBufferCount = 1;
    params.BackBufferFormat = D3DFMT_UNKNOWN;
    params.Windowed = TRUE;
    params.hDeviceWindow = window;
    params.SwapEffect = D3DSWAPEFFECT_DISCARD;
    params.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    if (FAILED(IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                      D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE,
                                      &params, &device))) ExitProcess(117);
    if (FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_LIGHTING, FALSE)) ||
        FAILED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE)) ||
        FAILED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZRHW | D3DFVF_DIFFUSE)) ||
        FAILED(IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1)) ||
        FAILED(IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLORARG1, D3DTA_DIFFUSE)))
        ExitProcess(118);
}

struct vertex {
    float x, y, z, rhw;
    DWORD color;
};

static void d3d_draw(void)
{
    if (FAILED(IDirect3DDevice9_Clear(device, 0, NULL, D3DCLEAR_TARGET, background, 1, 0)) ||
        FAILED(IDirect3DDevice9_BeginScene(device))) ExitProcess(119);
    struct vertex triangles[9];
    for (int i = 0; i < 3; ++i) {
        float x = 64 + i * 96;
        DWORD rgb = color(i);
        triangles[3 * i]     = (struct vertex){x - 30, 124, 0, 1, rgb};
        triangles[3 * i + 1] = (struct vertex){x + 30, 124, 0, 1, rgb};
        triangles[3 * i + 2] = (struct vertex){x, 64, 0, 1, rgb};
    }
    if (FAILED(IDirect3DDevice9_DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, 3,
                                                triangles, sizeof(struct vertex))) ||
        FAILED(IDirect3DDevice9_EndScene(device)) ||
        IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL) != D3D_OK) ExitProcess(120);
}

static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l)
{
    switch (message) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        if (!BeginPaint(window, &ps)) ExitProcess(121);
        if (frame < 3 && ready) {
            if (use_d3d) d3d_draw();
            else if (!private_wgl) wgl_draw();
            else if (painted != frame) board_swap();
            painted = frame;
        }
        if (!EndPaint(window, &ps)) ExitProcess(121);
        return 0;
    }
    case WM_LBUTTONUP: {
        int dx = (int)(short)LOWORD(l) - 64 - frame * 96;
        int dy = (int)(short)HIWORD(l) - 96;
        if (painted != frame || dx < -10 || dx > 10 || dy < -10 || dy > 10) return 0;
        if (++frame == 3) PostQuitMessage(0);
        else {
            InvalidateRect(window, NULL, FALSE);
            UpdateWindow(window);
        }
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, w, l);
    }
}

int wmain(int argc, wchar_t **argv)
{
    if (argc != 2) return 122;
    use_d3d = !wcscmp(argv[1], L"--d3d9");
    if (!wcscmp(argv[1], L"--wgl-model")) private_wgl = US_MODEL;
    if (!wcscmp(argv[1], L"--wgl-svga")) private_wgl = US_DEVICE;
    if (!private_wgl && !use_d3d && wcscmp(argv[1], L"--wgl")) return 122;
    if (!LoadLibraryW(L"winex11.drv")) return 123;
    WNDCLASSW cls = {0};
    cls.hInstance = GetModuleHandleW(NULL);
    cls.style = CS_OWNDC;
    cls.lpfnWndProc = procedure;
    cls.lpszClassName = L"UsherbRender";
    if (!RegisterClassW(&cls)) return 124;
    /* Wine's GL child can inherit the top-level screen coordinates
     * as its offset inside this popup. Use the private screen origin
     * so the whole 320x192 surface is visible without a desktop WM. */
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, cls.lpszClassName,
                                  L"Usherb Beacon Render", WS_POPUP, 0, 0, WIDTH, HEIGHT,
                                  NULL, NULL, cls.hInstance, NULL);
    if (!window) return 127;
    ShowWindow(window, SW_SHOWNOACTIVATE);
    if (use_d3d) d3d_start(window);
    else wgl_start(window);
    ready = 1;
    InvalidateRect(window, NULL, FALSE);
    UpdateWindow(window);
    MSG msg;
    int result;
    while ((result = GetMessageW(&msg, NULL, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (result < 0 || frame != 3 || painted != 2) return 128;
    if (device) {
        IDirect3DDevice9_Release(device);
        IDirect3D9_Release(d3d);
    } else {
        if (private_wgl) board_finish();
        if (!wglMakeCurrent(NULL, NULL) || !wglDeleteContext(context)) return 129;
        ReleaseDC(window, dc);
    }
    DestroyWindow(window);
    const char *text = use_d3d ? "Wine D3D9 three frames OK\r\n" : "Wine WGL three frames OK\r\n";
    if (private_wgl == US_MODEL) text = "Wine WGL model GLSL three frames OK\r\n";
    if (private_wgl == US_DEVICE) text = "Wine WGL SVGA3D GLSL three frames OK\r\n";
    DWORD length = (DWORD)strlen(text), count = 0;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, length, &count, NULL) ||
        count != length) return 130;
    if (private_wgl) return private_wgl == US_MODEL ? 92 : 93;
    return use_d3d ? 91 : 90;
}
