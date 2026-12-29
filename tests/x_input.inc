/* SPDX-License-Identifier: GPL-2.0-only */
/* Included only in the disposable SteamRT test image. Exercise XTest
 * with a separate UID 1000 X client, never with the account form. */
#include <locale.h>
static int test_requested;

static int sample_input(Display *d, const struct input_event *packet, size_t bytes,
                        uint32_t epoch, struct x_input_state *state, unsigned mask)
{
    int ends[2];
    if (pipe2(ends, O_CLOEXEC)) return 0;
    int ok = write(ends[1], packet, bytes) == (ssize_t)bytes &&
             input(d, ends[0], &epoch, state) == 0;
    close(ends[1]);
    close(ends[0]);
    Window root, child;
    int x, y, wx, wy;
    unsigned actual;
    return ok && XQueryPointer(d, DefaultRootWindow(d), &root, &child,
                               &x, &y, &wx, &wy, &actual) &&
           x == 120 && y == 115 &&
           (actual & (Button2Mask | Button3Mask | ShiftMask | ControlMask)) == mask;
}

static int dropped_events(Display *d)
{
    struct x_input_state state = {0};
    const struct input_event held[] = {
        { .type = EV_ABS, .code = ABS_X, .value = 120 },
        { .type = EV_ABS, .code = ABS_Y, .value = 115 },
        { .type = EV_SYN, .code = SYN_REPORT },
        { .type = EV_KEY, .code = KEY_LEFTSHIFT, .value = 1 },
        { .type = EV_KEY, .code = BTN_MIDDLE, .value = 1 }
    };
    const struct input_event dropped[] = {
        { .type = EV_SYN, .code = SYN_DROPPED },
        { .type = EV_KEY, .code = KEY_RIGHTCTRL, .value = 1 },
        { .type = EV_SYN, .code = SYN_REPORT }
    };
    /* Two switches while the pipe was full. Even a complete packet and
     * an intervening reset belong to an obsolete generation. */
    const struct input_event stale[] = {
        { .type = EV_KEY, .code = BTN_RIGHT, .value = 1 },
        { .type = EV_SYN, .code = SYN_DROPPED, .value = 1 },
        { .type = EV_SYN, .code = SYN_REPORT },
        { .type = EV_KEY, .code = KEY_RIGHTCTRL, .value = 1 },
        { .type = EV_ABS, .code = ABS_X, .value = 500 },
        { .type = EV_ABS, .code = ABS_Y, .value = 50 },
        { .type = EV_SYN, .code = SYN_REPORT }
    };
    const struct input_event reset = { .type = EV_SYN, .code = SYN_DROPPED, .value = 2 };
    const struct input_event resumed[] = {
        { .type = EV_KEY, .code = BTN_RIGHT, .value = 1 },
        { .type = EV_SYN, .code = SYN_REPORT },
        { .type = EV_KEY, .code = KEY_RIGHTCTRL, .value = 2 },
        { .type = EV_KEY, .code = KEY_LEFTSHIFT, .value = 1 }
    };
    const struct input_event up = { .type = EV_KEY, .code = KEY_LEFTSHIFT, .value = 0 };
    return sample_input(d, held, sizeof held, 0, &state, Button2Mask | ShiftMask) &&
           sample_input(d, dropped, sizeof dropped, 0, &state, 0) &&
           sample_input(d, held, sizeof held, 0, &state, Button2Mask | ShiftMask) &&
           sample_input(d, stale, sizeof stale, 2, &state, 0) &&
           sample_input(d, &reset, sizeof reset, 2, &state, 0) &&
           sample_input(d, resumed, sizeof resumed, 2, &state, ShiftMask) &&
           sample_input(d, &up, sizeof up, 2, &state, 0);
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
    if (login_strip(row, 180) != ROW_FLAT) return 0;
    for (int i = 0; i < 180; ++i) row[i] = 0x32353c;
    if (login_strip(row, 180) != ROW_LIGHT) return 0;
    for (int i = 0; i < 180; ++i)
        row[i] = 0x140094 + ((113 - i / 5) << 8);
    if (login_strip(row, 180) != ROW_BUTTON) return 0;
    memset(runs + 230, ROW_BUTTON, 45);
    if (login_geometry(runs, 360, 630, NULL)) return 0;
    memset(runs + 80, ROW_FIELD, 40);
    if (login_geometry(runs, 360, 630, NULL)) return 0;
    memset(runs + 147, ROW_FIELD, 40);
    struct login_pair pair;
    if (!login_geometry(runs, 360, 630, &pair) ||
        pair.y[0] != 100 || pair.y[1] != 167 || pair.palette != ROW_FIELD) return 0;
    memset(runs + 230, ROW_OTHER, 45);
    return !login_geometry(runs, 360, 630, NULL);
}
#endif

/* Send the same root-directed activation request used by X11 clients,
 * then verify the server's actual focus and both property types. */
