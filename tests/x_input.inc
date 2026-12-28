/* SPDX-License-Identifier: GPL-2.0-only */
/* Included only in the disposable SteamRT test image. Exercise XTest
 * with a separate UID 1000 X client, never with the account form. */
static int test_requested;

static int dropped_events(Display *d)
{
    struct input_event packet[] = {
        { .type = EV_KEY, .code = KEY_LEFTSHIFT, .value = 1 },
        { .type = EV_KEY, .code = BTN_MIDDLE, .value = 1 },
        { .type = EV_SYN, .code = SYN_DROPPED },
        { .type = EV_KEY, .code = KEY_RIGHTCTRL, .value = 1 },
        { .type = EV_SYN, .code = SYN_REPORT }
    };
    int ends[2];
    if (pipe(ends)) return 0;
    int ok = write(ends[1], packet, sizeof packet) == (ssize_t)sizeof packet &&
             input(d, ends[0]) == 0;
    close(ends[1]);
    close(ends[0]);
    Window root, child;
    int x, y, wx, wy;
    unsigned mask;
    return ok && XQueryPointer(d, DefaultRootWindow(d), &root, &child,
                               &x, &y, &wx, &wy, &mask) &&
           !(mask & (Button2Mask | ShiftMask | ControlMask));
}

#ifdef NATIVE_DIAGNOSTICS
/* Test row classification and rejection of ordinary single-button
 * dialogs independently of the Steam launch. No X window or image. */
static int layout_tests(void)
{
    uint32_t row[180];
    unsigned char runs[360] = {0};
    for (int i = 0; i < 180; ++i) row[i] = 0x0e141b;
    if (login_strip(row, 180) != ROW_FIELD) return 0;
    for (int i = 0; i < 180; ++i) row[i] = 0x212328;
    if (login_strip(row, 180) != ROW_OTHER) return 0;
    for (int i = 0; i < 180; ++i)
        row[i] = 0x140094 + ((113 - i / 5) << 8);
    if (login_strip(row, 180) != ROW_BUTTON) return 0;
    memset(runs + 230, ROW_BUTTON, 45);
    if (login_geometry(runs, 360, 630)) return 0;
    memset(runs + 80, ROW_FIELD, 40);
    if (login_geometry(runs, 360, 630)) return 0;
    memset(runs + 147, ROW_FIELD, 40);
    if (!login_geometry(runs, 360, 630)) return 0;
    memset(runs + 230, ROW_OTHER, 45);
    return !login_geometry(runs, 360, 630);
}
#endif

