/* SPDX-License-Identifier: GPL-2.0-only */
/* Included ONLY in the diagnostic X11 client. In desktop Steam UI CSS
 * (SteamTracking 9cbe9f54 ui.css lines 34981-35126), two dark fields
 * precede a horizontal blue gradient. The disabled button is translucent.
 * Inspect anonymous row runs on the left. No OCR, screenshots or QR area. */
enum login_row { ROW_OTHER, ROW_FIELD, ROW_BUTTON };

static enum login_row login_strip(const uint32_t *pixels, int width)
{
    int fields = 0, blues = 0, left = 0, right = 0;
    int nl = 0, nr = 0, edge = width / 4;
    for (int i = 0; i < width; ++i) {
        uint32_t p = pixels[i];
        int r = p >> 16 & 255, g = p >> 8 & 255, b = p & 255;
        if ((abs(r-14) <= 4 && abs(g-20) <= 4 && abs(b-27) <= 4) ||
            (abs(r-19) <= 4 && abs(g-27) <= 4 && abs(b-37) <= 4)) ++fields;
        if (b >= 125 && b-r > 78 && b-g > 10 && g-r > 15) {
            ++blues;
            if (i < edge) { left += g; ++nl; }
            if (i >= width - edge) { right += g; ++nr; }
        }
    }
    if (fields * 5 >= width * 4) return ROW_FIELD;
    if (blues * 3 >= width * 2 && nl * 2 > edge && nr * 2 > edge &&
        left / nl > right / nr + 6) return ROW_BUTTON;
    return ROW_OTHER;
}

static int login_geometry(const unsigned char *rows, int height, int width)
{
    int first = -1, second = -1, length = 0;
    for (int y = 0; y < height;) {
        int start = y, kind = rows[y++];
        while (y < height && rows[y] == kind) ++y;
        int n = (y-start)*630/width, mid = (start+y)*315/width;
        if (kind == ROW_FIELD && n >= 23 && n <= 63) {
            if (first >= 0 && mid-first >= 46 && mid-first <= 98 &&
                abs(length-n) <= 14) {
                second = mid;
            } else {
                first = mid;
                second = -1;
                length = n;
            }
        }
        if (kind == ROW_BUTTON && second >= 0 && n >= 19 && n <= 74 &&
            mid-second >= 51 && mid-second <= 132) return 1;
    }
    return 0;
}

static int login_layout(const struct desktop_surface *s, int x, int y, int w, int h)
{
    if (w < 450 || h < 270 || w > DESKTOP_W || h > DESKTOP_H ||
        x < 0 || y < 0 || x > DESKTOP_W - w || y > DESKTOP_H - h) return 0;
    unsigned char rows[DESKTOP_H];
    int start = x + w * 15 / 100, span = w * 28 / 100;
    for (int i = 0; i < h; ++i)
        rows[i] = login_strip(&s->pixels[(y+i)*DESKTOP_W + start], span);
    return login_geometry(rows, h, w);
}
