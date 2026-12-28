/* SPDX-License-Identifier: GPL-2.0-only */
/* Beacon Run. Original, freestanding Windows x64 console game for Usherb.
 * ReadFile/WriteFile operate on inherited handles, including pipes. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static void show(const char *text, DWORD length)
{
    DWORD n;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, length, &n, NULL) || n != length)
        ExitProcess(72);
}
#define SHOW(s) show((s), (DWORD)(sizeof(s) - 1))

static int move(void)
{
    char c;
    DWORD n;
    for (;;) {
        if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), &c, 1, &n, NULL) || n != 1)
            ExitProcess(77);
        switch (c) {
        case 'L': case 'l': return -1;
        case 'S': case 's': return 0;
        case 'R': case 'r': return 1;
        case 'Q': case 'q': SHOW("Docked.\r\n"); ExitProcess(77);
        case '\n': case '\r': case ' ': break;
        default: SHOW("Choose L, S, R or Q.\r\nMove > ");
        }
    }
}

void beacon_main(void)
{
    static const char course[][4] = {"*.#", ".#.", "#*.", ".#.", "#.*"};
    int lane = 1, score = 0;
    SHOW("BEACON RUN   /   Usherb PE64\r\n"
         "Catch all three * beacons. Avoid # rocks. The ^ marks your ship.\r\n"
         "L left    S stay    R right    Q dock    (press Enter)\r\n");
    for (int turn = 0; turn < 5; ++turn) {
        char status[] = "\r\nGate 1/5    Beacons 0/3\r\n";
        char gate[] = "  [.] [.] [.]\r\n";
        char ship[] = "             \r\n";
        status[7] = (char)('1' + turn);
        status[22] = (char)('0' + score);
        for (int i = 0; i < 3; ++i) gate[3 + 4 * i] = course[turn][i];
        ship[3 + 4 * lane] = '^';
        SHOW(status);
        SHOW(gate);
        SHOW(ship);
        int next;
        do {
            SHOW("Move > ");
            next = lane + move();
            if (next < 0 || next > 2) SHOW("Stay in the three lanes.\r\n");
        } while (next < 0 || next > 2);
        lane = next;
        if (course[turn][lane] == '#') {
            SHOW("Ship hit a rock. Flight over.\r\n");
            ExitProcess(75);
        }
        if (course[turn][lane] == '*') {
            ++score;
            SHOW("Beacon collected!\r\n");
        } else SHOW("Clear.\r\n");
    }
    if (score == 3) {
        SHOW("BEACON RUN WIN 3/3\r\n");
        ExitProcess(74);
    }
    SHOW("Reached the dock, but missed a beacon. Try again!\r\n");
    ExitProcess(76);
}
