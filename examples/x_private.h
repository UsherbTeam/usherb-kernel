/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_X_PRIVATE_H
#define USHERB_X_PRIVATE_H
#include <X11/Xlib.h>
#include <X11/Xproto.h>
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "x_authority.h"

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
#endif
