/* SPDX-License-Identifier: GPL-2.0-only */
/* Native Linux applications. Keep the desktop's evdev and framebuffer
 * descriptors private. Only the two channel descriptors survive exec. */
#ifndef USHERB_NATIVE_WINDOWS_H
#define USHERB_NATIVE_WINDOWS_H
#include "desktop_surface.h"
#include "steam_status.h"
#include "../desktop.h"

#define APP_WIDTH  (W == 800 ? 640 : DESKTOP_W)
#define APP_HEIGHT (W == 800 ? 480 : DESKTOP_H)

struct native_window {
    pid_t pid;
    int tx;
    struct desktop_surface *surface;
    uint32_t sequence;
    const char *status;
    struct input_event pending[96];
    int count, withdrawn, pending_close;
    uint32_t input_epoch;
    int x_closing, reaped;
    uint32_t appid;
};
static struct native_window native[LINUX_APPS];

static const char *linux_status(int i)
{
    return native[i].pending_close ? "Closing after startup..." : native[i].status;
}
static const uint32_t *linux_pixels(int i)
{
    return native[i].surface ? native[i].surface->pixels : NULL;
}

static int inherit_channel(int fd, const char *name)
{
    char value[16];
    if (fd < 3 || fcntl(fd, F_SETFD, 0) < 0) return -1;
    snprintf(value, sizeof value, "%d", fd);
    return setenv(name, value, 1);
}

static int native_xwindow(int i)
{
    return i == NATIVE_STEAM || i == NATIVE_X || i == NATIVE_SHIFT ||
           i == NATIVE_SHIFT_RT || i == NATIVE_BEACON || i == NATIVE_PLAY;
}

static size_t native_window_bytes(int i)
{
    return native_xwindow(i) ?
        sizeof(struct desktop_xwindow) : sizeof(struct desktop_surface);
}

static int linux_open(int i)
{
    struct native_window *w = &native[i];
    /* MFD_NOEXEC_SEAL for every channel handed to a restricted client. */
    int svga_client = i == NATIVE_SVGA || i == NATIVE_GAME;
    int guest = native_xwindow(i) || svga_client;
    int restrict_client = !guest && getuid() == DESKTOP_UID;
    int fd = memfd_create("yde-window", MFD_CLOEXEC | MFD_ALLOW_SEALING |
                          ((guest || restrict_client) ? 8 : 0));
    size_t bytes = native_window_bytes(i);
    int input[2] = {-1, -1};
    struct desktop_surface *surface = MAP_FAILED;
    if (fd < 0 || ftruncate(fd, bytes) ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) ||
        pipe2(input, O_NONBLOCK | O_CLOEXEC)) goto fail;
    surface = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (surface == MAP_FAILED) goto fail;
    surface->magic = DESKTOP_MAGIC;
    surface->withdrawn = 0;
    pid_t pid = fork();
    if (pid < 0) goto fail;
    if (!pid) {
        close(input[1]);
        if (svga_client) {
            /* The kernel validates the seals and pipe, drops privileges
               and reassigns only these descriptors to 3 and 4. */
            if (syscall(USHERB_ENTER_WINDOW, fd, input[0])) _exit(126);
            char *env[] = {DESKTOP_SURFACE_FD "=3", DESKTOP_INPUT_FD "=4",
                           "HOME=" DESKTOP_HOME, "PATH=/usr/bin:/bin", NULL};
            char *argv[] = {i == NATIVE_GAME ? "svga-game" : "svga-window", NULL};
            execve(i == NATIVE_GAME ? "/usr/bin/svga-game" : "/usr/bin/svga-window", argv, env);
            _exit(127);
        }
        if (restrict_client) {
            /* The ordinary user's compositor owns console device access.
             * Drop it before Qt, Konsole, Firefox or a Wayland launcher
             * runs. Keep the existing Qt paths and authenticated D-Bus
             * session. The kernel replaces descriptors and the cwd. */
            if (syscall(USHERB_ENTER_WINDOW, fd, input[0]) ||
                syscall(USHERB_PRIVATE_TMP) ||
                setenv("HOME", DESKTOP_HOME, 1) ||
                setenv("TMPDIR", DESKTOP_TMP, 1) ||
                setenv("XDG_RUNTIME_DIR", DESKTOP_TMP, 1)) _exit(126);
            fd = 3;
            input[0] = 4;
        }
        if (inherit_channel(fd, DESKTOP_SURFACE_FD) ||
            inherit_channel(input[0], DESKTOP_INPUT_FD)) _exit(126);
        char path[64];
        const char *name = linux_names[i];
        snprintf(path, sizeof path, "/usr/bin/%.*s", LINUX_NAME, name);
        if (guest) {
            if (i == NATIVE_PLAY && play_export_ticket(play_preview)) _exit(US_PLAY_UNAVAILABLE);
            execl("/usr/bin/xsession", "xsession", "--window", name, (char *)NULL);
            perror("/usr/bin/xsession");
            _exit(127);
        }
        if (i >= NATIVE_PLOT) {
            /* Only wlserver may map the desktop channel. The Qt client
             * inherits a private Wayland socket from wlrun. */
            execl("/usr/bin/wlrun", "wlrun", path, i == NATIVE_PLOT ? "3" : (char *)NULL,
                  (char *)NULL);
            perror("/usr/bin/wlrun");
            _exit(127);
        }
        char *argv[] = {path, NULL, NULL, NULL};
        if (!strcmp(name, "kate")) {
            argv[1] = "--block";
            argv[2] = "--new";
        } else if (!strcmp(name, "dolphin")) {
            argv[1] = "--new-window";
            argv[2] = getenv("HOME");
        } else if (!strcmp(name, "konsole")) argv[1] = "--separate";
        execv(path, argv);
        perror(path);
        _exit(127);
    }
    close(fd);
    close(input[0]);
    *w = (struct native_window){ .pid = pid, .tx = input[1], .surface = surface,
                                 .appid = i == NATIVE_PLAY ? (uint32_t)play_preview : 0,
                                 .status = "Starting application..." };
    return 0;
