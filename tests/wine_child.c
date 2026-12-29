/* SPDX-License-Identifier: GPL-2.0-only */
/* Own offline program launched through Valve's original steam_helper.
 * A running helper or its exit code alone is not evidence this ran. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>

int wmain(int argc, wchar_t **argv)
{
    if (argc != 4 || wcscmp(argv[1], L"board one") || wcscmp(argv[2], L"") ||
        wcscmp(argv[3], L"\x041c\x0430\x044f\x043a")) return 117;
    HANDLE out = CreateFileW(L"C:\\child-result.dat", GENERIC_WRITE, 0, NULL,
                             CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (out == INVALID_HANDLE_VALUE) return 118;
    const char marker[] = "Proton PE64 child and Unicode arguments OK\n";
    DWORD bytes = 0;
    BOOL ok = WriteFile(out, marker, sizeof marker - 1, &bytes, NULL);
    if (!CloseHandle(out) || !ok || bytes != sizeof marker - 1) return 119;
    return 80;
}