static int wait_property(Display *d, Window w, Atom prop, Atom expected, long value)
{
    for (unsigned attempt = 0; attempt < 160; ++attempt) {
        Atom type;
        int format;
        unsigned long n, after;
        unsigned char *data = NULL;
        int ok = XGetWindowProperty(d, w, prop, 0, 2, False, expected, &type,
                                    &format, &n, &after, &data) == Success &&
                 type == expected && format == 32 && !after && data &&
                 n == (expected == XA_WINDOW ? 1UL : 2UL) && *(long *)data == value;
        if (data) XFree(data);
        if (ok) return 1;
        usleep(25000);
    }
    return 0;
}

static int activate_test(Display *d, Window target, Window other)
{
    Window root = DefaultRootWindow(d), focus;
    Atom state = XInternAtom(d, "WM_STATE", False);
    Atom active = XInternAtom(d, "_NET_ACTIVE_WINDOW", False);
    if (!wait_property(d, target, state, state, NormalState) ||
        !wait_property(d, root, active, XA_WINDOW, other)) return 0;
    XEvent event = {0};
    event.xclient.type = ClientMessage;
    event.xclient.window = target;
    event.xclient.display = d;
    event.xclient.message_type = active;
    event.xclient.format = 32;
    event.xclient.data.l[0] = 1;
    event.xclient.data.l[1] = server_time(d);
    if (!XSendEvent(d, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &event) ||
        !wait_property(d, root, active, XA_WINDOW, target)) return 0;
    int revert;
    XGetInputFocus(d, &focus, &revert);
    if (focus != target) return 0;
    XSetInputFocus(d, other, RevertToPointerRoot, CurrentTime);
    return wait_property(d, root, active, XA_WINDOW, other);
}

/* Reproduce the second request of XGetWindowAttributes after a
   successful lookup of a top-level that the client just destroyed. */
static int stale_geometry(Display *d)
{
    Window root = DefaultRootWindow(d), r;
    int x, y;
    unsigned width, height, border, depth;
    XWindowAttributes attr;
    Window w = XCreateSimpleWindow(d, root, 0, 0, 20, 20, 0, 0, 0);
    if (!XGetWindowAttributes(d, w, &attr)) return 0;
    XDestroyWindow(d, w);
    XSync(d, False);
    old_x_error = XSetErrorHandler(stale_window);
    int ok = !XGetGeometry(d, w, &r, &x, &y, &width, &height, &border, &depth);
    XSync(d, False);
    XSetErrorHandler(old_x_error);
    return ok && XGetWindowAttributes(d, root, &attr);
}

/* A delivered keycode need not yield any text. Exercise the Xlib input
 * context in this disposable client separately from the sign-in observer. */
static int lookup_q(XIC ic, XKeyEvent *key)
{
    char bytes[8];
    KeySym sym;
    Status status;
    int n = Xutf8LookupString(ic, key, bytes, sizeof bytes, &sym, &status);
    return n == 1 && bytes[0] == 'q' && (status == XLookupChars || status == XLookupBoth);
}

/* This cursor has a nonzero hotspot and transparent corners. Defining it
 * on a stationary window must change only the desktop cursor sprite. */
static int test_pointer(Display *peer, Window target)
{
    static const char cross[] = {8, 8, 8, 127, 8, 8, 8};
    Pixmap mask = XCreateBitmapFromData(peer, target, cross, 7, 7);
    if (!mask) return 0;
    XColor color = {.red = 0x3737, .green = 0xe1e1, .blue = 0xa3a3,
                    .flags = DoRed | DoGreen | DoBlue};
    Cursor cursor = XCreatePixmapCursor(peer, mask, mask, &color, &color, 3, 3);
    XFreePixmap(peer, mask);
    if (!cursor) return 0;
    XDefineCursor(peer, target, cursor);
    XFreeCursor(peer, cursor);
    XSync(peer, False);
    return 1;
}