fail:
    perror("yde: native window");
    if (surface != MAP_FAILED) munmap(surface, bytes);
    if (fd >= 0) close(fd);
    if (input[0] >= 0) close(input[0]);
    if (input[1] >= 0) close(input[1]);
    w->status = "Cannot create a window or start the application.";
    return -1;
}

static void linux_close(int i)
{
    struct native_window *w = &native[i];
    if (!w->surface) return;
    size_t bytes = native_window_bytes(i);
    struct desktop_surface *surface = w->surface;
    int clear = native_xwindow(i) && w->reaped;
    close(w->tx);
    /* Unpublish the mapping and discard the entire queue, including any
     * unsent keys. A hidden or slow client can still be writing. Scrub
     * the frame and cursor only after its supervisor has been reaped. */
    explicit_bzero(w, sizeof *w);
    if (clear) explicit_bzero(surface, bytes);
    munmap(surface, bytes);
}

/* With writes <= PIPE_BUF an entire batch is accepted or none of it.
 * Retain unsent events across scheduler turns; do not stall other clients. */
static void native_flush(struct native_window *w)
{
    if (!w->count) return;
    size_t bytes = w->count * sizeof w->pending[0];
    ssize_t n = write(w->tx, w->pending, bytes);
    if (n == (ssize_t)bytes || (n < 0 && errno != EINTR && errno != EAGAIN)) {
        explicit_bzero(w->pending, bytes);
        w->count = 0;
    }
}

static void native_reset_input(struct native_window *w)
{
    explicit_bzero(w->pending, sizeof w->pending);
    w->count = 2;
    w->pending[0] = (struct input_event){
        .type = EV_SYN, .code = SYN_DROPPED, .value = (int)w->input_epoch
    };
    w->pending[1] = (struct input_event){ .type = EV_SYN, .code = SYN_REPORT };
}

/* The input device can generate repeats long after an application loses
 * focus. Only a fresh press in the same window or menu authorizes one.
 * An up event still follows the desktop's ordinary release path. */
static unsigned native_repeat_owner[BTN_MISC];

static int native_key_current(unsigned code, int value, unsigned focus)
{
    if (code >= BTN_MISC) return 1;
    if (value == 2) return focus && native_repeat_owner[code] == focus;
    native_repeat_owner[code] = value == 1 ? focus : 0;
    return 1;
}

/* YDE is the sole input producer. Invalidate the records already in
 * the pipe before discarding our unsent batch. The X bridge releases
 * just the keys/buttons it actually delivered. It resumes only after
 * the reset for this generation, even across a rapid switch back. */
static void native_focus_lost(void)
{
    explicit_bzero(native_repeat_owner, sizeof native_repeat_owner);
    for (int i = 0; i < LINUX_APPS; ++i) {
        struct native_window *w = &native[i];
        if (!native_xwindow(i) || !w->surface || w->x_closing || w->reaped) continue;
        ++w->input_epoch;
        __atomic_store_n(&w->surface->input_epoch, w->input_epoch, __ATOMIC_RELEASE);
        native_reset_input(w);
        native_flush(w);
    }
}

/* Leave room for an absolute position, SYN_REPORT and a button. */
static void native_reserve(struct native_window *w)
{
    if (w->count > 92) native_flush(w);
    if (w->count > 92) {
        /* Recover the modifier and button state on sustained overload. */
        native_reset_input(w);
    }
}

/* Retain PS/2 timestamps and the order of modifier and key transitions.
 * linux_tick flushes the batch before presenting the next frame. */
static void native_key(int i, const struct input_event *event)
{
    struct native_window *w = &native[i];
    if (native_xwindow(i) && (!w->sequence || w->x_closing)) return;
    native_reserve(w);
    w->pending[w->count++] = *event;
}

