/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise a real Ubuntu X server and exchange pixels over local X11. */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/Xproto.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <time.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/random.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <poll.h>
#include "desktop_surface.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#include "desktop_account.h"
#include "steam_status.h"
#include "x_authority.h"
#include "game_window.h"

/* A bridged display owns one desktop. Describe its usable client area
 * in EWMH coordinates so clients can place transient windows even without
 * an external X11 window manager. Xlib uses longs for 32-bit properties. */
static int desktop_properties(Display *d)
{
    Window root = DefaultRootWindow(d);
    unsigned long width = DisplayWidth(d, DefaultScreen(d));
    unsigned long height = DisplayHeight(d, DefaultScreen(d));
    unsigned long area[] = {0, 0, width, height}, one = 1;
    if (width != DESKTOP_W || height != DESKTOP_H) return -1;
    struct {
        const char *name;
        unsigned long *values;
        int n;
    } props[] = {
        {"_NET_NUMBER_OF_DESKTOPS", &one, 1},
        {"_NET_CURRENT_DESKTOP", area, 1},
        {"_NET_DESKTOP_VIEWPORT", area, 2},
        {"_NET_DESKTOP_GEOMETRY", area + 2, 2},
        {"_NET_WORKAREA", area, 4}
    };
    for (unsigned i = 0; i < sizeof props / sizeof *props; ++i) {
        Atom atom = XInternAtom(d, props[i].name, False);
        XChangeProperty(d, root, atom, XA_CARDINAL, 32, PropModeReplace,
                        (unsigned char *)props[i].values, props[i].n);
        unsigned long n, after;
        Atom type;
        int format;
        unsigned char *data = NULL;
        int rc = XGetWindowProperty(d, root, atom, 0, props[i].n, False, XA_CARDINAL,
                                    &type, &format, &n, &after, &data);
        int ok = rc == Success && type == XA_CARDINAL && format == 32 &&
                 n == (unsigned)props[i].n && after == 0 && data &&
                 !memcmp(data, props[i].values, n * sizeof(long));
        if (data) XFree(data);
        if (!ok) return -1;
    }
    return 0;
}

static int check(Display *d)
{
    if (desktop_properties(d)) {
        fputs("X11 desktop geometry unavailable\n", stderr);
        return 1;
    }
    Window root = DefaultRootWindow(d);
    Window w = XCreateSimpleWindow(d, root, 0, 0, 64, 64, 0, 0, 0);
    GC gc = XCreateGC(d, w, 0, NULL);
    XMapWindow(d, w);
    XSetForeground(d, gc, 0x17395b);
    XFillRectangle(d, w, gc, 5, 6, 40, 40);
    XSync(d, False);
    XImage *img = XGetImage(d, w, 0, 0, 64, 64, AllPlanes, ZPixmap);
    int ok = img && XGetPixel(img, 9, 10) == 0x17395b && XGetPixel(img, 0, 0) == 0;
    if (img) XDestroyImage(img);
    XFreeGC(d, gc);
    XDestroyWindow(d, w);
    if (ok) puts("X11 server and pixel readback OK");
    return !ok;
}


_Static_assert(sizeof(struct desktop_surface) == USHERB_WINDOW_BYTES, "YDE wire size");
_Static_assert(sizeof(struct desktop_xwindow) == USHERB_XWINDOW_BYTES, "X11 wire size");

