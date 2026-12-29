/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional renderer for the isolated, packaged Steam Play sample. */
#ifndef USHERB_BEACON_DEMO_H
#define USHERB_BEACON_DEMO_H
#include <linux/seccomp.h>
#include "../examples/game_window.h"

#define BEACON_CLOSED GDI_OK "Beacon Lights Win32 closed\r\n"

/* The launcher's stream has already consumed fd 5. Compare using pread
 * without changing any shared offsets. Never accept a path from the PE. */
static int demo_read(int fd, void *data, size_t length, off_t pos)
{
    size_t done = 0;
    while (done < length) {
        ssize_t n = pread(fd, (char *)data + done, length - done, pos + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        done += (size_t)n;
    }
    return 1;
}

static int demo_payload(void)
{
    const int fd = USHERB_PLAY_PAYLOAD;
    struct stat offer, packaged;
    struct statfs fs;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) || !play_image_ready(fd) ||
        fstat(fd, &offer) || offer.st_size > USHERB_PLAY_EXE_MAX) return 0;
    int sample = open("/usr/lib/wine/x86_64-windows/gdi.exe", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (sample < 0) return 0;
    int valid = !fstatfs(sample, &fs) && fs.f_type == 0x55534850 && (fs.f_flags & ST_RDONLY) &&
                !fstat(sample, &packaged) && S_ISREG(packaged.st_mode) &&
                packaged.st_size == offer.st_size;
    char a[8192], b[sizeof a];
    for (off_t pos = 0; valid && pos < offer.st_size;) {
        size_t length = (size_t)(offer.st_size - pos);
        if (length > sizeof a) length = sizeof a;
        valid = demo_read(fd, a, length, pos) && demo_read(sample, b, length, pos) &&
                !memcmp(a, b, length);
        pos += length;
    }
    return !close(sample) && valid;
}

/* Return a distinct status for a clean Esc/WM_CLOSE. After BEACON_END
 * there can be only two known lines and EOF. Never log the input. */
static int demo_result(int fd, int frames)
{
    char bytes[sizeof(GDI_OK WIN_OK)];
    size_t used = 0;
    while (used < sizeof bytes) {
        struct pollfd ready = {fd, POLLIN, 0};
        int rc = poll(&ready, 1, 5000);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || !(ready.revents & (POLLIN | POLLHUP))) return 1;
        ssize_t n = read(fd, bytes + used, sizeof bytes - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return 1;
        if (!n) {
            if (used == sizeof(BEACON_CLOSED) - 1 && !memcmp(bytes, BEACON_CLOSED, used)) return 105;
            return !(frames == 3 && used == sizeof(GDI_OK WIN_OK) - 1 && !memcmp(bytes, GDI_OK WIN_OK, used));
        }
        used += (size_t)n;
    }
    return 1;
}

static int demo_serve(Display *d, int render, int input, int output)
{
    uint32_t last = 0;
    if (!beacon_write(output, "R", 1)) return 1;
    int frames = beacon_serve(d, render, input, output, &last);
    if (frames < 1 || frames > 3 || !last) return 1;
    return demo_result(input, frames);
}

static int demo_service(void)
{
    pid_t parent = getppid();
    if (parent <= 1) return 1;
    guard(parent, 0);
    const char *display = getenv("DISPLAY");
    char auth[X_AUTH_ENV_SIZE];
    struct stat input, output;
    if (syscall(USHERB_IS_GAME) != 1 || syscall(USHERB_IS_STEAM) != 0 ||
        syscall(USHERB_PRIVATE_TMP) || !display || strcmp(display, ":7") ||
        prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1 ||
        prctl(PR_GET_SECCOMP, 0, 0, 0, 0) != SECCOMP_MODE_FILTER ||
        fstat(0, &input) || !S_ISFIFO(input.st_mode) ||
        fstat(1, &output) || !S_ISFIFO(output.st_mode) ||
        x_authority_environment(auth) || !demo_payload() ||
        close(USHERB_PLAY_PAYLOAD) || signal(SIGPIPE, SIG_IGN) == SIG_ERR) return 1;

    int render = beacon_open();
    if (render < 0) return render == -1 ? 77 : 1;
    Display *d = XOpenDisplay(":7");
    int result = 1;
    if (d) {
        struct ucred peer;
        socklen_t len = sizeof peer;
        int screen = DefaultScreen(d), fd = ConnectionNumber(d);
        if (!getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) &&
            len == sizeof peer && peer.uid == DESKTOP_UID && peer.pid > 1 &&
            !fcntl(fd, F_SETFD, FD_CLOEXEC) && DefaultDepth(d, screen) == 24 &&
            DisplayWidth(d, screen) == 800 && DisplayHeight(d, screen) == 600) {
            previous_error = XSetErrorHandler(stale_window);
            result = demo_serve(d, render, 0, 1);
            XSetErrorHandler(previous_error);
        }
        XCloseDisplay(d);
    }
    close(render);
    return result;
}
#endif
