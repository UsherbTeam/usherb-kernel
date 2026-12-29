/* SPDX-License-Identifier: GPL-2.0-only */
/* Included ONLY in the diagnostic X11 client. In desktop Steam UI CSS
 * (SteamTracking 34571aa4 chunk~2dcc5aaf7.css, lines 9671 and 124342),
 * two fields in one of the two supported Steam palettes
 * precede a horizontal blue gradient. The disabled button is translucent.
 * Inspect anonymous row runs on the left. No OCR, screenshots or QR area. */
enum login_row { ROW_OTHER, ROW_FIELD, ROW_LIGHT, ROW_BUTTON, ROW_BLUE, ROW_FLAT };

static enum login_row login_strip(const uint32_t *pixels, int width)
{
    int fields = 0, lights = 0, blues = 0, flat = 0, left = 0, right = 0;
    int nl = 0, nr = 0, edge = width / 4;
    for (int i = 0; i < width; ++i) {
        uint32_t p = pixels[i];
        int r = p >> 16 & 255, g = p >> 8 & 255, b = p & 255;
        if ((abs(r-14) <= 4 && abs(g-20) <= 4 && abs(b-27) <= 4) ||
            (abs(r-19) <= 4 && abs(g-27) <= 4 && abs(b-37) <= 4)) ++fields;
        if ((abs(r-50) <= 4 && abs(g-53) <= 4 && abs(b-60) <= 4) ||
            (abs(r-57) <= 4 && abs(g-60) <= 4 && abs(b-68) <= 4)) ++lights;
        if (!((p ^ pixels[width/8]) & 0x00ffffff)) ++flat;
        if (b >= 125 && b-r > 78 && b-g > 10 && g-r > 15) {
            ++blues;
            if (i < edge) { left += g; ++nl; }
            if (i >= width - edge) { right += g; ++nr; }
        }
    }
    if (fields * 5 >= width * 4) return ROW_FIELD;
    if (lights * 5 >= width * 4) return ROW_LIGHT;
    if (blues * 3 >= width * 2 && nl * 2 > edge && nr * 2 > edge &&
        left / nl > right / nr + 6) return ROW_BUTTON;
    /* Diagnostics only. A plain blue bar or a flat row never qualifies. */
    if (blues * 2 > width) return ROW_BLUE;
    if (flat * 5 >= width * 4) return ROW_FLAT;
    return ROW_OTHER;
}

struct login_pair {
    int y[2], palette;
};

static int login_geometry(const unsigned char *rows, int height, int width,
                          struct login_pair *pair)
{
    int first = -1, second = -1, length = 0, palette = ROW_OTHER;
    struct login_pair match = {0};
    for (int y = 0; y < height;) {
        int start = y, kind = rows[y++];
        while (y < height && rows[y] == kind) ++y;
        int n = (y-start)*630/width, mid = (start+y)*315/width;
        if ((kind == ROW_FIELD || kind == ROW_LIGHT) && n >= 23 && n <= 63) {
            if (first >= 0 && kind == palette && mid-first >= 46 && mid-first <= 98 &&
                abs(length-n) <= 14) {
                second = mid;
                match.y[1] = (start+y)/2;
            } else {
                first = mid;
                match.y[0] = (start+y)/2;
                match.palette = kind;
                second = -1;
                palette = kind;
                length = n;
            }
        }
        if (kind == ROW_BUTTON && second >= 0 && n >= 19 && n <= 74 &&
            mid-second >= 51 && mid-second <= 132) {
            if (pair) *pair = match;
            return 1;
        }
    }
    return 0;
}

/* Only large categorical runs, capped and sampled on a known test window.
 * Never log individual pixels, labels or the right side of the window. */
static void login_bands(const unsigned char *rows, int height)
{
    char report[192] = "X11 Steam bands";
    size_t used = sizeof("X11 Steam bands") - 1;
    unsigned count = 0;
    for (int i = 0; i < height && count < 14;) {
        int start = i, kind = rows[i++];
        while (i < height && rows[i] == kind) ++i;
        if (kind == ROW_OTHER || i - start < 7) continue;
        int n = snprintf(report + used, sizeof report - used, " %d@%d-%d", kind, start, i);
        if (n < 0 || (size_t)n >= sizeof report - used) break;
        used += (size_t)n;
        ++count;
    }
    fprintf(stderr, "%s\n", report);
}

/* The two :hover colours are brighter than the corresponding inputs.
 * Count only the central row of each already recognised empty field. */
static int login_highlight(const struct desktop_surface *s, int x, int y, int w,
                           const struct login_pair *pair)
{
    int mask = 0, span = w * 28 / 100;
    for (int i = 0; i < 2; ++i) {
        const uint32_t *p = s->pixels + (y + pair->y[i]) * DESKTOP_W + x + w * 15 / 100;
        int bright = 0, green = pair->palette == ROW_LIGHT ? 60 : 27;
        for (int j = 0; j < span; ++j)
            if (abs((int)((p[j] >> 8) & 255) - green) <= 3) ++bright;
        if (bright * 5 >= span * 4) mask |= 1 << i;
    }
    return mask;
}

static int login_layout(const struct desktop_surface *s, int x, int y, int w, int h,
                        int report, struct login_pair *pair)
{
    if (w < 450 || h < 270 || w > DESKTOP_W || h > DESKTOP_H ||
        x < 0 || y < 0 || x > DESKTOP_W - w || y > DESKTOP_H - h) return 0;
    unsigned char rows[DESKTOP_H];
    int start = x + w * 15 / 100, span = w * 28 / 100;
    for (int i = 0; i < h; ++i)
        rows[i] = login_strip(&s->pixels[(y+i)*DESKTOP_W + start], span);
    if (report) login_bands(rows, h);
    return login_geometry(rows, h, w, pair);
}
