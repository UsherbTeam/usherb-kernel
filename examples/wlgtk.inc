/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional 800x600 seat shared by the private application's clients. Used only by wlrun --gtk. */
#include <linux/input.h>
#include <sys/stat.h>

static struct {
    struct compositor *server;
    struct wl_list keyboards, pointers;
    struct wl_event_source *source[2];
    int fd[2], keymap, x, y;
    unsigned map_size, down, locked;
    uint32_t keys[KEY_CNT];
    unsigned nkeys, buttons;
    int moved, lost[2];
    struct surface *focus, *pointer;
} seat;

static uint32_t serial(void)
{
    return wl_display_next_serial(seat.server->display);
}

static void cursor(uint32_t *image)
{
    if (!gtk_mode) return;
    for (int j = 0; j < 17 && seat.y + j < H; ++j)
        for (int i = 0; i <= j/2 && seat.x + i < W; ++i)
            image[(seat.y + j)*W + seat.x + i] =
                i && i < j/2 && j < 16 ? 0xfafafa : 0x101010;
}

static void send_modifiers(struct wl_resource *k, uint32_t number)
{
    unsigned m = seat.down;
    unsigned bits = (m & 3 ? 1 : 0) | (m & 12 ? 4 : 0) |
                    (m & 48 ? 8 : 0) | (m & 192 ? 64 : 0);
    wl_keyboard_send_modifiers(k, number, bits, seat.locked, 0, 0);
}

static void keyboard_enter(struct wl_resource *k, uint32_t number)
{
    if (!owns(k, seat.focus)) return;
    /* A new binding or focus change need not happen between keystrokes. */
    struct wl_array keys = { .size = seat.nkeys * sizeof seat.keys[0], .data = seat.keys };
    wl_keyboard_send_enter(k, number, seat.focus->resource, &keys);
    send_modifiers(k, number);
}

static void set_focus(struct surface *s)
{
    if (s == seat.focus) return;
    struct wl_resource *k;
    if (seat.focus) {
        uint32_t number = serial();
        wl_resource_for_each(k, &seat.keyboards)
            if (owns(k, seat.focus)) wl_keyboard_send_leave(k, number, seat.focus->resource);
    }
    seat.focus = s;
    if (s) {
        uint32_t number = serial();
        wl_resource_for_each(k, &seat.keyboards) keyboard_enter(k, number);
    }
}

static void pointer_frame(struct wl_resource *p)
{
    if (wl_resource_get_version(p) >= 5) wl_pointer_send_frame(p);
}

static void pointer_enter(struct wl_resource *p)
{
    struct surface *s = seat.pointer;
    if (!owns(p, s)) return;
    wl_pointer_send_enter(p, serial(), s->resource,
                          wl_fixed_from_int(seat.x - s->x), wl_fixed_from_int(seat.y - s->y));
    pointer_frame(p);
}

static void pointer_focus(void)
{
    struct surface *s, *target = NULL;
    wl_list_for_each_reverse(s, &seat.server->stack, link) {
        if (!s->dying && visible(s) && !s->no_input && seat.x >= s->x && seat.x < s->x + s->width &&
            seat.y >= s->y && seat.y < s->y + s->height) {
            target = s;
            break;
        }
    }
    if (target == seat.pointer) return;
    struct wl_resource *p;
    if (seat.pointer) {
        wl_resource_for_each(p, &seat.pointers) {
            if (!owns(p, seat.pointer)) continue;
            wl_pointer_send_leave(p, serial(), seat.pointer->resource);
            pointer_frame(p);
        }
    }
    seat.pointer = target;
    wl_resource_for_each(p, &seat.pointers) pointer_enter(p);
}

static void input_focus(struct surface *s, int showing)
{
    if (!gtk_mode || s->server->disconnected) return;
    if (showing && s->top && !s->popup) set_focus(s);
    if (!showing && seat.focus == s) {
        struct surface *next, *target = NULL;
        wl_list_for_each_reverse(next, &seat.server->stack, link)
            if (!next->dying && next->top && !next->popup) { target = next; break; }
        set_focus(target);
    }
    pointer_focus();
}

static unsigned modifier(unsigned code)
{
    switch (code) {
    case KEY_LEFTSHIFT: return 1;
    case KEY_RIGHTSHIFT: return 2;
    case KEY_LEFTCTRL: return 4;
    case KEY_RIGHTCTRL: return 8;
    case KEY_LEFTALT: return 16;
    case KEY_RIGHTALT: return 32;
    case KEY_LEFTMETA: return 64;
    case KEY_RIGHTMETA: return 128;
    default: return 0;
    }
}

