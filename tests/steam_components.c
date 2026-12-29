/* SPDX-License-Identifier: GPL-2.0-only */
/* Accept only the temporary fixture supplied by steam_components.py. */
#define _GNU_SOURCE
#include "../examples/steam_components.h"

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    int dir = open("ui", O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (dir < 0) return 2;
    int count = steam_ui_check(dir, stdin, argv[1]);
    close(dir);
    printf("%d\n", count);
    return count ? 0 : 1;
}