static void stop(pid_t pid)
{
    if (pid <= 0) return;
    /* A subreaper may already have collected the display server. */
    pid_t state;
    do state = waitpid(pid, NULL, WNOHANG); while (state < 0 && errno == EINTR);
    if (state) return;
    if (kill(pid, SIGTERM) && errno == ESRCH) { waitpid(pid, NULL, WNOHANG); return; }
    for (int i = 0; i < 50; i++) {
        int rc = waitpid(pid, NULL, WNOHANG);
        if (rc == pid || (rc < 0 && errno == ECHILD)) return;
        usleep(20000);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

/* Only events routed by the desktop to this one surface reach XTEST.
 * The server has no physical input device or framebuffer descriptor. */
/* This private X server has no window manager. Give a normal top-level
   the click, preserving focus inside its existing child widgets. */
static int focus_pointer_window(Display *d);

struct x_input_state {
    uint32_t epoch;
    int x, y, axes, dropped, skip_left;
    unsigned char down[256], pressed[4];
};

static void release_pressed(Display *d, struct x_input_state *state)
{
    for (unsigned j = 1; j < 4; ++j) if (state->pressed[j]) {
        XTestFakeButtonEvent(d, j, False, CurrentTime);
        state->pressed[j] = 0;
    }
    for (unsigned j = 8; j < 256; ++j) if (state->down[j]) {
        XTestFakeKeyEvent(d, j, False, CurrentTime);
        state->down[j] = 0;
    }
    state->x = state->y = state->axes = state->skip_left = 0;
    state->dropped = 1;
}

static uint32_t input_epoch(const uint32_t *epoch)
{
    return __atomic_load_n(epoch, __ATOMIC_ACQUIRE);
}

static int input(Display *d, int fd, const uint32_t *generation,
                 struct x_input_state *state)
{
    struct input_event ev[64];
    ssize_t n = read(fd, ev, sizeof ev);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    int closing = n <= 0 || n % sizeof ev[0];
    for (int i = 0; !closing && i < n / (ssize_t)sizeof ev[0]; ++i) {
        struct input_event e = ev[i];
        if (e.type == EV_SYN && e.code == SYN_CONFIG) { closing = 1; break; }
        /* Read the generation for each record, including batches which
         * straddle a focus change. A stale SYN_REPORT cannot re-enable
         * delivery. The matching reset can arrive in a later read. */
        uint32_t epoch = input_epoch(generation);
        if (e.type == EV_SYN && e.code == SYN_DROPPED) {
            release_pressed(d, state);
            state->epoch = (uint32_t)e.value;
            continue;
        }
        if (state->epoch != epoch) {
            if (!state->dropped) release_pressed(d, state);
            continue;
        }
        if (state->dropped) {
            if (e.type == EV_SYN && e.code == SYN_REPORT) state->dropped = 0;
            continue;
        }
        if (e.type == EV_ABS && e.code == ABS_X) {
            state->axes = (unsigned)e.value < DESKTOP_W ? 1 : 0;
            state->x = e.value;
        }
        if (e.type == EV_ABS && e.code == ABS_Y) {
            state->axes = state->axes == 1 && (unsigned)e.value < DESKTOP_H ? 2 : 0;
            state->y = e.value;
        }
        if (e.type == EV_SYN && e.code == SYN_REPORT) {
            if (state->axes == 2) XTestFakeMotionEvent(d, 0, state->x, state->y, CurrentTime);
            state->axes = 0;
        }
        if (e.type == EV_KEY && (unsigned)e.value <= 2) {
            unsigned button = e.code == BTN_LEFT ? 1 : e.code == BTN_MIDDLE ? 2 :
                              e.code == BTN_RIGHT ? 3 : 0;
            if (button) {
                if (e.value == 2) continue;
                if (button == 1) {
                    if (e.value == 1) state->skip_left = focus_pointer_window(d);
                    if (state->skip_left) {
                        if (!e.value) state->skip_left = 0;
                        continue;
                    }
                }
                /* Focusing a modal can require several round trips. */
                if (epoch != input_epoch(generation) || state->pressed[button] == e.value)
                    continue;
                if (XTestFakeButtonEvent(d, button, !!e.value, CurrentTime))
                    state->pressed[button] = !!e.value;
            } else if (e.code && e.code <= 247) {
                unsigned key = e.code + 8;
                if (!state->down[key] && e.value != 1) continue;
                if (XTestFakeKeyEvent(d, key, !!e.value, CurrentTime))
                    state->down[key] = !!e.value;
            }
        }
        if (e.type == EV_REL && e.code == REL_WHEEL && e.value) {
            unsigned button = e.value > 0 ? 4 : 5;
            XTestFakeButtonEvent(d, button, True, CurrentTime);
            XTestFakeButtonEvent(d, button, False, CurrentTime);
        }
    }
    explicit_bzero(ev, sizeof ev);
    if (closing || state->epoch != input_epoch(generation)) release_pressed(d, state);
    XFlush(d);
    return closing;
}

/* XGetWindowAttributes pipelines GetWindowAttributes with GetGeometry.
   A window can disappear between those two requests. In that case the
   first succeeds but the second reports BadDrawable, not BadWindow. */
static int (*old_x_error)(Display *, XErrorEvent *);
static int stale_window(Display *d, XErrorEvent *e)
{
    if (e->error_code == BadWindow ||
        (e->error_code == BadDrawable && e->request_code == X_GetGeometry)) return 0;
#ifdef NATIVE_DIAGNOSTICS
    fprintf(stderr, "X11 enumeration error %u request %u\n",
            (unsigned)e->error_code, (unsigned)e->request_code);
#endif
    return old_x_error(d, e);
}

/* A client can unmap a pop-up between the pointer query and the
   focus request. Only an unviewable focus target can cause this BadMatch. */
static int focus_error(Display *d, XErrorEvent *e)
{
    if (e->error_code == BadMatch && e->request_code == X_SetInputFocus) return 0; /* SetInputFocus */
    return stale_window(d, e);
}

/* A server timestamp is required by ICCCM 4.1.7 for WM_TAKE_FOCUS.
   Use only our own property and leave pending damage events untouched. */
static Time server_time(Display *d)
{
    XSetWindowAttributes attr = {.event_mask = PropertyChangeMask};
    Window w = XCreateWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0,
                             InputOnly, CopyFromParent, CWEventMask, &attr);
    XChangeProperty(d, w, XA_WM_NAME, XA_STRING, 8, PropModeReplace,
                    (const unsigned char *)"t", 1);
    XSync(d, False);
    XEvent event;
    Time now = XCheckWindowEvent(d, w, PropertyChangeMask, &event) ?
               event.xproperty.time : CurrentTime;
    XDestroyWindow(d, w);
    return now;
}

static int contains_atom(Display *d, Window w, Atom property, Atom wanted)
{
    Atom type;
    int format;
    unsigned long count, left;
    unsigned char *data = NULL;
    int found = 0;
    if (XGetWindowProperty(d, w, property, 0, 128, False, XA_ATOM, &type,
                           &format, &count, &left, &data) == Success &&
        type == XA_ATOM && format == 32 && data) {
        for (unsigned long i = 0; i < count; ++i)
            if (((Atom *)data)[i] == wanted) found = 1;
    }
    if (data) XFree(data);
    return found;
}

static int ordinary_window(Display *d, Window w, XWindowAttributes *attr)
{
    return XGetWindowAttributes(d, w, attr) && attr->class == InputOutput &&
           attr->map_state == IsViewable && !attr->override_redirect;
}

/* Window geometry restored on a different monitor can be off-screen.
   Position top levels when mapped, without resizing their content or
   preventing subsequent moves. Leave client-managed popups alone. */
static void place_window(Display *d, Window w)
{
    XWindowAttributes a;
    old_x_error = XSetErrorHandler(stale_window);
    if (ordinary_window(d, w, &a)) {
        int xmax = (int)DESKTOP_W - a.width - 2 * a.border_width;
        int ymax = (int)DESKTOP_H - a.height - 2 * a.border_width;
        int x = a.x < 0 || xmax < 0 ? 0 : a.x > xmax ? xmax : a.x;
        int y = a.y < 0 || ymax < 0 ? 0 : a.y > ymax ? ymax : a.y;
        if (x != a.x || y != a.y) XMoveWindow(d, w, x, y);
    }
    XSync(d, False);
    XSetErrorHandler(old_x_error);
}

/* XQueryTree lists bottom to top. Preserve sibling order and give
   priority to the topmost modal, even if its parent was clicked. */
static Window raise_group(Display *d, Window target)
{
    Window root = DefaultRootWindow(d), r, parent, *windows = NULL;
    unsigned count = 0;
    XRaiseWindow(d, target);
    if (!XQueryTree(d, root, &r, &parent, &windows, &count)) return target;
    Atom state = XInternAtom(d, "_NET_WM_STATE", False);
    Atom modal = XInternAtom(d, "_NET_WM_STATE_MODAL", False);
    Window visited[8];
    unsigned depth = 0;
    while (depth < sizeof visited / sizeof *visited) {
        visited[depth++] = target;
        Window active = None;
        for (unsigned i = count > 256 ? count - 256 : 0; i < count; ++i) {
            XWindowAttributes attr;
            Window w = windows[i], owner;
            if (w == target || !XGetTransientForHint(d, w, &owner) ||
                owner != target || !ordinary_window(d, w, &attr)) continue;
            unsigned n = 0;
            while (n < depth && visited[n] != w) ++n;
            if (n != depth) continue;
            XRaiseWindow(d, w);
            if (contains_atom(d, w, state, modal)) active = w;
        }
        if (!active) break;
        XRaiseWindow(d, active);
        target = active;
    }
    if (windows) XFree(windows);
    return target;
}

static void focus_client(Display *d, Window child)
{
    Window root = DefaultRootWindow(d), focus;
    int revert;
    XGetInputFocus(d, &focus, &revert);
    for (int n = 0; n < 64 && focus != None && focus != PointerRoot &&
         focus != root && focus != child; ++n) {
        Window r, parent, *children = NULL;
        unsigned count;
        if (!XQueryTree(d, focus, &r, &parent, &children, &count)) break;
        if (children) XFree(children);
        focus = parent;
    }
    if (focus == child) return; /* Keep keyboard focus in its widget. */
    XWMHints *hints = XGetWMHints(d, child);
    int accept = !hints || !(hints->flags & InputHint) || hints->input;
    if (hints) XFree(hints);
    Atom protocols = XInternAtom(d, "WM_PROTOCOLS", False);
    Atom take = XInternAtom(d, "WM_TAKE_FOCUS", False);
    int request = contains_atom(d, child, protocols, take);
    Time time = request ? server_time(d) : CurrentTime;
    if (accept) XSetInputFocus(d, child, RevertToPointerRoot, time);
    if (request && time != CurrentTime) {
        XEvent e = {0};
        e.xclient.type = ClientMessage;
        e.xclient.display = d;
        e.xclient.window = child;
        e.xclient.message_type = protocols;
        e.xclient.format = 32;
        e.xclient.data.l[0] = take;
        e.xclient.data.l[1] = time;
        XSendEvent(d, child, False, NoEventMask, &e);
    }
}

static int focus_pointer_window(Display *d)
{
    Window root = DefaultRootWindow(d), r, child;
    int x, y, wx, wy, consume = 0;
    unsigned mask;
    if (!XQueryPointer(d, root, &r, &child, &x, &y, &wx, &wy, &mask) || !child) return 0;
    old_x_error = XSetErrorHandler(focus_error);
    XWindowAttributes attr;
    if (ordinary_window(d, child, &attr)) {
        Window selected = raise_group(d, child);
        focus_client(d, selected);
        consume = selected != child;
    }
    XSync(d, False);
    XSetErrorHandler(old_x_error);
    return consume;
}

#include "x_activation.h"

/* Xauthority fields use big endian lengths even on little endian X11.
 * Bind the record to FamilyLocal, this hostname and one display number.
 * Do not consult a user's .Xauthority or fall back to host-based access. */
static char auth_path[X_AUTH_PATH_SIZE];
static pid_t auth_owner;

static int remove_authority(void)
{
    if (!auth_owner || auth_owner != getpid()) return 0;
    if (unlink(auth_path) && errno != ENOENT) return -1;
    auth_owner = 0;
    return 0;
}

static void cleanup_authority(void)
{
    if (remove_authority()) fputs("X11 authority cleanup failed\n", stderr);
}

static int create_authority(const char *display)
{
    struct stat st;
    char host[65];
    unsigned char nonce[X_AUTH_NONCE];
    if (display[0] != ':' || display[1] < '0' || display[1] > '9' || display[2] ||
        lstat(DESKTOP_RUN, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid != DESKTOP_UID || (st.st_mode & 07777) != 0700 ||
        gethostname(host, sizeof host) || !host[0] ||
        getrandom(nonce, sizeof nonce, 0) != sizeof nonce || atexit(cleanup_authority))
        return -1;
    size_t pos = sizeof X_AUTH_PREFIX - 1;
    memcpy(auth_path, X_AUTH_PREFIX, pos);
    for (unsigned i = 0; i < sizeof nonce; ++i) {
        auth_path[pos++] = X_AUTH_HEX[nonce[i] >> 4];
        auth_path[pos++] = X_AUTH_HEX[nonce[i] & 15];
    }
    auth_path[pos] = 0;
    int fd = open(auth_path, X_AUTH_CREATE, 0600);
    if (fd < 0) return -1;
    auth_owner = getpid();

    static const char name[] = "MIT-MAGIC-COOKIE-1";
    enum { COOKIE_BYTES = 16 };
    unsigned char record[2 + 4*2 + sizeof host + 1 + sizeof name + COOKIE_BYTES] = {1, 0};
    size_t n = 2, h = strlen(host);
    record[n++] = 0;
    record[n++] = h;
    memcpy(record + n, host, h);
    n += h;
    record[n++] = 0;
    record[n++] = 1;
    record[n++] = display[1];
    record[n++] = 0;
    record[n++] = sizeof name - 1;
    memcpy(record + n, name, sizeof name - 1);
    n += sizeof name - 1;
    record[n++] = 0;
    record[n++] = COOKIE_BYTES;
    int ok = x_authority_file(fd, 0) &&
             getrandom(record + n, COOKIE_BYTES, 0) == COOKIE_BYTES &&
             write(fd, record, n + COOKIE_BYTES) == (ssize_t)(n + COOKIE_BYTES) &&
             x_authority_file(fd, 1);
    explicit_bzero(record, sizeof record);
    if (close(fd) || !ok || unsetenv("XAUTHLOCALHOSTNAME") ||
        setenv("XAUTHORITY", auth_path, 1)) return -1;
    return 0;
}

/* Xlib may prefer an abstract address, but the Steam Runtime also
 * needs to bind the named filesystem socket into Bubblewrap. Check both
 * possible peers before letting Xlib offer a cookie. */
static int display_peer(int fd, pid_t pid)
{
    struct ucred peer;
    socklen_t len = sizeof peer;
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) &&
           len == sizeof peer && peer.uid == DESKTOP_UID && peer.pid == pid;
}

/* A missing or unreadable -auth file can leave X.Org accepting local
 * clients. Require an actual X11 SetupFailed response to a well-formed
 * anonymous request. A hangup or timeout is not proof of enforcement. */
static int refuses_anonymous(int fd)
{
    const xConnClientPrefix hello = {
        .byteOrder = 'l', .majorVersion = X_PROTOCOL, .minorVersion = X_PROTOCOL_REVISION
    };
    if (send(fd, &hello, sizeof hello, MSG_NOSIGNAL) != sizeof hello) return 0;
    xConnSetupPrefix reply;
    size_t off = 0;
    while (off < sizeof reply) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 5000) != 1 || !(p.revents & POLLIN)) return 0;
        ssize_t got = read(fd, (unsigned char *)&reply + off, sizeof reply - off);
        if (got <= 0) return 0;
        off += got;
    }
    return !reply.success && reply.majorVersion == X_PROTOCOL &&
           reply.minorVersion == X_PROTOCOL_REVISION && reply.lengthReason &&
           reply.length == (reply.lengthReason + 3) / 4;
}

