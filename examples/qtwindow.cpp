// SPDX-License-Identifier: GPL-2.0-only
// Raster Qt client for Usherb's private Wayland connection.
#include "qtwindow.h"
#include <QCoreApplication>
#ifdef USHERB_WIDGETS
#include <QApplication>
#include <QWidget>
#endif
#include <QSocketNotifier>
#include <cerrno>
#include <fcntl.h>
#include <linux/input.h>
#include <QImage>
#include <QTimer>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

namespace {
constexpr int W = 656, H = 432, bytes = W * H * 4;
struct Window {
    wl_compositor *compositor = nullptr;
    wl_shm *shm = nullptr;
    xdg_wm_base *shell = nullptr;
    bool configured = false, presented = false, released = false, closed = false;
    wl_seat *seat = nullptr;
    wl_keyboard *keyboard = nullptr;
    wl_pointer *pointer = nullptr;
    int (*key)(unsigned) = nullptr;
    bool (*click)(int, int) = nullptr;
    int x = 0, y = 0;
    unsigned shifts = 0;
    bool dirty = false;

    void keyboardEvent(unsigned code, int value) {
        if (closed) return;
        if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
            unsigned bit = code == KEY_LEFTSHIFT ? 1 : 2;
            shifts = value ? shifts | bit : shifts & ~bit;
        } else if (value == 1) {
            if (!key) {
                closed = code == KEY_ENTER || code == KEY_ESC;
                return;
            }
            int action = key(code | (shifts ? 1u << 16 : 0));
            closed = action < 0;
            dirty |= action > 0;
        }
    }
};

