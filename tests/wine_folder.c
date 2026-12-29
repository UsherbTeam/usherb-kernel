/* SPDX-License-Identifier: GPL-2.0-only */
/* Standalone fixture for a nested Steam library folder. The regular
 * Beacon program is linked unchanged. To display the board this PE must
 * first find and consume a sibling file using the Windows file API. */
#define wmain beacon_main
#include "wine_gdi.c"
#undef wmain
#include <string.h>

int wmain(int argc, wchar_t **argv)
{
    (void)argv;
    wchar_t path[1024];
    DWORD n = GetModuleFileNameW(NULL, path, 1024);
    if (argc != 1 || !n || n >= 1024) return 106;
    wchar_t *slash = wcsrchr(path, L'\\');
    if (!slash || (size_t)(slash - path) + 12 >= 1024) return 107;
    wcscpy(slash + 1, L"board.bin");
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 108;
    char data[8];
    DWORD len = 0;
    int ok = ReadFile(file, data, sizeof data, &len, NULL) && len == 7;
    if (!CloseHandle(file) || !ok) return 109;
    int second = !memcmp(data, "LOAD v1", 7);
    if (!second && memcmp(data, "L R L 3", 7)) return 110;
    const WCHAR *save = L"S:\\Player\\Saved Games\\board.sav";
    if (second) {
        file = CreateFileW(save, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file == INVALID_HANDLE_VALUE) return 111;
        ok = ReadFile(file, data, sizeof data, &len, NULL) && len == 6 &&
             !memcmp(data, "WIN3/3", 6);
        if (!CloseHandle(file) || !ok) return 112;
    }
    wchar_t *sample[] = { L"board.exe", L"--play", NULL };
    int result = beacon_main(2, sample);
    if (result != 89) return result;
    if (second) return 0;
    file = CreateFileW(save, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 113;
    ok = WriteFile(file, "WIN3/3", 6, &len, NULL) && len == 6;
    if (!CloseHandle(file) || !ok) return 114;
    return 0;
}