static int private_display(const char *display, pid_t pid)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    int n = snprintf(addr.sun_path, sizeof addr.sun_path, "/tmp/.X11-unix/X%c", display[1]);
    if (n <= 0 || (size_t)n >= sizeof addr.sun_path) return 0;
    struct stat path, ref;
    int fd = open(addr.sun_path, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    int ok = !lstat(addr.sun_path, &path) && S_ISSOCK(path.st_mode) &&
             !fstat(fd, &ref) && path.st_ino == ref.st_ino && path.st_dev == ref.st_dev;
    close(fd);
    if (!ok) return 0;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    ok = !connect(fd, (struct sockaddr *)&addr, sizeof addr) &&
         display_peer(fd, pid) && refuses_anonymous(fd);
    close(fd);
    if (!ok) return 0;
    memmove(addr.sun_path + 1, addr.sun_path, n);
    addr.sun_path[0] = 0;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    socklen_t len = offsetof(struct sockaddr_un, sun_path) + n + 1;
    if (connect(fd, (struct sockaddr *)&addr, len))
        ok = errno == ECONNREFUSED; /* X.Org built without abstract sockets */
    else ok = display_peer(fd, pid) && refuses_anonymous(fd);
    close(fd);
    return ok;
}

#ifdef NATIVE_DIAGNOSTICS
#include "../tests/x_window_info.inc"
/* Only classify window properties in the disposable test image. Never
   print arbitrary titles, X property bytes, image data or QR contents. */
