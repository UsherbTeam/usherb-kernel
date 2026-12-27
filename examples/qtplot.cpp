// SPDX-License-Identifier: GPL-2.0-only
// A Qt 5 graph plotter. Qt owns the event loop and paints the shared image.
// Only window negotiation and presentation use libwayland directly.
#include <QCoreApplication>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QTimer>
#include <cmath>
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
    bool configured = false, presented = false, closed = false;
};
void discover(void *data, wl_registry *reg, uint32_t id, const char *name, uint32_t) {
    auto &win = *static_cast<Window *>(data);
    if (!std::strcmp(name, "wl_compositor"))
        win.compositor = static_cast<wl_compositor *>(wl_registry_bind(reg, id, &wl_compositor_interface, 1));
    if (!std::strcmp(name, "wl_shm"))
        win.shm = static_cast<wl_shm *>(wl_registry_bind(reg, id, &wl_shm_interface, 1));
    if (!std::strcmp(name, "xdg_wm_base"))
        win.shell = static_cast<xdg_wm_base *>(wl_registry_bind(reg, id, &xdg_wm_base_interface, 1));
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

void plot(uchar *memory, int cycles) {
    QImage image(memory, W, H, 4 * W, QImage::Format_RGB32);
    QPainter painter(&image);
    painter.fillRect(image.rect(), QColor(15, 24, 42));
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(QColor(48, 64, 86), 1));
    for (int x = 40; x <= 616; x += 36) painter.drawLine(x, 48, x, 384);
    for (int y = 48; y <= 384; y += 28) painter.drawLine(40, y, 616, y);
    painter.setPen(QPen(QColor(120, 144, 164), 1));
    painter.drawLine(40, 216, 616, 216);
    painter.drawLine(328, 48, 328, 384);
    for (int i = 0; i != 2; ++i) {
        QPainterPath curve;
        QColor ink = i ? QColor(60, 222, 195) : QColor(255, 164, 83);
        for (int x = 0; x <= 576; ++x) {
            double phase = (x - 288) * 6.283185307179586 * cycles / 576;
            double y = 216 - 126 * (i ? std::sin(phase) : std::cos(phase));
            if (!x) curve.moveTo(40, y);
            else curve.lineTo(40 + x, y);
        }
        painter.setPen(QPen(ink, 3.5, Qt::SolidLine, Qt::RoundCap));
        painter.drawPath(curve);
        painter.fillRect(i ? 81 : 40, 22, 32, 6, ink);
    }
}

int show(int cycles) {
    Window win;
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
    xdg_toplevel_set_title(top, "Qt Plot");
    xdg_toplevel_set_app_id(top, "org.usherb.qtplot");
    wl_surface_commit(surface);
    if (wl_display_roundtrip(d) < 0 || !win.configured || win.closed) return 5;

    int fd = memfd_create("qtplot", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, bytes)) return 6;
    auto pixels = static_cast<uchar *>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    if (pixels == MAP_FAILED) return 7;
    auto pool = wl_shm_create_pool(win.shm, fd, bytes);
    auto buffer = wl_shm_pool_create_buffer(pool, 0, W, H, W * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    plot(pixels, cycles);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, W, H);
    wl_callback_add_listener(wl_surface_frame(surface), &frameEvents, &win);
    wl_surface_commit(surface);
    while (!win.presented && !win.closed)
        if (wl_display_dispatch(d) < 0) return 8;
    if (!win.closed) {
        std::puts("Qt Plot ready. Press Enter to return.");
        std::fflush(stdout);
        std::getchar();
    }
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
    return 0;
}
}

int main(int argc, char **argv) {
    if (!std::getenv("WAYLAND_SOCKET")) {
        std::fprintf(stderr, "Usage: wlrun qtplot [cycles 1..8]\n");
        return 2;
    }
    qputenv("QT_NO_GLIB", "1");
    QCoreApplication app(argc, argv);
    const int cycles = argc > 1 ? app.arguments().at(1).toInt() : 2;
    if (argc > 2 || cycles < 1 || cycles > 8) return 2;
    std::printf("Qt %s, %d cycles\n", qVersion(), cycles);
    std::fflush(stdout);
    QTimer::singleShot(0, &app, [&] { app.exit(show(cycles)); });
    return app.exec();
}
