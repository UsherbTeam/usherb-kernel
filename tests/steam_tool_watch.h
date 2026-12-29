/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_STEAM_TOOL_WATCH_H
#define USHERB_STEAM_TOOL_WATCH_H

/* Diagnostics in a disposable Steam session, after registration has exited.
 * inotify reports access to these exact two files, without an actor PID.
 * An observed read does not prove that the tool was accepted or selected.
 * No check reads the files, client logs, credentials or other Home entries. */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/inotify.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

struct steam_tool_watch {
    int fd, descriptor, manifest;
};

static inline struct steam_tool_watch steam_tool_watch_start(int updated_client)
{
    struct steam_tool_watch w = {-1, -1, -1};
    const char *manifest = "/usr/lib/usherb/steam-pe64/toolmanifest.vdf";
    const char *descriptor = STEAM_PROFILE_ROOT "/compatibilitytools.d/usherb-pe64.vdf";
    if (!updated_client || syscall(USHERB_IS_STEAM) != 1 || access(manifest, R_OK))
        return w;
    unsigned mask = IN_ACCESS | IN_MODIFY | IN_MOVE_SELF | IN_DELETE_SELF | IN_DONT_FOLLOW;
    w.fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (w.fd >= 0) {
        w.descriptor = inotify_add_watch(w.fd, descriptor, mask);
        w.manifest = inotify_add_watch(w.fd, manifest, mask);
        if (w.descriptor >= 0 && w.manifest >= 0 && w.descriptor != w.manifest) {
            puts("Steam PE64 diagnostic watching two tool files");
            return w;
        }
        close(w.fd);
        w.fd = -1;
    }
    puts("Steam PE64 diagnostic file watches unavailable");
    return w;
}

/* Observe concurrently with the normal wait for this specific client.
 * Always fall back to waitpid for an unavailable or invalidated watch. */
static inline pid_t steam_tool_watch_wait(struct steam_tool_watch w, pid_t pid, int *status)
{
    unsigned seen = 0;
    while (w.fd >= 0 && seen != 3) {
        struct pollfd poller = {w.fd, POLLIN, 0};
        int ready = poll(&poller, 1, 200);
        if (ready > 0) {
            if (!(poller.revents & POLLIN)) break;
            /* No directory watches: an event never has a child name. */
            struct inotify_event event;
            ssize_t n = read(w.fd, &event, sizeof event);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (n != (ssize_t)sizeof event || event.len || event.mask != IN_ACCESS)
                break;
            unsigned bit = event.wd == w.descriptor ? 1u : event.wd == w.manifest ? 2u : 0u;
            if (!bit) break;
            if (!(seen & bit))
                puts(bit == 1 ? "Steam PE64 diagnostic compatibility VDF read" :
                                "Steam PE64 diagnostic toolmanifest read");
            seen |= bit;
        } else if (ready < 0 && errno != EINTR) break;
        pid_t rc = waitpid(pid, status, WNOHANG);
        if (rc == pid || (rc < 0 && errno != EINTR)) {
            int error = errno;
            close(w.fd);
            errno = error;
            return rc;
        }
    }
    if (w.fd >= 0) close(w.fd);
    pid_t rc;
    do rc = waitpid(pid, status, 0); while (rc < 0 && errno == EINTR);
    return rc;
}
#endif
