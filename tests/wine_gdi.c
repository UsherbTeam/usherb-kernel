/* SPDX-License-Identifier: GPL-2.0-only */
/* Beacon Lights. This MinGW game owns its Win32 bitmap and input.
 * The automated test observes GDI output and clicks each illuminated
 * tile. Only interactive --play-svga reads boards from the supervisor. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>
#include "beacon_win32.h"

enum { WIDTH = BEACON_WIDTH, HEIGHT = BEACON_HEIGHT };
static HDC canvas;
static DWORD *bits;
static int turn, painted = -1, interactive, cancelled;
static const COLORREF background = RGB(13, 27, 50);
static const COLORREF light = RGB(73, 220, 202);
static const COLORREF caught = RGB(255, 185, 56);
static const COLORREF waiting = RGB(36, 55, 86);

static void mark(const char *text, DWORD length)
{
    DWORD n = 0;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, length, &n, NULL) || n != length)
        ExitProcess(90);
}
#define MARK(s) mark((s), (DWORD)(sizeof(s) - 1))

static void box(int x, int y, int w, int h, COLORREF color)
{
    HBRUSH brush = CreateSolidBrush(color);
    HGDIOBJ old;
    if (!brush || !(old = SelectObject(canvas, brush)) ||
        !PatBlt(canvas, x, y, w, h, PATCOPY) ||
        !SelectObject(canvas, old) || !DeleteObject(brush)) ExitProcess(91);
}

static void draw(void)
{
    if (device_frames) beacon_receive((unsigned)turn, bits);
    else {
        box(0, 0, WIDTH, HEIGHT, background);
        box(45, 95, 230, 2, waiting);
    }
    for (int i = 0; i < 3; ++i) {
        int x = 64 + 96 * i;
        COLORREF color = i == turn ? light : i < turn ? caught : waiting;
        if (!device_frames) {
            box(x - 31, 65, 62, 62, color);
            box(x - 28, 68, 56, 56, background);
            for (int k = 0; k < 5; ++k)
                box(x - 4 - 4*k, 76 + 4*k, 8 + 8*k, 40 - 8*k, color);
        }
        box(x - 22, 151, 44, 4, i < turn ? caught : waiting);
        if (GetPixel(canvas, x, 96) != color) ExitProcess(92);
    }
    int x = 64 + 96 * turn;
    if (!BitBlt(canvas, 14, 14, 4, 4, canvas, x - 2, 94, SRCCOPY)) ExitProcess(93);
    GdiFlush();
    if (GetPixel(canvas, 15, 15) != light ||
        (bits[15 * WIDTH + 15] & 0x00ffffff) != 0x49dcca) ExitProcess(94);
}

static void repaint(HWND window)
{
    /* A mapped window may have no update region until the X11 expose
     * arrives. Request a real WM_PAINT for the whole board now. */
    if (!RedrawWindow(window, NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOCHILDREN))
        ExitProcess(95);
}

static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l)
{
    switch (message) {
    case WM_MOUSEACTIVATE:
        return interactive ? MA_ACTIVATE : MA_NOACTIVATE;
    case WM_KEYDOWN:
        if (!interactive || w != VK_ESCAPE) return DefWindowProcW(window, message, w, l);
        /* fall through */
    case WM_CLOSE:
        cancelled = 1;
        DestroyWindow(window);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(window, &ps);
        if (!dc) ExitProcess(95);
        BOOL copied = interactive
            ? StretchBlt(dc, 0, 0, WIDTH * 2, HEIGHT * 2, canvas, 0, 0, WIDTH, HEIGHT, SRCCOPY)
            : BitBlt(dc, 0, 0, WIDTH, HEIGHT, canvas, 0, 0, SRCCOPY);
        if (!copied || !EndPaint(window, &ps)) ExitProcess(95);
        GdiFlush();
        if (painted != turn) {
            /* Valve Wine 11 may defer EndPaint output until a message
             * wait. Poll once without consuming input, especially before
             * waiting for the optional SVGA supervisor to verify X11. */
            if (MsgWaitForMultipleObjectsEx(0, NULL, 0, QS_ALLINPUT,
                                            MWMO_INPUTAVAILABLE) == WAIT_FAILED)
                ExitProcess(95);
            if (device_frames) beacon_event((unsigned)turn * 2 + 1);
        }
        painted = turn;
        return 0;
    }
    case WM_LBUTTONUP: {
        int scale = interactive ? 2 : 1;
        int dx = (int)(short)LOWORD(l) / scale - 64 - turn * 96;
        int dy = (int)(short)HIWORD(l) / scale - 96;
        if (painted != turn || dx < -30 || dx > 30 || dy < -30 || dy > 30) return 0;
        if (++turn == 3) DestroyWindow(window);
        else {
            draw();
            repaint(window);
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

static void stage(const char *label)
{
    DWORD n;
    if (!interactive)
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), label, (DWORD)lstrlenA(label), &n, NULL);
}

/* Keep diagnostics numeric. No desktop text, environment or paths. */
static int win32_failure(int status)
{
    DWORD error = GetLastError(), n;
    char line[] = "Wine window last error 0x00000000\r\n";
    for (unsigned i = 0; i < 8; ++i)
        line[sizeof line - 4 - i] = "0123456789abcdef"[(error >> (4 * i)) & 15];
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, sizeof line - 1, &n, NULL);
    return status;
}

