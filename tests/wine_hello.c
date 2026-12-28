/* SPDX-License-Identifier: GPL-2.0-only */
/* Original AMD64 Windows console test. No CRT, filesystem or networking. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void hello_main(void)
{
    static const char message[] = "Hello from Usherb PE64\r\n";
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written = 0;
    if (out == NULL || out == INVALID_HANDLE_VALUE ||
        !WriteFile(out, message, sizeof message - 1, &written, NULL) ||
        written != sizeof message - 1)
        ExitProcess(72);
    ExitProcess(73);
}