static void key_event(unsigned code, int pressed, uint32_t ms)
{
    if (code >= KEY_CNT) return;
    unsigned i = 0;
    while (i < seat.nkeys && seat.keys[i] != code) ++i;
    if (pressed) {
        if (i != seat.nkeys) return;
        if (code == KEY_F4 && (seat.down & 48) && seat.focus && seat.focus->top) {
            xdg_toplevel_send_close(seat.focus->top);
            return;
        }
        seat.keys[seat.nkeys++] = code;
        if (code == KEY_CAPSLOCK) seat.locked ^= 2;
    } else {
        if (i == seat.nkeys) return;
        seat.keys[i] = seat.keys[--seat.nkeys];
    }
    unsigned bit = modifier(code);
    if (pressed) seat.down |= bit;
    else seat.down &= ~bit;
    if (!seat.focus) return;

    /* GDK and the application may each own a wl_keyboard on this seat.
     * Each physical transition has a single serial across all bindings. */
    uint32_t number = serial();
    struct wl_resource *k;
    wl_resource_for_each(k, &seat.keyboards) {
        if (!owns(k, seat.focus)) continue;
        wl_keyboard_send_key(k, number, ms, code, pressed);
        if (bit || code == KEY_CAPSLOCK) send_modifiers(k, number);
    }
}

static void pointer_button(unsigned code, int pressed, uint32_t ms)
{
    unsigned bit = 1u << (code - BTN_LEFT);
    if (!!(seat.buttons & bit) == pressed) return;
    if (pressed) seat.buttons |= bit;
    else seat.buttons &= ~bit;
    pointer_focus();
    if (!seat.pointer) return;
    if (pressed && seat.pointer->top && !seat.pointer->popup) set_focus(seat.pointer);
    uint32_t number = serial();
    struct wl_resource *p;
    wl_resource_for_each(p, &seat.pointers) {
        if (!owns(p, seat.pointer)) continue;
        wl_pointer_send_button(p, number, ms, code, pressed);
        pointer_frame(p);
    }
}

/* The desktop pipe cannot be queried with EVIOCGKEY. Release outstanding
 * input on loss so a modifier, key repeat or drag cannot stay latched.
 * Physical devices each invalidate only their own state. */
static void reset_input(int mouse, uint32_t ms)
{
    if (!ms) {
        struct timespec now = {0};
        clock_gettime(CLOCK_MONOTONIC, &now);
        ms = now.tv_sec * 1000 + now.tv_nsec / 1000000;
    }
    if (!mouse)
        while (seat.nkeys) key_event(seat.keys[seat.nkeys - 1], 0, ms);
    if (mouse || desktop) {
        seat.moved = 0;
        for (unsigned code = BTN_LEFT; code <= BTN_MIDDLE; ++code)
            if (seat.buttons & (1u << (code - BTN_LEFT))) pointer_button(code, 0, ms);
    }
}