static int login_title(Display *d, Window w, Atom atom)
{
    Atom type;
    int format;
    unsigned long n, left;
    unsigned char *data = NULL;
    int matched = 0;
    if (XGetWindowProperty(d, w, atom, 0, 64, False, AnyPropertyType, &type,
                           &format, &n, &left, &data) == Success &&
        format == 8 && data && !left && strlen((char *)data) == n) {
        const char *names[] = {"Sign in to Steam", "Steam Login", "Steam - Sign In",
                               "Steam Sign In", "Log in to Steam"};
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i)
            if (!strcasecmp((char *)data, names[i])) matched = 1;
    }
    if (data) XFree(data);
    return matched;
}

#include "../tests/steam_layout.inc"

/* Observe desktop-routed motion only. Never inject events into Steam,
 * read text, or record data outside these categorical test markers. */
static unsigned long steam_cursor;
static void login_pointer(Display *d, Window w, const XWindowAttributes *a,
                          const struct desktop_surface *s, const struct login_pair *pair)
{
    int left = a->x + a->border_width, top = a->y + a->border_width;
    int x = left + a->width * 29 / 100, y0 = top + pair->y[0], y1 = top + pair->y[1];
    Window root = DefaultRootWindow(d), child, r, focus;
    unsigned mask;
    int rx, ry, wx, wy, revert, target = 0;
    XGetInputFocus(d, &focus, &revert);
    if (XQueryPointer(d, root, &r, &child, &rx, &ry, &wx, &wy, &mask) &&
        r == root && child == w && !(mask & (Button1Mask|Button2Mask|Button3Mask)) &&
        abs(rx - x) <= 9) {
        if (abs(ry - y0) <= 9) target = 1;
        else if (abs(ry - y1) <= 9) target = 2;
        else if (abs(ry - (y0 - 3*(y1-y0)/4)) <= 6) target = 3;
    }
    fprintf(stderr, "X11 Steam interaction %d %d %d %d %d %d %u %lu\n", x, y0, y1,
            target, login_highlight(s, left, top, a->width, pair),
            root_child(d, focus) == w, s->sequence, steam_cursor);
}

static void observe_steam_windows(Display *d, struct desktop_surface *surface,
                                  const XImage *image)
{
    static Window previous;
    static unsigned seen;
    static long last = -1;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) || last == now.tv_sec) return;
    last = now.tv_sec;
    Window root = DefaultRootWindow(d), p, r, *children = NULL, found = None;
    unsigned count = 0;
    Atom title = XInternAtom(d, "_NET_WM_NAME", False);
    old_x_error = XSetErrorHandler(stale_window);
    if (XQueryTree(d, root, &r, &p, &children, &count)) {
        for (unsigned i = 0; i < count; ++i) {
            Window w = children[i];
            XWindowAttributes a;
            if (!XGetWindowAttributes(d, w, &a) || a.map_state != IsViewable ||
                a.class != InputOutput) continue;
            unsigned ordinal = window_info(d, w, &a);
            if (a.width < 450 || a.height < 270 ||
                a.x < 0 || a.y < 0 || a.x + a.width + 2 * a.border_width > DESKTOP_W ||
                a.y + a.height + 2 * a.border_width > DESKTOP_H) continue;
            int named = login_title(d, w, title) || login_title(d, w, XA_WM_NAME);
            /* Reject covered windows. XQueryTree lists bottom to top. */
            unsigned j;
            for (j = i + 1; j < count; ++j) {
                XWindowAttributes b;
                if (!XGetWindowAttributes(d, children[j], &b)) break;
                if (b.map_state == IsViewable && b.class == InputOutput &&
                    b.x < a.x + a.width + 2 * a.border_width &&
                    b.y < a.y + a.height + 2 * a.border_width &&
                    a.x < b.x + b.width + 2 * b.border_width &&
                    a.y < b.y + b.height + 2 * b.border_width) break;
            }
            if (j != count) continue;
            int helper = named && steam_class(d, w) == 1 && owner_kind(d, w) == 2;
            static unsigned samples[25];
            unsigned sample = helper ? ++samples[ordinal] : 0;
            struct login_pair pair = {0};
            int layout = login_layout(surface, a.x + a.border_width, a.y + a.border_width,
                                      a.width, a.height, sample == 1 || sample == 4 ||
                                      sample == 12 || sample == 45, &pair);
            /* A title alone may be an error dialog. An unidentified
               form is diagnostic evidence only. Neither counts as login. */
            static unsigned outcomes[25];
            unsigned key = (named ? 2 : 0) | (layout ? 1 : 0);
            if (!(outcomes[ordinal] & (1u << key))) {
                outcomes[ordinal] |= 1u << key;
                fprintf(stderr, "X11 Steam candidate %dx%d title %d geometry %d\n",
                        a.width, a.height, named, layout);
            }
            if (helper && layout) {
                found = w;
                if (previous != w) seen = 0;
                /* A stationary login window may have no further X damage.
                   Re-present at most three independently sampled frames
                   from the X server, only while this same uncovered form
                   is still visible. YDE must actually show each frame. */
                static unsigned last_sequence;
                ++seen;
                if (seen >= 4 && seen <= 6 && surface->sequence == last_sequence) {
                    desktop_begin(surface);
                    memcpy(surface->pixels, image->data, sizeof surface->pixels);
                    desktop_end(surface);
                }
                last_sequence = surface->sequence;
                if (seen >= 3) {
                    login_pointer(d, w, &a, surface, &pair);
                    fprintf(stderr, "X11 Steam sign-in title and painted window %dx%d frame %u\n",
                            a.width, a.height, surface->sequence);
                }
                break;
            }
        }
    }
    if (!found) seen = 0;
    previous = found;
    if (children) XFree(children);
    XSync(d, False);
    XSetErrorHandler(old_x_error);
}
#endif

#include "x_capture.h"

static void mirror(Display *d, struct desktop_surface *s, XImage *img)
{
    Window root = DefaultRootWindow(d);
    if (!s->sequence) {
        /* Do not report the X server's empty background as an app frame. */
        const unsigned *pixels = (const unsigned *)img->data;
        unsigned index = 1;
        while (index < DESKTOP_W*DESKTOP_H && pixels[index] == pixels[0]) ++index;
        if (index == DESKTOP_W*DESKTOP_H) return;
        Window p, r, *children = NULL;
        unsigned n = 0;
        int viewable = 0;
        old_x_error = XSetErrorHandler(stale_window);
        if (XQueryTree(d, root, &r, &p, &children, &n)) {
            for (unsigned i = 0; i < n; ++i) {
                XWindowAttributes attr;
                if (XGetWindowAttributes(d, children[i], &attr) &&
                    attr.map_state == IsViewable && attr.class == InputOutput &&
                    attr.width > 1 && attr.height > 1) {
                    viewable = 1;
                    fprintf(stderr, "X11 mapped window %dx%d\n", attr.width, attr.height);
                    break;
                }
            }
        }
        if (children) XFree(children);
        XSync(d, False);
        XSetErrorHandler(old_x_error);
        if (!viewable) return;
    }
    if (!s->sequence || memcmp(s->pixels, img->data, sizeof s->pixels)) {
        desktop_begin(s);
        memcpy(s->pixels, img->data, sizeof s->pixels);
        desktop_end(s);
    }
}