static void linux_input(int i, int type, int code, int value, int x, int y)
{
    struct native_window *w = &native[i];
    if (!w->surface) return;
    if (native_xwindow(i) && (w->x_closing || (!w->sequence && type != EV_SYN))) return;
    int move = type == EV_REL && code == REL_X;
    native_reserve(w);
    int start = w->count;
    if (type == EV_REL || (type == EV_KEY && code >= BTN_MISC)) {
        w->pending[w->count++] = (struct input_event){ .type = EV_ABS, .code = ABS_X,
            .value = x * DESKTOP_W / APP_WIDTH };
        w->pending[w->count++] = (struct input_event){ .type = EV_ABS, .code = ABS_Y,
            .value = y * DESKTOP_H / APP_HEIGHT };
        w->pending[w->count++] = (struct input_event){ .type = EV_SYN, .code = SYN_REPORT };
    }
    if (!move)
        w->pending[w->count++] = (struct input_event){ .type = type, .code = code, .value = value };
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    for (int j = start; j < w->count; ++j) {
        w->pending[j].input_event_sec = now.tv_sec;
        w->pending[j].input_event_usec = now.tv_nsec / 1000;
    }
    native_flush(w);
}

static void native_request_close(int i)
{
    /* Before publication neither QPA nor the Wayland seat necessarily has
     * a close target. Coalesce early clicks, then issue one normal close.
     * A client may still need its window to display a Save dialog. */
    struct native_window *w = &native[i];
    /* X11 has a close target in the supervisor before the client maps. */
    w->pending_close = w->status != NULL && !native_xwindow(i);
    if (!w->pending_close) linux_input(i, EV_SYN, SYN_CONFIG, 1, 0, 0);
    /* Preserve a queued close across subsequent focus losses. */
    if (native_xwindow(i)) w->x_closing = 1;
}

enum { NATIVE_VISIBILITY = 3 };

/* Reap minimized and withdrawn clients too. No extra frame copies, and no wait on a
 * producer that has been preempted halfway through a repaint. */
static int linux_tick(int i)
{
    struct native_window *w = &native[i];
    int status;
    pid_t done = waitpid(w->pid, &status, WNOHANG);
    if (done > 0 && done == w->pid) {
        w->reaped = 1;
        w->pending_close = 0;
        fprintf(stderr, "native exit /usr/bin/%s status=%d\n", linux_names[i], status);
        if (WIFEXITED(status) && !WEXITSTATUS(status)) return 2;
        if (i == NATIVE_PLAY && !w->sequence && WIFEXITED(status) &&
            WEXITSTATUS(status) == US_PLAY_UNAVAILABLE) {
            w->status = "Запрос игры устарел. Повторите запуск в Steam.";
            return -1;
        }
        if (native_xwindow(i) && !w->sequence && WIFEXITED(status) && WEXITSTATUS(status) == US_WINDOW_BUSY) {
            w->status = i == NATIVE_SHIFT || i == NATIVE_BEACON || i == NATIVE_PLAY
                ? "Закройте другую игру и повторите запуск."
                : "Закройте Steam или shift-lane-rt и повторите запуск.";
            return -1;
        }
        if (i == NATIVE_STEAM && WIFEXITED(status)) {
            switch (WEXITSTATUS(status)) {
            case US_STEAM_OFFLINE:
                w->status = "Нет адреса сети. Проверьте E1000, NAT и net status.";
                break;
            case US_STEAM_DNS:
                w->status = "DNS недоступен. Проверьте net dns repo.steampowered.com";
                break;
            case US_STEAM_CONNECT:
                w->status = "Нет связи с сервером Steam. Выполните webcheck.";
                break;
            case US_STEAM_VERSION:
                w->status = "Для этой версии Steam нужна новая сборка Usherb.";
                break;
            case US_STEAM_HASH:
                w->status = "SHA-256 не совпадает. Установка Steam остановлена.";
                break;
            default:
                w->status = "Steam завершился с ошибкой. См. журнал bootstrap_log.txt.";
                break;
            }
            return -1;
        }
        if (i == NATIVE_BEACON) {
            w->status = "Не удалось запустить Beacon Lights. Проверьте пакет Wine.";
            return -1;
        }
        if (i == NATIVE_SHIFT_RT) {
            w->status = "Steam Runtime failed. Close Steam and check Home.";
            return -1;
        }
        w->status = (i == NATIVE_SVGA || i == NATIVE_GAME) &&
                    WIFEXITED(status) && WEXITSTATUS(status) == 77
                  ? "SVGA3D unavailable. Check VMware 3D settings."
                  : "Application exited unexpectedly.";
        return -1;
    }
    if (done < 0 && errno != EINTR) {
        w->pending_close = 0;
        w->status = "Cannot wait for the application.";
        return -1;
    }
    native_flush(w);
    int withdrawn = !native_xwindow(i) &&
                    __atomic_load_n(&w->surface->withdrawn, __ATOMIC_ACQUIRE) == 1;
    if (withdrawn != w->withdrawn) {
        w->withdrawn = withdrawn;
        fprintf(stderr, "native window %s /usr/bin/%s\n",
                withdrawn ? "withdrawn" : "restored", linux_names[i]);
        return NATIVE_VISIBILITY;
    }
    uint32_t n = __atomic_load_n(&w->surface->sequence, __ATOMIC_ACQUIRE);
    if ((n & 1) || n == w->sequence) return 0;
    w->sequence = n;
    w->status = NULL;
    if (w->pending_close) native_request_close(i);
    return 1;
}
#endif