static int input_ready(int fd, uint32_t mask, void *data)
{
    (void)mask; (void)data;
    struct input_event events[32];
    ssize_t n = read(fd, events, sizeof events);
    int redraw = 0;
    int mouse = fd != seat.fd[0];
    if (desktop && (!n || (n < 0 && errno != EAGAIN && errno != EINTR)))
        seat.server->disconnected = 1;
    if (n <= 0) return 0;
    for (unsigned i = 0; i < (unsigned)n / sizeof events[0]; ++i) {
        const struct input_event *e = &events[i];
        uint32_t ms = (uint32_t)(e->input_event_sec * 1000 + e->input_event_usec / 1000);
        if (e->type == EV_SYN && e->code == SYN_DROPPED) {
            seat.lost[mouse] = 1;
            reset_input(mouse, ms);
            continue;
        }
        if (seat.lost[mouse]) {
            if (e->type == EV_SYN && e->code == SYN_REPORT) seat.lost[mouse] = 0;
            continue;
        }
        if (e->type == EV_KEY && e->value == 2) continue;
        if (desktop && e->type == EV_SYN && e->code == SYN_CONFIG) {
            if (seat.focus && seat.focus->top) xdg_toplevel_send_close(seat.focus->top);
            continue;
        }
        if (fd == seat.fd[0] && (!desktop || (e->type == EV_KEY && e->code < BTN_MISC))) {
            if (e->type == EV_KEY) key_event(e->code, !!e->value, ms);
            continue;
        }
        struct wl_resource *p;
        if (desktop && e->type == EV_ABS && (e->code == ABS_X || e->code == ABS_Y)) {
            int edge = e->code == ABS_X ? W - 1 : H - 1;
            int *coord = e->code == ABS_X ? &seat.x : &seat.y;
            *coord = e->value < 0 ? 0 : e->value > edge ? edge : e->value;
            seat.moved = 1;
        } else if (e->type == EV_REL && (e->code == REL_X || e->code == REL_Y)) {
            int *coord = e->code == REL_X ? &seat.x : &seat.y;
            int edge = e->code == REL_X ? W - 1 : H - 1;
            *coord += e->value;
            if (*coord < 0) *coord = 0;
            if (*coord > edge) *coord = edge;
            seat.moved = 1;
        } else if (e->type == EV_SYN && e->code == SYN_REPORT && seat.moved) {
            /* The report can straddle the end of a read. */
            seat.moved = 0;
            redraw = 1;
            pointer_focus();
            if (seat.pointer) wl_resource_for_each(p, &seat.pointers) {
                if (!owns(p, seat.pointer)) continue;
                wl_pointer_send_motion(p, ms, wl_fixed_from_int(seat.x - seat.pointer->x),
                                      wl_fixed_from_int(seat.y - seat.pointer->y));
                pointer_frame(p);
            }
        } else if (e->type == EV_KEY && e->code >= BTN_LEFT && e->code <= BTN_MIDDLE) {
            pointer_button(e->code, !!e->value, ms);
        } else if (e->type == EV_REL && e->code == REL_WHEEL && seat.pointer) {
            wl_resource_for_each(p, &seat.pointers) {
                if (!owns(p, seat.pointer)) continue;
                wl_pointer_send_axis(p, ms, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                     wl_fixed_from_int(-10 * e->value));
                pointer_frame(p);
            }
        }
    }
    if (!desktop && redraw && seat.server->front != MAP_FAILED) repaint(seat.server);
    return 0;
}

static void set_cursor(struct wl_client *c, struct wl_resource *p, uint32_t number,
                       struct wl_resource *surface, int32_t x, int32_t y)
{
    (void)c; (void)p; (void)number; (void)x; (void)y;
    if (!surface) return;
    struct surface *s = wl_resource_get_user_data(surface);
    if (!s->xdg && !s->parent) {
        unmap(s);
        s->cursor = 1;
    }
}

static void get_pointer(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    static const struct wl_pointer_interface impl = { .set_cursor = set_cursor, .release = destroy };
    struct wl_resource *p = wl_resource_create(client, &wl_pointer_interface,
                                              wl_resource_get_version(resource), id);
    if (!p) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(p, &impl, NULL, unlink_resource);
    wl_list_insert(&seat.pointers, wl_resource_get_link(p));
    pointer_enter(p);
}

static void get_keyboard(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    static const struct wl_keyboard_interface impl = { .release = destroy };
    struct wl_resource *k = wl_resource_create(client, &wl_keyboard_interface,
                                              wl_resource_get_version(resource), id);
    if (!k) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(k, &impl, NULL, unlink_resource);
    wl_list_insert(&seat.keyboards, wl_resource_get_link(k));
    wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, seat.keymap, seat.map_size);
    if (wl_resource_get_version(k) >= 4) wl_keyboard_send_repeat_info(k, 25, 400);
    if (seat.focus) keyboard_enter(k, serial());
}

static void get_touch(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    (void)client; (void)id;
    wl_resource_post_error(resource, WL_SEAT_ERROR_MISSING_CAPABILITY, "no touchscreen");
}

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct wl_seat_interface impl = {
        .get_pointer = get_pointer, .get_keyboard = get_keyboard,
        .get_touch = get_touch, .release = destroy
    };
    struct wl_resource *r = wl_resource_create(client, &wl_seat_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &impl, data, NULL);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);
    if (version >= 2) wl_seat_send_name(r, "seat0");
}

/* Subsurfaces default to synchronized publication on parent commit. */
static void sub_destroyed(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    wl_list_remove(&s->sibling);
    wl_list_init(&s->sibling);
    s->sub = NULL;
    s->parent = NULL;
    free(s->cached_pixels);
    s->cached_pixels = NULL;
    s->cached = s->desync = s->below = s->move = s->cached_input = 0;
    unmap(s);
}

