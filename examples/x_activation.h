/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by xsession. One private Xvfb screen, no external WM. Use
 * SubstructureNotify so clients that configure their own windows keep
 * doing so. In particular do not announce a full redirecting WM or
 * disable Chromium's own SetInputFocus fallback via _NET_SUPPORTED. */

static Window root_child(Display *d, Window w)
{
    Window root = DefaultRootWindow(d);
    for (unsigned i = 0; i < 64 && w != None && w != PointerRoot && w != root; ++i) {
        Window r, parent, *children = NULL;
        unsigned n = 0;
        if (!XQueryTree(d, w, &r, &parent, &children, &n)) return None;
        if (children) XFree(children);
        if (r != root) return None;
        if (parent == root) return w;
        w = parent;
    }
    return None;
}

struct activation {
    Atom state, active;
    Window top;
};

static void update_active(Display *d, struct activation *ctx)
{
    Window focus;
    int revert;
    XGetInputFocus(d, &focus, &revert);
    Window w = root_child(d, focus);
    XWindowAttributes attr;
    if (w && !ordinary_window(d, w, &attr)) w = None;
    if (ctx->top == w) return;
    ctx->top = w;
    XChangeProperty(d, DefaultRootWindow(d), ctx->active, XA_WINDOW, 32,
                    PropModeReplace, (unsigned char *)&w, 1);
}

static void activation_open(Display *d, struct activation *ctx)
{
    ctx->state = XInternAtom(d, "WM_STATE", False);
    ctx->active = XInternAtom(d, "_NET_ACTIVE_WINDOW", False);
    ctx->top = PointerRoot; /* force an explicit None on the empty desktop */
    XSelectInput(d, DefaultRootWindow(d), SubstructureNotifyMask | FocusChangeMask);
    update_active(d, ctx);
    XFlush(d);
}

/* Never accept synthetic map/unmap notifications. A request to
 * activate a child, an unmapped window or an override-redirect popup
 * confers no focus. Route parent requests to its top modal instead. */
static int activation_event(Display *d, struct activation *ctx, const XEvent *event)
{
    Window root = DefaultRootWindow(d);
    int map = event->type == MapNotify && !event->xmap.override_redirect;
    int unmap = event->type == UnmapNotify;
    int request = event->type == ClientMessage && event->xclient.format == 32 &&
                  event->xclient.message_type == ctx->active;
    if (!request && (event->xany.send_event ||
        (!map && !unmap && event->type != FocusIn && event->type != FocusOut &&
         event->type != DestroyNotify))) return 0;
    if ((map && event->xmap.event != root) || (unmap && event->xunmap.event != root))
        return 0;
    if (map) place_window(d, event->xmap.window);
    old_x_error = XSetErrorHandler(focus_error);
    XWindowAttributes a;
    if (map) {
        Window w = event->xmap.window;
        if (ordinary_window(d, w, &a)) {
            long state[] = {NormalState, None};
            XSelectInput(d, w, FocusChangeMask);
            XChangeProperty(d, w, ctx->state, ctx->state, 32, PropModeReplace,
                            (const unsigned char *)state, 2);
        }
    } else if (unmap) {
        Window w = event->xunmap.window;
        if (XGetWindowAttributes(d, w, &a) && !a.override_redirect &&
            a.class == InputOutput && a.map_state == IsUnmapped)
            XDeleteProperty(d, w, ctx->state);
    } else if (request) {
        Window w = event->xclient.window;
        if (w && root_child(d, w) == w && ordinary_window(d, w, &a))
            focus_client(d, raise_group(d, w));
    }
    update_active(d, ctx);
    XSync(d, False);
    XSetErrorHandler(old_x_error);
    return map || unmap || request;
}
