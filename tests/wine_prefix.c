/* SPDX-License-Identifier: GPL-2.0-only */
/* Read-only checks inside Wine. The two HKLM paths come from separate
 * INF installation passes. Wineboot itself must set the volatile HKCU
 * value even though the real desktop and Steam session are inaccessible. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>

static int matches(HKEY root, const WCHAR *key, const WCHAR *name, const WCHAR *expected)
{
    HKEY handle;
    WCHAR data[MAX_PATH];
    DWORD size = sizeof data, type;
    if (RegOpenKeyExW(root, key, 0, KEY_QUERY_VALUE, &handle)) return 0;
    LONG result = RegQueryValueExW(handle, name, NULL, &type, (BYTE *)data, &size);
    RegCloseKey(handle);
    return !result && type == REG_SZ && size == (wcslen(expected) + 1) * sizeof(WCHAR) &&
           !data[wcslen(expected)] && !lstrcmpiW(data, expected);
}

int wmain(int argc, wchar_t **argv)
{
    if (argc != 2 || wcscmp(argv[1], L"--check")) return 70;
    WCHAR windows[MAX_PATH], system[MAX_PATH];
    UINT win_len = GetWindowsDirectoryW(windows, MAX_PATH);
    UINT sys_len = GetSystemDirectoryW(system, MAX_PATH);
    if (!win_len || win_len >= MAX_PATH || !sys_len || sys_len >= MAX_PATH) return 71;
    if (!matches(HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Control\\Session Manager\\Environment",
                 L"winsysdir", system)) return 72;
    if (!matches(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows NT\\CurrentVersion",
                 L"SystemRoot", windows)) return 73;
    if (!matches(HKEY_CURRENT_USER, L"Volatile Environment", L"CLIENTNAME", L"Console")) return 74;
    DWORD attributes = GetFileAttributesW(system);
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        !GetModuleHandleW(L"kernel32.dll")) return 75;
    static const char message[] = "Wineboot Win32 paths and volatile environment OK\r\n";
    DWORD count = 0;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, sizeof message - 1, &count, NULL) ||
        count != sizeof message - 1) return 76;
    return 79;
}