/* A private screen can contain a modal, popups and many invisible
 * Chromium helper windows. WM_DELETE_WINDOW is addressed to one
 * top-level client which advertised that protocol (ICCCM 4.2.8). */
static int request_close(Display *d)
{
    Atom protocols = XInternAtom(d, "WM_PROTOCOLS", False);
    Atom close = XInternAtom(d, "WM_DELETE_WINDOW", False);
    Window root, parent, focus, *children = NULL;
    XWindowAttributes attr;
    int revert, sent = 0;
    unsigned n = 0;
    old_x_error = XSetErrorHandler(stale_window);
    XGetInputFocus(d, &focus, &revert);
    Window target = root_child(d, focus);
    if (!target || !ordinary_window(d, target, &attr)) {
        target = None;
        if (XQueryTree(d, DefaultRootWindow(d), &root, &parent, &children, &n))
            while (n && !target) {
                Window w = children[--n]; /* top to bottom */
                if (ordinary_window(d, w, &attr)) target = w;
            }
        if (children) XFree(children);
    }
    if (target && contains_atom(d, target, protocols, close)) {
        XEvent e = {0};
        e.xclient.type = ClientMessage;
        e.xclient.display = d;
        e.xclient.window = target;
        e.xclient.message_type = protocols;
        e.xclient.format = 32;
        e.xclient.data.l[0] = close;
        e.xclient.data.l[1] = server_time(d);
        sent = XSendEvent(d, target, False, NoEventMask, &e);
    }
    XSync(d, False);
    XSetErrorHandler(old_x_error);
    return sent;
}

/* This supervisor owns a single X server and its client. Pressure Vessel
 * and its descendants may change their process group. Adopt orphaned
 * processes instead of leaving their wait records behind in init. Only
 * reap here after both the launcher and the display have been stopped. */
static int finish_helpers(void)
{
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start)) return 1;
    for (;;) {
        pid_t pid = waitpid(-1, NULL, WNOHANG);
        if (pid < 0 && errno == ECHILD) {
            fputs("X11 application tree stopped\n", stderr);
            return 0;
        }
        if (pid < 0 && errno != EINTR) return 1;
        if (clock_gettime(CLOCK_MONOTONIC, &now)) return 1;
        if (now.tv_sec - start.tv_sec >= 9) {
            fputs("X11 descendants still active after display close\n", stderr);
            return 1;
        }
        if (!pid) usleep(30000);
    }
}

static void stop_group(pid_t leader)
{
    if (leader <= 1 || getpgrp() == leader) return;
    for (int i = 0; i < 80; ++i) {
        waitpid(leader, NULL, WNOHANG);
        if (kill(-leader, 0) < 0 && errno == ESRCH) return;
        if (i == 40) kill(-leader, SIGTERM);
        usleep(30000);
    }
    kill(-leader, SIGKILL);
    while (waitpid(leader, NULL, 0) < 0 && errno == EINTR) {}
}

#ifdef USHERB_SRT_AUDIT
#include "../tests/x_input.inc"
#endif

/* Use the desktop arrow for Xvfb's initial root cursor. XFixes supplies
 * a separate sprite, never pixels from the client window. Read it only
 * when its shape changes, even for an animated cursor on a static frame. */
static int cursor_watch(Display *d, unsigned long *initial)
{
    int base, error, major = 1, minor = 0;
    if (!XFixesQueryExtension(d, &base, &error) ||
        !XFixesQueryVersion(d, &major, &minor) || major < 1) return -1;
    XFixesSelectCursorInput(d, DefaultRootWindow(d), XFixesDisplayCursorNotifyMask);
    XFixesCursorImage *root = XFixesGetCursorImage(d);
    if (root) {
        *initial = root->cursor_serial;
        XFree(root);
    }
    return base;
}

static void cursor_changed(Display *d, struct desktop_surface *s, unsigned long initial)
{
    struct desktop_xwindow *window = (struct desktop_xwindow *)s;
    XFixesCursorImage *src = XFixesGetCursorImage(d);
    struct x_pointer_image *dst = &window->cursor;
    __atomic_add_fetch(&window->cursor_sequence, 1, __ATOMIC_ACQ_REL);
    explicit_bzero(dst, sizeof *dst);
    if (src && src->cursor_serial != initial && src->width <= X_POINTER_MAX &&
        src->height <= X_POINTER_MAX && src->xhot < src->width && src->yhot < src->height) {
        dst->width = src->width;
        dst->height = src->height;
        dst->hot_x = src->xhot;
        dst->hot_y = src->yhot;
        for (unsigned i = 0; i < (unsigned)src->width * src->height; ++i)
            dst->pixels[i] = (uint32_t)src->pixels[i];
    }
    __atomic_add_fetch(&window->cursor_sequence, 1, __ATOMIC_RELEASE);
    if (src) XFree(src);
}

enum game_mode { NO_GAME, LOCAL_GAME, RUNTIME_GAME, WIN32_GAME, PLAY_GAME };

/* Neither the display server nor its clients may keep the desktop's
 * input channel, mapped output surface or compositor X connection.
 * The test client runs after fork without exec, so CLOEXEC alone would
 * be insufficient. Check for parent death during the fork/guard gap. */
static void child_guard(pid_t parent, struct desktop_surface *surface, int fd, Display *d)
{
    if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent ||
        (fd >= 0 && close(fd)) || (d && close(ConnectionNumber(d))) ||
        (surface && munmap(surface, sizeof(struct desktop_xwindow)))) _exit(125);
}

/* No game receives YDE's pipe, mapped frame or X client socket. Recheck
 * the inherited grant before exec. A game never launches another display
 * server or receives the Steam client's display, HOME or session bus. */
static void isolated_game(enum game_mode game, int input_fd, int x_fd, long appid)
{
    char env[X_AUTH_ENV_SIZE];
    if (syscall(USHERB_IS_GAME) != 1 || syscall(USHERB_IS_STEAM) != 0 ||
        input_fd < 3 || x_fd < 3 || input_fd == x_fd ||
        fcntl(input_fd, F_GETFD) != -1 || errno != EBADF ||
        fcntl(x_fd, F_GETFD) != -1 || errno != EBADF ||
        getenv(DESKTOP_INPUT_FD) || getenv(DESKTOP_SURFACE_FD) ||
        getenv(PLAY_TICKET_ENV) || getenv("DBUS_SESSION_BUS_ADDRESS") || !access(STEAM_HOME, F_OK) ||
        !access(DESKTOP_HOME, F_OK) || x_authority_environment(env) ||
        strcmp(env + sizeof X_AUTH_KEY - 1, auth_path)) _exit(125);
    fputs("X11 isolated game handoff OK\n", stderr);
    if (game == PLAY_GAME) {
        char number[32];
        int n = snprintf(number, sizeof number, "%ld", appid);
        if (n <= 0 || (size_t)n >= sizeof number || !game_launcher_installed(PLAY_LAUNCHER) ||
            !play_image_ready(USHERB_PLAY_PAYLOAD)) _exit(125);
        if (!appid) fputs("X11 Steam Play sample descriptor ready\n", stderr);
        else fputs("X11 Steam Play approved descriptor ready\n", stderr);
        /* The only exec to inherit the descriptor. No game path or
         * arguments from the requesting application cross this boundary. */
        if (fcntl(USHERB_PLAY_PAYLOAD, F_SETFD, 0)) _exit(125);
        execl(PLAY_LAUNCHER, "proton", "--play-window", number, (char *)NULL);
    } else if (game == WIN32_GAME && game_launcher_installed(BEACON_LAUNCHER))
        execl(BEACON_LAUNCHER, "winegditest", "--play", (char *)NULL);
    else if (game == LOCAL_GAME)
        execl("/usr/bin/shift-lane", "shift-lane", (char *)NULL);
    _exit(126);
}

