/* SPDX-License-Identifier: GPL-2.0-only */
/* Included only by the diagnostic desktop. A test which ran Steam never
 * requests another screenshot. Check the game in the last presented scene
 * and emit fixed labels, with no keyboard data, client text or pixels. */
static void show_runtime_game(void)
{
    if (!u2 || guest[NATIVE_STEAM].state == YDE_CONNECTED) return;
    if (menu == MENU_LINUX && !u2_windows && sel >= 0 && sel < u2_count) {
        const struct u2_result *r = &u2_results[sel];
        if (r->scope == MENU_LINUX && r->index >= 0 && r->index < linux_count &&
            linux_ids[r->index] == NATIVE_SHIFT_RT)
            fputs("YDE installed Runtime game selected\n", stderr);
        return;
    }
    int id = LOCAL_APPS + NATIVE_SHIFT_RT;
    if (menu || top_win() != id || u2_action() >= 0 ||
        guest[NATIVE_SHIFT_RT].state != YDE_CONNECTED || linux_status(NATIVE_SHIFT_RT) ||
        APP_WIDTH != 800 || APP_HEIGHT != 600) return;
    int x = win[id].x + 1, y = win[id].y + TITLE + 1;
    if (x < 0 || y < 0 || x + APP_WIDTH > W || y + APP_HEIGHT > H) return;
    const uint32_t *p = previous + y * W + x;
    if ((p[22 * W + 27] & 0xffffff) != 0x2d2d2d ||
        (p[22 * W + 35] & 0xffffff) != 0xffffff) return;
    int panel = (p[146 * W + 150] & 0xffffff) == 0x49ffda;
    int left = (p[450 * W + 146] & 0xffffff) == 0xff4c83;
    int center = (p[450 * W + 363] & 0xffffff) == 0xff4c83;
    static pid_t last;
    static int stage;
    if (last != native[NATIVE_SHIFT_RT].pid) {
        last = native[NATIVE_SHIFT_RT].pid;
        stage = 0;
    }
    if (stage == 0 && panel && center) {
        fputs("YDE Runtime game start panel\n", stderr);
        stage = 1;
    } else if (stage == 1 && !panel && left) {
        fputs("YDE Runtime game steering\n", stderr);
        stage = 2;
    } else if (stage == 2 && panel && left) {
        /* Distinguish white pause text from the red collision screen. */
        int white = 0;
        for (int j = 168; j < 198; ++j) for (int i = 175; i < 625; ++i) {
            uint32_t color = p[j * W + i] & 0xffffff;
            if (color == 0xff7575) return;
            white += color == 0xf3eeff;
        }
        if (white > 100) {
            fputs("YDE Runtime game paused\n", stderr);
            stage = 3;
        }
    }
}