static int input_client(int channel, int display)
{
    char env[X_AUTH_ENV_SIZE];
    if (channel < 3 || display < 3 || channel == display ||
        fcntl(channel, F_GETFD) != -1 || errno != EBADF ||
        fcntl(display, F_GETFD) != -1 || errno != EBADF ||
        getenv(DESKTOP_INPUT_FD) || getenv(DESKTOP_SURFACE_FD) ||
        x_authority_environment(env) || strcmp(env + sizeof X_AUTH_KEY - 1, auth_path))
        return 113;
    puts("X11 private descriptors closed and authority path validated");
#ifdef NATIVE_DIAGNOSTICS
    if (!layout_tests()) return 115;
#endif
    if (!setlocale(LC_CTYPE, "en_US.UTF-8") || !XSupportsLocale() ||
        !XSetLocaleModifiers("")) return 119;
    Display *peer = XOpenDisplay(NULL);
    if (!peer || getuid() != DESKTOP_UID) return 101;
    if (!stale_geometry(peer)) return 117;
    puts("X11 stale geometry recovery OK");
    Window root = DefaultRootWindow(peer);
    Window target = XCreateSimpleWindow(peer, root, 260, 175, 380, 315, 0, 0, 0x22688f);
    Window other = XCreateSimpleWindow(peer, root, 0, 0, 32, 32, 0, 0, 0x221133);
    XIM method = XOpenIM(peer, NULL, NULL, NULL);
    if (!method) return 120;
    XIC context = XCreateIC(method, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                            XNClientWindow, target, XNFocusWindow, target, NULL);
    if (!context) return 121;
    XSelectInput(peer, target, ButtonPressMask | ButtonReleaseMask | KeyPressMask | KeyReleaseMask);
    Atom close = XInternAtom(peer, "WM_DELETE_WINDOW", False);
    Atom protocols = XInternAtom(peer, "WM_PROTOCOLS", False);
    Atom take = XInternAtom(peer, "WM_TAKE_FOCUS", False);
    Window dialog = None, field = None;
    XSetWMProtocols(peer, target, &close, 1);
    Window hidden = XCreateSimpleWindow(peer, root, 0, 0, 2, 2, 0, 0, 0);
    XSetWMProtocols(peer, hidden, &close, 1);
    XMapWindow(peer, target);
    XMapWindow(peer, other);
    XSetInputFocus(peer, other, RevertToPointerRoot, CurrentTime);
    XSync(peer, False);
    if (!activate_test(peer, target, other)) return 116;
    puts("X11 WM_STATE, activation request and focus tracking OK");
    puts("X11 input target ready");
    int stage = 0, focus_probe = 0;
    for (;;) {
        XEvent event;
        XNextEvent(peer, &event);
        if (stage == 2 && (event.type == KeyPress || event.type == KeyRelease) &&
            event.xkey.keycode == KEY_LEFTSHIFT + 8 && event.xkey.window == target) {
            if (event.type == KeyPress && !focus_probe) {
                focus_probe = 1;
                puts("X11 isolated modifier held");
            } else if (event.type == KeyRelease && focus_probe == 1) {
                focus_probe = 2;
                puts("X11 isolated modifier released on focus loss");
            } else return 114;
            continue;
        }
        if (XFilterEvent(&event, None)) continue;
        if (event.type == ClientMessage && event.xclient.data.l[0] == (long)close) {
            if (event.xclient.window != dialog || event.xclient.message_type != protocols ||
                event.xclient.format != 32 || !event.xclient.data.l[1]) return 125;
            XSync(peer, False);
            while (XCheckTypedEvent(peer, ClientMessage, &event))
                if (event.xclient.data.l[0] == (long)close) return 126;
            puts("X11 close delivered to focused modal only");
            XDestroyIC(context);
            XCloseIM(method);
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
            if (!wait_property(peer, root, XInternAtom(peer, "_NET_ACTIVE_WINDOW", False),
                               XA_WINDOW, dialog)) return 118;
            /* The transient dialog is a separate top level. Its input
               field is not a child of the original XNClientWindow. */
            XDestroyIC(context);
            context = XCreateIC(method, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                                XNClientWindow, dialog, XNFocusWindow, field, NULL);
            if (!context) return 122;
            XSetICFocus(context);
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
                XSetICFocus(context);
                if (!test_pointer(peer, target)) return 124;
                puts("X11 click and focus OK");
                stage = 2;
            } else return 105;
        }
        if (stage < 4 && (event.type == KeyPress || event.type == KeyRelease)) {
            if (event.xkey.keycode != KEY_Q + 8 || event.xkey.window != target ||
                (event.xkey.state & (ControlMask | Button1Mask | ShiftMask))) return 106;
            if (event.type == KeyPress && stage == 2) {
                if (focus_probe != 2 || !lookup_q(context, &event.xkey)) return 123;
                XUnsetICFocus(context);
                stage = 3;
            }
            else if (event.type == KeyRelease && stage == 3) {
                XUndefineCursor(peer, target);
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
#ifdef NATIVE_DIAGNOSTICS
                Atom type = XInternAtom(peer, "_NET_WM_WINDOW_TYPE_DIALOG", False);
                XChangeProperty(peer, dialog, XInternAtom(peer, "_NET_WM_WINDOW_TYPE", False),
                                XA_ATOM, 32, PropModeReplace, (unsigned char *)&type, 1);
                XSizeHints limits = {.flags = PMinSize | PMaxSize,
                    .min_width = 240, .max_width = 240, .min_height = 160, .max_height = 160};
                XSetWMNormalHints(peer, dialog, &limits);
                XWindowAttributes attr;
                if (!XGetWindowAttributes(peer, dialog, &attr) ||
                    classify_window(peer, dialog, &attr) != (2 << 8 | 7)) return 117;
#endif
                XMapWindow(peer, field);
                XMapWindow(peer, dialog);
                XSetInputFocus(peer, other, RevertToPointerRoot, CurrentTime);
                XSync(peer, False);
                stage = 4;
            } else if (stage < 4) return 107;
        } else if (stage < 7 && (event.type == KeyPress || event.type == KeyRelease)) {
            if (event.xkey.window != field || event.xkey.keycode != KEY_Q + 8 ||
                (event.xkey.state & Button1Mask)) return 111;
            if (event.type == KeyPress && stage == 5) {
                if (!lookup_q(context, &event.xkey)) return 124;
                puts("X11 UTF-8 input context and child text OK");
                XUnsetICFocus(context);
                stage = 6;
            }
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