/* Called only after the one-way handoff to the ordinary desktop account. */
static void runtime_environment(void)
{
    const char *root = STEAM_USER_ROOT;
    if (chdir(root) || setenv("TMPDIR", "/tmp", 1) ||
        setenv("XDG_RUNTIME_DIR", DESKTOP_RUN, 1) ||
        setenv("PRESSURE_VESSEL_GENERATE_LOCALES", "0", 1) ||
        setenv("PRESSURE_VESSEL_FILESYSTEMS_RW", DESKTOP_RUN, 1) ||
        setenv("STEAMROOT", root, 1) || setenv("XDG_SESSION_TYPE", "x11", 1) ||
        setenv("XDG_DATA_HOME", STEAM_HOME "/.local/share", 1) ||
        setenv("PATH", "/usr/lib/usherb-runtime/bin:/usr/bin:/bin", 1)) _exit(125);
}

static int application(Display *d, struct desktop_surface *s, int fd, int steam,
                       enum game_mode game, long appid)
{
    int event, error, maj, min;
    if (fd >= 0 && !XTestQueryExtension(d, &event, &error, &maj, &min)) {
        fputs("XTEST extension unavailable\n", stderr);
        return 1;
    }
#ifdef USHERB_SRT_AUDIT
    if (test_requested) {
        if (!dropped_events(d)) return 1;
        puts("X11 stale pipe generations discarded");
    }
#endif
    struct activation ctx;
    if (s) activation_open(d, &ctx);
    unsigned long initial_cursor = 0;
    int cursor_base = s ? cursor_watch(d, &initial_cursor) : -1;
    pid_t parent = getpid(), pid = fork();
    if (pid < 0) return 1;
    if (!pid) {
        child_guard(parent, s, fd, d);
        if (setpgid(0, 0)) { perror("X client process group"); _exit(126); }
#ifdef USHERB_SRT_AUDIT
        if (test_requested) {
            _exit(input_client(fd, ConnectionNumber(d)));
        }
#endif
        if (steam)
            execl("/usr/bin/steam-probe", "steam-probe", "--run", NULL);
        else if (game == RUNTIME_GAME) {
            runtime_environment();
            /* The runtime exports this guest's Desktop disk at /run/host.
               Never run a user-supplied path as the desktop or invoke a shell. */
            execl("/usr/bin/desktopbus", "desktopbus", "--", STEAMRT_CLIENT_CONTAINER, "--",
                  "/run/host/usr/bin/shift-lane", "--steamrt", (char *)NULL);
        } else if (game == LOCAL_GAME || game == WIN32_GAME || game == PLAY_GAME)
            isolated_game(game, fd, ConnectionNumber(d), appid);
        else
            execl("/usr/bin/xclock", "xclock", "-geometry", "800x600+0+0",
                  "-bg", "#102235", "-fg", "#abbbee", "-update", "1", NULL);
        perror("X client");
        _exit(126);
    }
    if (game == PLAY_GAME && close(USHERB_PLAY_PAYLOAD)) {
        stop(pid);
        return 1;
    }
    if (setpgid(pid, pid) && getpgid(pid) != pid) {
        stop(pid);
        return 1;
    }
    /* Subscribe to changed areas so a still 800x600 image doesn't
       saturate the local X socket. Refresh occasionally for servers
       which redirect child windows without reporting root damage. */
    int base, damage_error;
    Damage damage = None;
    if (s && XDamageQueryExtension(d, &base, &damage_error)) {
        damage = XDamageCreate(d, DefaultRootWindow(d), XDamageReportNonEmpty);
        XFlush(d);
    }
    /* A user can close a pending game before the first window supports
     * WM_DELETE_WINDOW. Only the launcher's wait status confirms success. */
    int result = game == PLAY_GAME ? 1 : 0;
    struct x_capture capture = {.info.shmid = -1};
    if (s) capture_open(d, &capture);
    struct x_input_state held = {0};
    unsigned idle = 18;
    time_t close_deadline = 0;
    for (;;) {
        int status;
        pid_t rc;
        /* Reap orphaned helpers while Steam or a game is running.
           Only the original launcher's status controls the window. */
        do rc = waitpid(s && (steam || game != NO_GAME) ? -1 : pid, &status, WNOHANG);
        while (rc > 0 && rc != pid);
        if (rc == pid) {
#ifdef NATIVE_DIAGNOSTICS
            if (steam) fprintf(stderr, "X11 launcher wait status %d\n", status);
#endif
            stop_group(pid);
            result = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
            goto finished;
        }
        if (rc < 0 && errno != EINTR) { result = 1; goto finished; }
        if (s) {
            int dirty = !damage || idle++ >= 18, new_shape = 0;
            /* A client producing a continuous event stream must not
             * starve focus revocation or the close pipe. */
            if (!held.dropped && held.epoch != input_epoch(&s->input_epoch)) {
                release_pressed(d, &held);
                XFlush(d);
            }
            for (unsigned n = 0; n < 256 && XPending(d); ++n) {
                XEvent event;
                XNextEvent(d, &event);
                if (cursor_base >= 0 && event.type == cursor_base + XFixesCursorNotify) {
                    new_shape = 1;
#ifdef NATIVE_DIAGNOSTICS
                    steam_cursor = ((XFixesCursorNotifyEvent *)&event)->cursor_serial;
#endif
                }
                if (activation_event(d, &ctx, &event)) dirty = 1;
                if (damage && event.type == base + XDamageNotify) dirty = 1;
            }
            if (new_shape) cursor_changed(d, s, initial_cursor);
            if (dirty) {
                idle = 0;
                if (damage) XDamageSubtract(d, damage, None, None);
                XImage *image = capture_frame(d, &capture);
                if (!image) { result = 1; break; }
                mirror(d, s, image);
#ifdef NATIVE_DIAGNOSTICS
                if (steam && s->sequence) observe_steam_windows(d, s, image);
#endif
                if (image != capture.image) {
                    if (steam) explicit_bzero(image->data, DESKTOP_W * DESKTOP_H * 4);
                    XDestroyImage(image);
                }
            }
        }
        if (close_deadline) {
            /* Keep servicing X and reaping the launcher's orphans. Killing
             * the whole group here would also pull D-Bus out from under CEF. */
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now) || now.tv_sec >= close_deadline) {
                fputs("X11 graceful close timed out\n", stderr);
                result = 1;
                break;
            }
        }
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, fd >= 0 ? 1 : 0, 80) > 0 &&
            ((p.revents & (POLLHUP | POLLERR | POLLNVAL)) || input(d, fd, &s->input_epoch, &held))) {
            /* Do not drain queued keys after the desktop handed off or
             * disconnected. Continue servicing the client's X events. */
            release_pressed(d, &held);
            XFlush(d);
            close(fd);
            fd = -1;
#ifdef NATIVE_DIAGNOSTICS
            struct stat control;
            if (steam && !lstat(STEAM_HOME "/.steam/steam.pipe", &control) &&
                S_ISFIFO(control.st_mode) && control.st_uid == DESKTOP_UID)
                fputs("Steam control FIFO available\n", stderr);
#endif
            if (!request_close(d)) {
                fputs("X11 no close protocol\n", stderr);
                break;
            }
            fputs("X11 close delivered\n", stderr);
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now)) { result = 1; break; }
            /* The compatibility tool allows 30s for wineserver -w plus
             * 10s for its socket and remaining children to disappear. */
            close_deadline = now.tv_sec + (steam ? 60 : game == PLAY_GAME ? 45 :
                                           game == WIN32_GAME ? 20 : 8);
        }
    }
    stop_group(pid);
