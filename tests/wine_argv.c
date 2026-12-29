/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise a normal MinGW startup, the Wine MSVCRT argument parser and
 * the inherited Win32 output handle. The launcher must preserve argv. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>

int wmain(int argc, wchar_t **argv)
{
    static const wchar_t *const expected[] = {
        L"two words", L"", L"$HOME; $(exit 9)", L"say\"hi", L"\x041c\x0430\x044f\x043a"
    };
    if (!GetModuleHandleW(L"msvcrt.dll")) return 80;
    if (argc != 1 + (int)(sizeof expected / sizeof expected[0])) return 81;
    for (int i = 1; i < argc; ++i)
        if (wcscmp(argv[i], expected[i - 1])) return 81 + i;
    static const char message[] = "Wine MSVCRT Unicode argv OK\r\n";
    DWORD count = 0;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, sizeof message - 1, &count, NULL) ||
        count != sizeof message - 1) return 87;
    return 78;
}
