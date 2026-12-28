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

static int input_client(void)
{
    Display *peer = XOpenDisplay(NULL);
    if (!peer || getuid() != DESKTOP_UID) return 101;
    Window root = DefaultRootWindow(peer);
    Window target = XCreateSimpleWindow(peer, root, 260, 175, 380, 315, 0, 0, 0x22688f);
    Window other = XCreateSimpleWindow(peer, root, 0, 0, 32, 32, 0, 0, 0x221133);
    XSelectInput(peer, target, ButtonPressMask | ButtonReleaseMask | KeyPressMask | KeyReleaseMask);
    Atom close = XInternAtom(peer, "WM_DELETE_WINDOW", False);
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
            return stage == 4 ? 0 : 102;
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
                stage = 4;
            } else if (stage < 4) return 107;
        }
    }
}