static void sub_position(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    s->next_x = x < -W ? -W : x > W ? W : x;
    s->next_y = y < -H ? -H : y > H ? H : y;
    s->move = 1;
}

static void sub_order(struct wl_resource *r, struct wl_resource *other, int above)
{
    struct surface *s = wl_resource_get_user_data(r);
    struct surface *ref = wl_resource_get_user_data(other);
    if (!s || !s->parent) return;
    if (s == ref || !ref || (s->parent != ref && (!ref->sub || ref->parent != s->parent))) {
        wl_resource_post_error(r, WL_SUBSURFACE_ERROR_BAD_SURFACE, "not a sibling");
        return;
    }
    wl_list_remove(&s->sibling);
    if (s->parent == ref) {
        s->below = !above;
        wl_list_insert(above ? &ref->children : ref->children.prev, &s->sibling);
    } else {
        s->below = ref->below;
        wl_list_insert(above ? &ref->sibling : ref->sibling.prev, &s->sibling);
    }
}

static void sub_above(struct wl_client *c, struct wl_resource *r, struct wl_resource *ref)
{
    (void)c;
    sub_order(r, ref, 1);
}

static void sub_below(struct wl_client *c, struct wl_resource *r, struct wl_resource *ref)
{
    (void)c;
    sub_order(r, ref, 0);
}

static void sub_sync(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (s) s->desync = 0;
}

static void sub_desync(struct wl_client *c, struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (!s || s->desync) return;
    s->desync = 1;
    if (!synchronized_child(s) && (s->cached || s->cached_input ||
                                  !wl_list_empty(&s->committed_frames)))
        publish(s, c);
}

static void get_subsurface(struct wl_client *c, struct wl_resource *r, uint32_t id,
                           struct wl_resource *surface, struct wl_resource *parent)
{
    static const struct wl_subsurface_interface impl = {
        .destroy = destroy, .set_position = sub_position,
        .place_above = sub_above, .place_below = sub_below,
        .set_sync = sub_sync, .set_desync = sub_desync
    };
    struct surface *s = wl_resource_get_user_data(surface);
    struct surface *p = wl_resource_get_user_data(parent);
    for (struct surface *it = p; it; it = it->parent) {
        if (it == s || s->xdg || s->cursor || s->sub) {
            wl_resource_post_error(r, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "bad surface role");
            return;
        }
    }
    s->sub = wl_resource_create(c, &wl_subsurface_interface, 1, id);
    if (!s->sub) { wl_client_post_no_memory(c); return; }
    s->parent = p;
    wl_list_insert(p->children.prev, &s->sibling);
    wl_resource_set_implementation(s->sub, &impl, s, sub_destroyed);
}

static void bind_subcompositor(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    static const struct wl_subcompositor_interface impl = {
        .destroy = destroy, .get_subsurface = get_subsurface
    };
    struct wl_resource *r = wl_resource_create(c, &wl_subcompositor_interface, version, id);
    if (r) wl_resource_set_implementation(r, &impl, data, NULL);
    else wl_client_post_no_memory(c);
}

/* Keep each connection's private clipboard local to its source client. */
struct clipboard {
    struct peer *owner;
    struct wl_resource *source, *offer;
    char *types[32];
    unsigned count;
};

static void offer_accept(struct wl_client *c, struct wl_resource *r, uint32_t n,
                         const char *type)
{
    (void)c; (void)n;
    struct clipboard *d = wl_resource_get_user_data(r);
    if (d) wl_data_source_send_target(d->source, type);
}

static void offer_receive(struct wl_client *c, struct wl_resource *r,
                          const char *type, int32_t fd)
{
    (void)c;
    struct clipboard *d = wl_resource_get_user_data(r);
    if (d) for (unsigned i = 0; i < d->count; ++i) {
        if (strcmp(d->types[i], type)) continue;
        wl_data_source_send_send(d->source, type, fd);
        break;
    }
    close(fd);
}

static void offer_destroyed(struct wl_resource *r)
{
    struct clipboard *d = wl_resource_get_user_data(r);
    if (d) d->offer = NULL;
}

static void source_offer(struct wl_client *c, struct wl_resource *r, const char *type)
{
    struct clipboard *d = wl_resource_get_user_data(r);
    if (d->count == 32 || strlen(type) > 256) return;
    char *name = strdup(type);
    if (name) d->types[d->count++] = name;
    else wl_client_post_no_memory(c);
}

