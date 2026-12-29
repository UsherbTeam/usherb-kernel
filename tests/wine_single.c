/* SPDX-License-Identifier: GPL-2.0-only */
/* Diagnostic-only, single-file Win64 game. Its command line is the
 * application's own path. The board is compiled into the same PE. */
#define wmain beacon_main
#include "wine_gdi.c"
#undef wmain

int wmain(int argc, wchar_t **argv)
{
    WCHAR image[MAX_PATH], id[32];
    (void)argv;
    if (argc != 1) return 115;
    DWORD length = GetModuleFileNameW(NULL, image, MAX_PATH);
    if (!length || length >= MAX_PATH || lstrcmpiW(image, L"G:\\game.exe")) return 116;
    if (GetEnvironmentVariableW(L"SteamAppId", id, 32) != 10 ||
        lstrcmpW(id, L"4294967293")) return 117;
    /* The viewer approved one PE. Its neighbour must stay in the
     * synthetic library, and this prefix must have no global drive. */
    if (GetFileAttributesW(L"G:\\neighbour.bin") != INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(L"Z:\\") != INVALID_FILE_ATTRIBUTES) return 118;
    DWORD attributes = GetFileAttributesW(L"C:\\windows\\system32\\steam.exe");
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY))
        return 119;

    /* Only the in-process board receives its built-in display mode. */
    wchar_t *board[] = { L"game.exe", L"--play", NULL };
    int result = beacon_main(2, board);
    if (result == 89) return 0;
    return result ? result : 120;
}