finished:
    explicit_bzero(&held, sizeof held);
    capture_close(d, &capture);
    if (damage) XDamageDestroy(d, damage);
    return result;
}

#ifdef USHERB_SRT_AUDIT
/* Disposable image only. Launch the same Valve container manager as
   the updater, replacing its client argument with an X11 ABI test.
   No client package, account, network or special privilege is required. */
static int runtime_window(int client)
{
    pid_t parent = getpid(), pid = fork();
    if (pid < 0) return 1;
    if (!pid) {
        child_guard(parent, NULL, -1, NULL);
        runtime_environment();
        if (client) {
            struct stat st;
            if ((mkdir("/tmp/dumps", 0700) && errno != EEXIST) ||
                lstat("/tmp/dumps", &st) || !S_ISDIR(st.st_mode) ||
                st.st_uid != getuid() || (st.st_mode & 0077) ||
                setenv("LANG", "en_US.UTF-8", 1) ||
                setenv("SHELL", "/bin/bash", 1) ||
                setenv("LD_LIBRARY_PATH", STEAM_HOME "/.local/share/Steam/steamrt64:"
                       STEAM_HOME "/.local/share/Steam/ubuntu12_64:/lib/x86_64-linux-gnu:/lib32", 1))
                _exit(125);
        }
        execl(STEAMRT_CLIENT_CONTAINER,
              "srt-client-container", "--",
              client ? STEAM_HOME "/.local/share/Steam/steamrt64/steam" :
                       "/run/host/usr/bin/steam-window", (char *)NULL);
        perror("srt-client-container");
        _exit(126);
    }
    int status;
    pid_t result;
    do result = waitpid(pid, &status, 0); while (result < 0 && errno == EINTR);
    if (result != pid) return 1;
    fprintf(stderr, "SteamRT container wait status %d\n", status);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
#endif

static int graphics_probe(const char *path, const char *option, int i386)
{
    pid_t parent = getpid(), pid = fork();
    if (pid < 0) return 1;
    if (!pid) {
        child_guard(parent, NULL, -1, NULL);
        if (i386 && setenv("LD_LIBRARY_PATH", "/lib32", 1)) _exit(126);
        execl(path, path, option, (char *)NULL);
        perror(path);
        _exit(126);
    }
    pid_t rc;
    int status;
    do rc = waitpid(pid, &status, 0); while (rc < 0 && errno == EINTR);
    return rc != pid || !WIFEXITED(status) || WEXITSTATUS(status);
}

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    int window = argc == 3 && !strcmp(argv[1], "--window");
    enum game_mode game = NO_GAME;
    if (window && !strcmp(argv[2], "shift-lane")) game = LOCAL_GAME;
    if (window && !strcmp(argv[2], "shift-lane-rt")) game = RUNTIME_GAME;
    if (window && !strcmp(argv[2], BEACON_APP)) game = WIN32_GAME;
    if (window && !strcmp(argv[2], PLAY_APP)) game = PLAY_GAME;
    int steam = (window && !strcmp(argv[2], "steam")) ||
                (argc == 2 && !strcmp(argv[1], "--steam"));
    int glinfo = argc == 2 && !strcmp(argv[1], "--glinfo");
    int vkinfo = argc == 2 && !strcmp(argv[1], "--vkinfo");
    int es2tri = argc == 2 && !strcmp(argv[1], "--es2tri");
#ifdef USHERB_SRT_AUDIT
    /* Keep only the test mode across clearenv(). The display server
       child must never consult the discarded launcher environment. */
    const char *test_option = getenv("USHERB_X11_INPUT_TEST");
    test_requested = window && !steam && !strcmp(argv[2], "xclock") && test_option;
    int wire_test = test_requested && !strcmp(test_option, "wire");
    int probe_client = argc == 2 && !strcmp(argv[1], "--steamrt-client");
    int probe = probe_client || (argc == 2 && !strcmp(argv[1], "--steamrt-probe"));
    if (probe) {
        if (getuid() != DESKTOP_UID) return 2;
        steam = 1; /* Use the client's :0 display with GLX enabled. */
    }
#endif
    if (argc != 1 && !glinfo && !vkinfo && !es2tri && !game && !steam &&
        !(window && !strcmp(argv[2], "xclock"))) return 2;
    struct desktop_surface *surface = NULL;
    int fd = -1;
    int steam_session = steam || game == RUNTIME_GAME;
    int game_session = game == LOCAL_GAME || game == WIN32_GAME || game == PLAY_GAME;
    long appid = -1;
    if (window) {
        int image = desktop_fd(DESKTOP_SURFACE_FD), pipefd = desktop_fd(DESKTOP_INPUT_FD);
        int enter = game == PLAY_GAME ? USHERB_ENTER_PLAY_WINDOW :
                    game_session ? USHERB_ENTER_GAME_WINDOW :
                    steam_session ? USHERB_ENTER_STEAM_WINDOW : USHERB_ENTER_WINDOW;
        if (image < 3 || pipefd < 3 || image == pipefd) return 1;
        long ticket = game == PLAY_GAME ? play_read_ticket() : 0;
        if (game == PLAY_GAME && (!ticket || !game_launcher_installed(PLAY_LAUNCHER)))
            return US_PLAY_UNAVAILABLE;
        long granted = ticket ? syscall(enter, image, pipefd, ticket) : syscall(enter, image, pipefd);
        if (granted < 0) {
            if ((game_session || steam_session) && errno == EBUSY) return US_WINDOW_BUSY;
            if (game == PLAY_GAME && errno == ENOENT) return US_PLAY_UNAVAILABLE;
            perror("X11 window handoff");
            return 1;
        }
        if (game == PLAY_GAME) {
            /* The kernel consumes one request, switches profiles and
             * supplies a sealed, initially close-on-exec PE descriptor. */
            if (granted != (uint32_t)ticket || !play_image_ready(USHERB_PLAY_PAYLOAD)) return 1;
            appid = granted;
        } else if (granted) return 1;
        /* Drop the privileged launch environment too. */
        struct desktop_account account;
        const char *tmp = game_session ? GAME_TMP : steam_session ? STEAM_TMP : DESKTOP_TMP;
        const char *home = game_session ? GAME_HOME : steam_session ? STEAM_HOME : DESKTOP_HOME;
        if (clearenv() || desktop_account_read(&account) ||
            setenv(DESKTOP_SURFACE_FD, "3", 1) ||
            setenv(DESKTOP_INPUT_FD, "4", 1) ||
            setenv("HOME", home, 1) ||
            setenv("USER", account.user + strlen("USER="), 1) ||
            setenv("LOGNAME", account.logname + strlen("LOGNAME="), 1) || setenv("PATH", "/usr/bin:/bin", 1) ||
            setenv("XDG_RUNTIME_DIR", game_session ? DESKTOP_RUN : tmp, 1) || setenv("TMPDIR", tmp, 1) ||
            desktop_attach_size(&surface, &fd, sizeof(struct desktop_xwindow)) != 1) {
            fputs("X11 private surface unavailable\n", stderr);
            return 1;
        }
    }
    int handoff = desktop_prepare_launch();
    if (handoff < 0 || (handoff && window)) { perror("private /tmp"); return 1; }
    if (handoff) {
        if (steam)
            execl("/usr/bin/desktopuser", "desktopuser", "--steam", "/usr/bin/xsession",
                  "--steam", (char *)NULL);
        else
            execl("/usr/bin/desktopuser", "desktopuser", "/usr/bin/xsession",
                  glinfo ? "--glinfo" : vkinfo ? "--vkinfo" : es2tri ? "--es2tri" : (char *)NULL,
                  (char *)NULL);
        perror("desktopuser");
        return 1;
    }
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        (steam_session && syscall(USHERB_IS_STEAM) != 1) ||
        (game_session && (syscall(USHERB_IS_GAME) != 1 || syscall(USHERB_IS_STEAM) != 0))) return 1;
    const char *display = game == PLAY_GAME ? ":7" : game == WIN32_GAME ? ":6" :
                          game == RUNTIME_GAME ? ":5" : game == LOCAL_GAME ? ":4" : steam ? ":0" :
                          glinfo ? ":2" : vkinfo ? ":3" : ":1";
    int supervise = window && (steam_session || game_session);
    int glx = steam_session || game == LOCAL_GAME || game == PLAY_GAME || glinfo || vkinfo;
    if (glx && (setenv("GALLIUM_DRIVER", "softpipe", 1) ||
                setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1))) return 1;
    if (supervise && prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)) {
        perror("X11 child supervision");
        return 1;
    }
    if ((game == LOCAL_GAME || game == RUNTIME_GAME) && setenv("EGL_PLATFORM", "x11", 1)) return 1;
    if (setenv("DISPLAY", display, 1) || setenv("XMODIFIERS", "@im=local", 0)) return 1;
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) || create_authority(display)) {
        fputs("X11 private authority unavailable\n", stderr);
        return 1;
    }
    int ready[2];
    if (pipe2(ready, O_CLOEXEC)) return 1;
    pid_t parent = getpid(), pid = fork();
    if (pid < 0) return 1;
    if (!pid) {
        child_guard(parent, surface, fd, NULL);
        if (game == PLAY_GAME && close(USHERB_PLAY_PAYLOAD)) _exit(125);
        close(ready[0]);
        char notify[32];
        snprintf(notify, sizeof notify, "%d", ready[1]);
        if (fcntl(ready[1], F_SETFD, 0)) _exit(126);
        /* X.Org -displayfd notifies us once the local sockets and
           keyboard are ready. Unlike -nolock this also works as uid 1000. */
        const char *shm_option = "+extension";
#ifdef USHERB_SRT_AUDIT
        if (wire_test) shm_option = "-extension";
#endif
        execl("/usr/bin/Xvfb", "Xvfb", display, "-auth", auth_path, "-nolisten", "tcp",
              "-dumbSched", "-displayfd", notify,
              "-noreset", "-screen", "0", "800x600x24", shm_option, "MIT-SHM",
              glx ? "+extension" : "-extension", "GLX", NULL);
        perror("Xvfb");
        _exit(126);
    }
    close(ready[1]);
    fprintf(stderr, "X11 display %s starting (server pid %d)\n", display, pid);
    int result = 1, status;
    char line[2] = {0};
    size_t bytes = 0;
    for (int i = 0; i < 600 && bytes < sizeof line; i++) {
        struct pollfd note = { ready[0], POLLIN, 0 };
        int n = poll(&note, 1, 100);
        if (n < 0 && errno == EINTR) continue;
        if (waitpid(pid, &status, WNOHANG) == pid) {
            fprintf(stderr, "Xvfb exited with wait status %d\n", status);
            return 1;
        }
        if (!n) continue;
        if (n < 0) break;
        ssize_t got = read(ready[0], line + bytes, sizeof line - bytes);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0 || (size_t)got > sizeof line - bytes) break;
        bytes += (size_t)got;
        if (bytes < sizeof line) continue;
        if (line[0] != display[1] || line[1] != '\n') break;
        close(ready[0]);
        ready[0] = -1;
        fputs("X11 server ready, opening local display\n", stderr);
        if (!private_display(display, pid)) {
            fputs("X11 local peer or access control check failed\n", stderr);
            break;
        }
        fputs("X11 pathname peer verified\n", stderr);
        fputs("X11 anonymous setup refused\n", stderr);
        Display *d = XOpenDisplay(display);
        if (!d) { fputs("XOpenDisplay failed after server readiness\n", stderr); break; }
        int sock = ConnectionNumber(d);
        if (!display_peer(sock, pid) || fcntl(sock, F_SETFD, FD_CLOEXEC)) {
            fputs("Unexpected X server identity\n", stderr);
            XCloseDisplay(d);
            break;
        }
        fputs("X11 local peer verified\n", stderr);
        result = check(d);
        if (!result && glinfo) result = graphics_probe("/usr/bin/glxinfo", "-B", 0);
        if (!result && es2tri) result = graphics_probe("/usr/bin/svga-es2check", "--verify", 0);
        if (!result && vkinfo) {
            result = graphics_probe("/usr/bin/vkcheck", "--x11", 0);
            result |= graphics_probe("/usr/bin/vkcheck32", "--x11", 1);
        }
#ifdef USHERB_SRT_AUDIT
        if (probe) {
            if (!result) result = runtime_window(probe_client);
        } else
#endif
        if (!result && (steam || window))
            result = application(d, surface, fd, steam, game, appid);
        XCloseDisplay(d);
        break;
    }
    if (ready[0] >= 0) close(ready[0]);
    fputs("Stopping X11 display\n", stderr);
    stop(pid);
    if (supervise && finish_helpers() && !result) result = 1;
    if (remove_authority()) return 1;
    int verify_removal = game_session;
#ifdef USHERB_SRT_AUDIT
    verify_removal |= test_requested;
#endif
    if (verify_removal) {
        struct stat st;
        if (!lstat(auth_path, &st) || errno != ENOENT) return 1;
        fputs("X11 private authority removed\n", stderr);
    }
    return result;
}