static void source_destroyed(struct wl_resource *r)
{
    struct clipboard *d = wl_resource_get_user_data(r);
    if (d->owner && d->owner->selection == d) d->owner->selection = NULL;
    if (d->offer) wl_resource_set_user_data(d->offer, NULL);
    for (unsigned i = 0; i < d->count; ++i) free(d->types[i]);
    free(d);
}

static void create_source(struct wl_client *c, struct wl_resource *manager, uint32_t id)
{
    (void)manager;
    static const struct wl_data_source_interface impl = {
        .offer = source_offer, .destroy = destroy
    };
    struct clipboard *d = calloc(1, sizeof *d);
    if (!d) { wl_client_post_no_memory(c); return; }
    d->source = wl_resource_create(c, &wl_data_source_interface, 1, id);
    if (!d->source) { free(d); wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(d->source, &impl, d, source_destroyed);
}

static void set_selection(struct wl_client *c, struct wl_resource *device,
                          struct wl_resource *source, uint32_t n)
{
    (void)n;
    static const struct wl_data_offer_interface impl = {
        .accept = offer_accept, .receive = offer_receive, .destroy = destroy
    };
    struct peer *owner = NULL;
    for (unsigned i = 0; i < MAX_CLIENTS; ++i)
        if (seat.server->peers[i].client == c) { owner = &seat.server->peers[i]; break; }
    if (!owner) return;
    struct clipboard *selection = owner->selection;
    if (selection) {
        if (selection->source == source) return;
        if (selection->offer) wl_resource_set_user_data(selection->offer, NULL);
        selection->offer = NULL;
        wl_data_source_send_cancelled(selection->source);
        owner->selection = NULL;
    }
    if (!source) {
        wl_data_device_send_selection(device, NULL);
        return;
    }
    selection = wl_resource_get_user_data(source);
    selection->owner = owner;
    owner->selection = selection;
    struct wl_resource *offer = wl_resource_create(c, &wl_data_offer_interface, 1, 0);
    if (!offer) { wl_client_post_no_memory(c); return; }
    selection->offer = offer;
    wl_resource_set_implementation(offer, &impl, selection, offer_destroyed);
    wl_data_device_send_data_offer(device, offer);
    for (unsigned i = 0; i < selection->count; ++i)
        wl_data_offer_send_offer(offer, selection->types[i]);
    wl_data_device_send_selection(device, offer);
}

static void start_drag(struct wl_client *c, struct wl_resource *device, struct wl_resource *source,
                       struct wl_resource *origin, struct wl_resource *icon, uint32_t n)
{
    (void)c; (void)device; (void)origin; (void)icon; (void)n;
    if (source) wl_data_source_send_cancelled(source);
}

static void get_device(struct wl_client *c, struct wl_resource *manager, uint32_t id,
                       struct wl_resource *seat_resource)
{
    (void)manager; (void)seat_resource;
    static const struct wl_data_device_interface impl = {
        .start_drag = start_drag, .set_selection = set_selection, .release = destroy
    };
    struct wl_resource *r = wl_resource_create(c, &wl_data_device_interface, 1, id);
    if (r) wl_resource_set_implementation(r, &impl, NULL, NULL);
    else wl_client_post_no_memory(c);
}

static void bind_data(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    static const struct wl_data_device_manager_interface impl = {
        .create_data_source = create_source, .get_data_device = get_device
    };
    struct wl_resource *r = wl_resource_create(c, &wl_data_device_manager_interface, version, id);
    if (r) wl_resource_set_implementation(r, &impl, data, NULL);
    else wl_client_post_no_memory(c);
}

/* xdg-shell version 1. Place transient menus inside the 800x600 work area. */
struct position { int width, height, x, y, dx, dy; };

static void free_position(struct wl_resource *r) { free(wl_resource_get_user_data(r)); }

static int bound(int n, int low, int high) { return n < low ? low : n > high ? high : n; }

static void pos_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{
    (void)c;
    struct position *p = wl_resource_get_user_data(r);
    p->width = bound(w, 1, W);
    p->height = bound(h, 1, H);
}

static void pos_anchor(struct wl_client *c, struct wl_resource *r,
                       int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)c; (void)width;
    struct position *p = wl_resource_get_user_data(r);
    p->x = bound(x, -W, W);
    p->y = bound(y, -H, H) + bound(height, 0, H);
}

static void pos_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{
    (void)c;
    struct position *p = wl_resource_get_user_data(r);
    p->dx = bound(x, -W, W);
    p->dy = bound(y, -H, H);
}

static void pos_hint(struct wl_client *c, struct wl_resource *r, uint32_t hint)
{
    (void)c; (void)r; (void)hint;
}