// The desktop compositor sends evdev codes over a private wl_seat. These
// clients consume physical key positions, so no XKB layout is needed.
const wl_keyboard_listener keyboardEvents = {
    [](void *, wl_keyboard *, uint32_t, int32_t fd, uint32_t) { close(fd); },
    [](void *, wl_keyboard *, uint32_t, wl_surface *, wl_array *) {},
    [](void *p, wl_keyboard *, uint32_t, wl_surface *) { static_cast<Window *>(p)->shifts = 0; },
    [](void *p, wl_keyboard *, uint32_t, uint32_t, uint32_t code, uint32_t state) {
        static_cast<Window *>(p)->keyboardEvent(code, state);
    },
    [](void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {},
    nullptr // repeat_info requires a newer seat than v1
};

void position(void *p, wl_pointer *, uint32_t, wl_fixed_t x, wl_fixed_t y) {
    auto &win = *static_cast<Window *>(p);
    win.x = wl_fixed_to_int(x);
    win.y = wl_fixed_to_int(y);
}
const wl_pointer_listener pointerEvents = [] {
    wl_pointer_listener events{};
    events.enter = [](void *p, wl_pointer *ptr, uint32_t, wl_surface *, wl_fixed_t x, wl_fixed_t y) {
        position(p, ptr, 0, x, y);
    };
    events.leave = [](void *, wl_pointer *, uint32_t, wl_surface *) {};
    events.motion = position;
    events.button = [](void *p, wl_pointer *, uint32_t, uint32_t, uint32_t button, uint32_t state) {
        auto &win = *static_cast<Window *>(p);
        if (!win.closed && button == BTN_LEFT && state == WL_POINTER_BUTTON_STATE_PRESSED)
            win.dirty |= win.click(win.x, win.y);
    };
    events.axis = [](void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {};
    return events;
}();

const wl_seat_listener seatEvents = {
    [](void *p, wl_seat *seat, uint32_t caps) {
        auto &win = *static_cast<Window *>(p);
        if (!win.keyboard && (caps & WL_SEAT_CAPABILITY_KEYBOARD)) {
            win.keyboard = wl_seat_get_keyboard(seat);
            wl_keyboard_add_listener(win.keyboard, &keyboardEvents, p);
        }
        if (win.click && !win.pointer && (caps & WL_SEAT_CAPABILITY_POINTER)) {
            win.pointer = wl_seat_get_pointer(seat);
            wl_pointer_add_listener(win.pointer, &pointerEvents, p);
        }
    },
    nullptr // name is not sent to v1 seats
};
void discover(void *data, wl_registry *reg, uint32_t id, const char *name, uint32_t) {
    auto &win = *static_cast<Window *>(data);
    if (!std::strcmp(name, "wl_compositor"))
        win.compositor = static_cast<wl_compositor *>(wl_registry_bind(reg, id, &wl_compositor_interface, 1));
    if (!std::strcmp(name, "wl_shm"))
        win.shm = static_cast<wl_shm *>(wl_registry_bind(reg, id, &wl_shm_interface, 1));
    if (!std::strcmp(name, "xdg_wm_base"))
        win.shell = static_cast<xdg_wm_base *>(wl_registry_bind(reg, id, &xdg_wm_base_interface, 1));
    else if (!win.seat && !std::strcmp(name, "wl_seat")) {
        win.seat = static_cast<wl_seat *>(wl_registry_bind(reg, id, &wl_seat_interface, 1));
        wl_seat_add_listener(win.seat, &seatEvents, data);
    }
}
const wl_registry_listener registryEvents = {discover, [](void *, wl_registry *, uint32_t) {}};
const xdg_wm_base_listener shellEvents = {
    [](void *, xdg_wm_base *s, uint32_t serial) { xdg_wm_base_pong(s, serial); }
};
const xdg_surface_listener surfaceEvents = {
    [](void *p, xdg_surface *s, uint32_t serial) {
        xdg_surface_ack_configure(s, serial);
        static_cast<Window *>(p)->configured = true;
    }
};
const xdg_toplevel_listener topEvents = {
    [](void *, xdg_toplevel *, int32_t, int32_t, wl_array *) {},
    [](void *p, xdg_toplevel *) { static_cast<Window *>(p)->closed = true; },
#ifdef XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION
    nullptr,
#endif
#ifdef XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION
    nullptr,
#endif
};
const wl_callback_listener frameEvents = {
    [](void *p, wl_callback *cb, uint32_t) {
        static_cast<Window *>(p)->presented = true;
        wl_callback_destroy(cb);
    }
};

const wl_buffer_listener bufferEvents = {
    [](void *p, wl_buffer *) { static_cast<Window *>(p)->released = true; }
};
}

int run_window(int argc, char **argv, const char *title,
               void (*paint)(QPainter &), int (*key)(unsigned), int interval_ms,
               bool (*click)(int, int)) {
    if (!std::getenv("WAYLAND_SOCKET")) {
        std::fprintf(stderr, "Run this application from YDE or use wlrun.\n");
        return 2;
    }
    qputenv("QT_NO_GLIB", "1");
#ifdef USHERB_WIDGETS
    // Qt's minimal QPA provides widget layout and events. Our existing
    // Wayland client below transports the resulting raster to the guest.
    qputenv("QT_QPA_PLATFORM", "minimal");
    qputenv("QT_QPA_PLATFORM_PLUGIN_PATH", "/usr/lib/usherb-qt6/platforms");
    qputenv("QT_STYLE_OVERRIDE", "Fusion");
    QApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    std::printf("Usherb Qt Widgets %s, QPA %s\n", qVersion(),
                qPrintable(app.platformName()));
    std::fflush(stdout);
#else
    QCoreApplication app(argc, argv);
#endif
    Window win;
    win.key = key;
    win.click = click;
    wl_display *d = wl_display_connect(nullptr);
    if (!d) return 3;
    auto reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &registryEvents, &win);
    if (wl_display_roundtrip(d) < 0 || !win.shell || !win.compositor || !win.shm) return 4;
    xdg_wm_base_add_listener(win.shell, &shellEvents, &win);
    auto surface = wl_compositor_create_surface(win.compositor);
    auto role = xdg_wm_base_get_xdg_surface(win.shell, surface);
    xdg_surface_add_listener(role, &surfaceEvents, &win);
    auto top = xdg_surface_get_toplevel(role);
    xdg_toplevel_add_listener(top, &topEvents, &win);
    xdg_toplevel_set_title(top, title);
    xdg_toplevel_set_app_id(top, argv[0]);
    wl_surface_commit(surface);
    if (wl_display_roundtrip(d) < 0 || !win.configured || win.closed) return 5;

    int fd = memfd_create("usherb-qt", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, bytes)) return 6;
    auto pixels = static_cast<uchar *>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    if (pixels == MAP_FAILED) return 7;
    auto pool = wl_shm_create_pool(win.shm, fd, bytes);
    auto buffer = wl_shm_pool_create_buffer(pool, 0, W, H, W * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_buffer_add_listener(buffer, &bufferEvents, &win);
    auto draw = [&]() {
        win.dirty = false;
        QImage image(pixels, W, H, 4 * W, QImage::Format_RGB32);
        QPainter painter(&image);
        paint(painter);
        painter.end();
        win.released = win.presented = false;
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage(surface, 0, 0, W, H);
        wl_callback_add_listener(wl_surface_frame(surface), &frameEvents, &win);
        wl_surface_commit(surface);
        // wlserver copies the surface before releasing it. The next Qt
        // paint must wait for that release, not just for the frame callback.
        while ((!win.presented || !win.released) && !win.closed)
            if (wl_display_dispatch(d) < 0) return false;
        return !win.closed;
    };
    // Never open the desktop's evdev device or consume its serial input.
    // Standalone wlrun has no seat and keeps its original controls.
    int input = win.seat ? wl_display_get_fd(d) :
                key ? open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC) : STDIN_FILENO;
    if (input < 0 || (win.seat && !win.keyboard)) return 8;
    // A dispatch waiting for a frame can itself receive a key. Callbacks
    // update state only. Repaint after release, never recursively.
    auto refresh = [&]() {
        do {
            if (!draw()) return false;
        } while (win.dirty);
        return true;
    };
    if (!refresh()) return win.closed ? 0 : 8;
    QSocketNotifier keys(input, QSocketNotifier::Read);
    QObject::connect(&keys, &QSocketNotifier::activated, [&] {
        if (win.seat) {
            if (wl_display_dispatch(d) < 0) { app.exit(9); return; }
        } else if (!key) {
            std::getchar();
            app.quit();
            return;
        } else {
            input_event events[32];
            ssize_t n = read(input, events, sizeof events);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
            if (n <= 0) { app.exit(9); return; }
            for (int i = 0; i < int(n / sizeof events[0]); ++i) {
                const auto &ev = events[i];
                if (ev.type == EV_SYN && ev.code == SYN_DROPPED) win.shifts = 0;
                if (ev.type == EV_KEY) win.keyboardEvent(ev.code, ev.value);
            }
        }
        if (win.closed) app.quit();
        else if (win.dirty && !refresh()) app.exit(win.closed ? 0 : 8);
    });
    QTimer timer;
    QObject::connect(&timer, &QTimer::timeout, [&] {
        if (!refresh()) app.exit(win.closed ? 0 : 8);
    });
    if (interval_ms > 0) timer.start(interval_ms);
    std::printf("%s ready.%s\n", title, key ? "" : " Press Enter to return.");
    std::fflush(stdout);
    int status = app.exec();
    keys.setEnabled(false);
#ifdef USHERB_WIDGETS
    for (auto *w : QApplication::topLevelWidgets()) delete w;
#endif
    if (!win.seat && key) close(input);
    if (win.pointer) wl_pointer_destroy(win.pointer);
    if (win.keyboard) wl_keyboard_destroy(win.keyboard);
    if (win.seat) wl_seat_destroy(win.seat);
    wl_buffer_destroy(buffer);
    xdg_toplevel_destroy(top);
    xdg_surface_destroy(role);
    wl_surface_destroy(surface);
    xdg_wm_base_destroy(win.shell);
    wl_shm_destroy(win.shm);
    wl_compositor_destroy(win.compositor);
    wl_registry_destroy(reg);
    wl_display_flush(d);
    wl_display_disconnect(d);
    munmap(pixels, bytes);
    return status;
}
