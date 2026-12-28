/* SPDX-License-Identifier: GPL-2.0-only */
/* Categorical diagnostics for a disposable Steam test desktop. Never
 * print the PID, the property bytes, titles or window/screen contents. */
static unsigned owner_kind(Display *d, Window w)
{
    Atom type;
    int format;
    unsigned long n, after, id = 0;
    unsigned char *data = NULL;
    Atom prop = XInternAtom(d, "_NET_WM_PID", False);
    if (XGetWindowProperty(d, w, prop, 0, 1, False, XA_CARDINAL, &type,
                           &format, &n, &after, &data) == Success && type == XA_CARDINAL &&
        format == 32 && n == 1 && !after && data) id = *(unsigned long *)data;
    if (data) XFree(data);
    if (!id || id > 65535) return 0;
    char path[40], name[24];
    snprintf(path, sizeof path, "/proc/%lu/comm", id);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned kind = 0;
    if (fgets(name, sizeof name, f)) {
        name[strcspn(name, "\r\n")] = 0;
        kind = !strcmp(name, "steam") ? 1 : !strcmp(name, "steamwebhelper") ? 2 : 3;
    }
    fclose(f);
    return kind;
}

static unsigned classify_window(Display *d, Window w, const XWindowAttributes *a)
{
    /* Low byte: bit 0 fixed, 1 transient, 2 modal, 3 override, 4 focus.
     * High byte: 0 unspecified, 1 normal, 2 dialog, 3 utility, 4 splash,
     * 5 menu, 6 other. Use the first understood EWMH type in list order. */
    Atom keys[5];
    char *types[] = {"_NET_WM_WINDOW_TYPE_NORMAL", "_NET_WM_WINDOW_TYPE_DIALOG",
                     "_NET_WM_WINDOW_TYPE_UTILITY", "_NET_WM_WINDOW_TYPE_SPLASH",
                     "_NET_WM_WINDOW_TYPE_MENU"};
    XInternAtoms(d, types, 5, False, keys);
    Atom type;
    int format;
    unsigned long n, after;
    unsigned char *data = NULL;
    unsigned kind = 0, flags = a->override_redirect ? 8 : 0;
    Atom property = XInternAtom(d, "_NET_WM_WINDOW_TYPE", False);
    if (XGetWindowProperty(d, w, property, 0, 32, False, XA_ATOM, &type,
                           &format, &n, &after, &data) == Success &&
        format == 32 && type == XA_ATOM && n && data) {
        for (unsigned long j = 0; j < n && !kind; ++j)
            for (unsigned i = 0; i < 5; ++i)
                if (((Atom *)data)[j] == keys[i]) { kind = i + 1; break; }
        if (!kind) kind = 6;
    }
    if (data) XFree(data);
    XSizeHints hints;
    long mask;
    if (XGetWMNormalHints(d, w, &hints, &mask) &&
        (hints.flags & (PMinSize | PMaxSize)) == (PMinSize | PMaxSize) &&
        hints.min_width == hints.max_width && hints.min_height == hints.max_height)
        flags |= 1;
    Window parent, focus;
    if (XGetTransientForHint(d, w, &parent) && parent) flags |= 2;
    if (contains_atom(d, w, XInternAtom(d, "_NET_WM_STATE", False),
                      XInternAtom(d, "_NET_WM_STATE_MODAL", False))) flags |= 4;
    int revert;
    XGetInputFocus(d, &focus, &revert);
    if (root_child(d, focus) == w) flags |= 16;
    return (kind << 8) | flags;
}

static void window_info(Display *d, Window w, const XWindowAttributes *a)
{
    static Window windows[24];
    static unsigned count;
    if (count == 24 || a->width < 175 || a->height < 80) return;
    for (unsigned i = 0; i < count; ++i)
        if (windows[i] == w) return;
    unsigned kind = classify_window(d, w, a);
    windows[count++] = w;
    fprintf(stderr, "X11 Steam metadata %dx%d type %u flags %u owner %u\n",
            a->width, a->height, kind >> 8, kind & 255, owner_kind(d, w));
}