static void gtk_positioner(struct wl_client *c, uint32_t id)
{
    static const struct xdg_positioner_interface impl = {
        .destroy = destroy, .set_size = pos_size, .set_anchor_rect = pos_anchor,
        .set_anchor = pos_hint, .set_gravity = pos_hint,
        .set_constraint_adjustment = pos_hint, .set_offset = pos_offset
    };
    struct position *p = calloc(1, sizeof *p);
    if (!p) { wl_client_post_no_memory(c); return; }
    struct wl_resource *r = wl_resource_create(c, &xdg_positioner_interface, 1, id);
    if (!r) { free(p); wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &impl, p, free_position);
}

static void popup_grab(struct wl_client *c, struct wl_resource *r, struct wl_resource *input,
                       uint32_t number)
{
    (void)c; (void)r; (void)input; (void)number;
}

static void gtk_popup(struct wl_client *c, struct wl_resource *r, uint32_t id,
                      struct wl_resource *parent, struct wl_resource *positioner)
{
    static const struct xdg_popup_interface impl = { .destroy = destroy_top, .grab = popup_grab };
    struct surface *s = wl_resource_get_user_data(r);
    struct position *p = wl_resource_get_user_data(positioner);
    struct surface *root = parent ? wl_resource_get_user_data(parent) : seat.focus;
    if (s->top || !owns(r, root) || root == s || !root->top || !p->width || !p->height) {
        wl_resource_post_error(r, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "invalid popup");
        return;
    }
    s->role = s->popup = 1;
    s->parent = root;
    s->relative_x = bound(p->x + p->dx, -root->x, W - p->width - root->x);
    s->relative_y = bound(p->y + p->dy, -root->y, H - p->height - root->y);
    s->popup_width = p->width;
    s->popup_height = p->height;
    s->top = wl_resource_create(c, &xdg_popup_interface, 1, id);
    if (s->top) wl_resource_set_implementation(s->top, &impl, s, NULL);
    else wl_client_post_no_memory(c);
}

static int init_keyboard(void)
{
    int source = open("/usr/share/usherb/us.xkb", O_RDONLY | O_CLOEXEC);
    if (source < 0) return -1;
    seat.keymap = memfd_create("xkb", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    int ok = seat.keymap >= 0;
    char data[4096], last = 1;
    while (ok) {
        ssize_t n = read(source, data, sizeof data);
        if (!n) break;
        if (n < 0 || seat.map_size + n > 1024 * 1024 ||
            write(seat.keymap, data, n) != n) {
            ok = 0;
            break;
        }
        seat.map_size += n;
        last = data[n - 1];
    }
    close(source);
    if (!ok || last || !seat.map_size || lseek(seat.keymap, 0, SEEK_SET) < 0) return -1;
    return fcntl(seat.keymap, F_ADD_SEALS,
                 F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL);
}

static int gtk_init_seat(struct compositor *server)
{
    struct wl_display *d = server->display;
    struct wl_event_loop *loop = wl_display_get_event_loop(d);
    seat.server = server;
    seat.x = W / 2;
    seat.y = H / 2;
    wl_list_init(&seat.keyboards);
    wl_list_init(&seat.pointers);
    if (init_keyboard() < 0) { perror("wlserver: US keymap"); return -1; }
    for (int i = 0; i < (desktop ? 1 : 2); ++i) {
        seat.fd[i] = desktop ? desktop_input :
                     open(i ? "/dev/input/event1" : "/dev/input/event0",
                          O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (seat.fd[i] < 0) { perror("wlserver: input"); return -1; }
        seat.source[i] = wl_event_loop_add_fd(loop, seat.fd[i], WL_EVENT_READABLE,
                                               input_ready, NULL);
        if (!seat.source[i]) { perror("wlserver: input watch"); return -1; }
    }
    if (!wl_global_create(d, &wl_seat_interface, 5, server, bind_seat) ||
        !wl_global_create(d, &wl_subcompositor_interface, 1, server, bind_subcompositor) ||
        !wl_global_create(d, &wl_data_device_manager_interface, 1, server, bind_data))
        return -1;
    return 0;
}

static void gtk_shutdown(void)
{
    for (int i = 0; i < 2; ++i) {
        if (seat.source[i]) wl_event_source_remove(seat.source[i]);
        if (seat.fd[i] >= 0) close(seat.fd[i]);
    }
    if (seat.keymap >= 0) close(seat.keymap);
}