static int play(void)
{
    WNDCLASSW cls = {0};
    cls.hInstance = GetModuleHandleW(NULL);
    cls.lpfnWndProc = procedure;
    cls.lpszClassName = L"UsherbBeaconLights";
    if (!RegisterClassW(&cls)) return win32_failure(96);
    stage("Wine class ready\r\n");
    int scale = interactive ? 2 : 1;
    int width = WIDTH * scale, height = HEIGHT * scale;
    DWORD style = WS_EX_TOOLWINDOW | (interactive ? 0 : WS_EX_NOACTIVATE);
    HWND window = CreateWindowExW(style, cls.lpszClassName, L"Usherb Beacon Lights",
                                  WS_POPUP, (800 - width) / 2, (600 - height) / 2, width, height,
                                  NULL, NULL, cls.hInstance, NULL);
    if (!window) return win32_failure(97);
    stage("Wine window ready\r\n");
    ShowWindow(window, interactive ? SW_SHOW : SW_SHOWNOACTIVATE);
    if (interactive) SetFocus(window);
    repaint(window);
    stage(painted == 0 ? "Wine painted first board\r\n" : "Wine waiting for first paint\r\n");
    MSG msg;
    int result;
    while ((result = GetMessageW(&msg, NULL, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (device_frames) {
        beacon_event(BEACON_END);
        MARK("Wine GDI DIB PatBlt BitBlt GetPixel OK\r\n");
    }
    if (result == 0 && interactive && cancelled) {
        MARK("Beacon Lights Win32 closed\r\n");
        return 105;
    }
    if (result < 0 || turn != 3 || painted != 2) return 98;
    MARK("Beacon Lights Win32 three clicks OK\r\n");
    return 89;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc != 2) return 99;
    device_frames = !wcscmp(argv[1], L"--play-svga");
    interactive = device_frames || !wcscmp(argv[1], L"--play");
    int window = interactive || !wcscmp(argv[1], L"--window");
    if (!window && wcscmp(argv[1], L"--memory")) return 99;
    /* This diagnostic prefix has no Explorer. Ask Wine to load its own
     * display driver explicitly before the first DC selects a driver. */
    if (window && !LoadLibraryW(L"winex11.drv")) return 100;
    canvas = CreateCompatibleDC(NULL);
    if (!canvas) return 101;
    BITMAPINFO bmi = {0};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = WIDTH;
    bmi.bmiHeader.biHeight = -HEIGHT;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void *data;
    HBITMAP image = CreateDIBSection(canvas, &bmi, DIB_RGB_COLORS, &data, NULL, 0);
    if (!image || !data) return 102;
    bits = data;
    HGDIOBJ old = SelectObject(canvas, image);
    if (!old) return 103;
    draw();
    if (!device_frames) MARK("Wine GDI DIB PatBlt BitBlt GetPixel OK\r\n");
    int status = window ? play() : 88;
    if (!SelectObject(canvas, old) || !DeleteObject(image) || !DeleteDC(canvas)) return 104;
    return status;
}