static int input_client(void)
{
#ifdef NATIVE_DIAGNOSTICS
    if (!layout_tests()) return 115;
#endif
    Display *peer = XOpenDisplay(NULL);
    if (!peer || getuid() != DESKTOP_UID) return 101;
    Window root = DefaultRootWindow(peer);
    Window target = XCreateSimpleWindow(peer, root, 260, 175, 380, 315, 0, 0, 0x22688f);
    Window other = XCreateSimpleWindow(peer, root, 0, 0, 32, 32, 0, 0, 0x221133);
    XSelectInput(peer, target, ButtonPressMask | ButtonReleaseMask | KeyPressMask | KeyReleaseMask);
    Atom close = XInternAtom(peer, "WM_DELETE_WINDOW", False);
    Atom protocols = XInternAtom(peer, "WM_PROTOCOLS", False);
    Atom take = XInternAtom(peer, "WM_TAKE_FOCUS", False);
    Window dialog = None, field = None;
    XSetWMProtocols(peer, target, &close, 1);
    XMapWindow(peer, target);
    XMapWindow(peer, other);
    XSetInputFocus(peer, other, RevertToPointerRoot, CurrentTime);
    XSync(peer, False);
    puts("X11 input target ready");
    int stage = 0;
    for (;;) {
        XEvent event;
        XNextEvent(peer, &event);
        if (event.type == ClientMessage && event.xclient.data.l[0] == (long)close) {
            XCloseDisplay(peer);
            return stage == 7 ? 0 : 102;
        }
        if (event.type == ClientMessage && event.xclient.data.l[0] == (long)take) {
            if (stage != 4 || event.xclient.message_type != protocols ||
                event.xclient.format != 32 || event.xclient.window != dialog ||
                !event.xclient.data.l[1]) return 108;
            Window focus;
            int revert;
            XGetInputFocus(peer, &focus, &revert);
            if (focus != other) return 109; /* WM_HINTS.input is false */
            XSetInputFocus(peer, field, RevertToParent, (Time)event.xclient.data.l[1]);
            XGetInputFocus(peer, &focus, &revert);
            if (focus != field) return 110;
            stage = 5;
            puts("X11 WM_TAKE_FOCUS timestamp and child focus OK");
        }
        if (event.type == ButtonPress || event.type == ButtonRelease) {
            if (event.xbutton.button != 1 || event.xbutton.x_root != 440 ||
                event.xbutton.y_root != 320 || event.xbutton.x != 180 ||
                event.xbutton.y != 145 || event.xbutton.window != target) return 103;
            if (event.type == ButtonPress && !stage) stage = 1;
            else if (event.type == ButtonRelease && stage == 1) {
                Window focus;
                int revert;
                XGetInputFocus(peer, &focus, &revert);
                if (focus != target) return 104;
                puts("X11 click and focus OK");
                stage = 2;
            } else return 105;
        }
        if (stage < 4 && (event.type == KeyPress || event.type == KeyRelease)) {
            if (event.xkey.keycode != KEY_Q + 8 || event.xkey.window != target ||
                (event.xkey.state & (ControlMask | Button1Mask | ShiftMask))) return 106;
            if (event.type == KeyPress && stage == 2) stage = 3;
            else if (event.type == KeyRelease && stage == 3) {
                XSetWindowBackground(peer, target, 0x269151);
                XClearWindow(peer, target);
                XFlush(peer);
                puts("X11 key press and release OK");
                /* Start outside the work area. Once clamped, this dialog
                   overlaps the lower right of the parent. */
                dialog = XCreateSimpleWindow(peer, root, 713, 552, 240, 160, 2, 0, 0x7351b8);
                field = XCreateSimpleWindow(peer, dialog, 5, 5, 15, 15, 0, 0, 0x080808);
                XSetTransientForHint(peer, dialog, target);
                Atom modal = XInternAtom(peer, "_NET_WM_STATE_MODAL", False);
                XChangeProperty(peer, dialog, XInternAtom(peer, "_NET_WM_STATE", False),
                                XA_ATOM, 32, PropModeReplace, (unsigned char *)&modal, 1);
                Atom list[] = {close, take};
                XSetWMProtocols(peer, dialog, list, 2);
                XWMHints hints = {.flags = InputHint, .input = False};
                XSetWMHints(peer, dialog, &hints);
                XSelectInput(peer, field, KeyPressMask | KeyReleaseMask);
                XSelectInput(peer, dialog, ButtonPressMask | ButtonReleaseMask);
                XSelectInput(peer, other, KeyPressMask | KeyReleaseMask);
                XMapWindow(peer, field);
                XMapWindow(peer, dialog);
                XSetInputFocus(peer, other, RevertToPointerRoot, CurrentTime);
                XSync(peer, False);
                stage = 4;
            } else if (stage < 4) return 107;
        } else if (stage < 7 && (event.type == KeyPress || event.type == KeyRelease)) {
            if (event.xkey.window != field || event.xkey.keycode != KEY_Q + 8 ||
                (event.xkey.state & Button1Mask)) return 111;
            if (event.type == KeyPress && stage == 5) stage = 6;
            else if (event.type == KeyRelease && stage == 6) {
                stage = 7;
                XSetWindowBackground(peer, dialog, 0xe9a040);
                XClearWindow(peer, dialog);
                XFlush(peer);
                puts("X11 modal keyboard and click suppression OK");
            } else return 112;
        }
    }
}
