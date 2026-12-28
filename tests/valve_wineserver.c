/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional diagnostic of Valve's native wineserver from Proton's Wine
 * gitlink. No Wine prefix is imported and no game or account is used.
 * The initial Unix handshake is documented by server/thread.c:create_thread
 * and server/request.c:send_client_fd in the exact source named in SOURCE. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

#ifndef VALVE_WINE_PROTOCOL
#error Build with host/valve_wineserver.sh to pin the guest protocol.
#endif
#define SERVER "/usr/bin/wineserver"
#define BASE "/tmp/.wine-1000"

static pid_t start_server(int version)
{
    pid_t parent = getpid(), pid = fork();
    if (!pid) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent)
            _exit(125);
        if (version) execl(SERVER, "wineserver", "--version", (char *)NULL);
        else execl(SERVER, "wineserver", "-f", "-d1", "--persistent=1", (char *)NULL);
        perror(SERVER);
        _exit(126);
    }
    return pid;
}

/* Return 1 on normal exit, 0 while running, -1 on failure. Clear a reaped
 * PID immediately, including error paths, so cleanup never signals it. */
static int finished(pid_t *pid)
{
    int status;
    pid_t rc = waitpid(*pid, &status, WNOHANG);
    if (!rc || (rc < 0 && errno == EINTR)) return 0;
    *pid = -1;
    if (rc < 0) { perror("waitpid"); return -1; }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return 1;
    fprintf(stderr, "Valve Wine server wait status %d\n", status);
    return -1;
}

static int exited(pid_t *pid, int ticks)
{
    for (int i = 0; i < ticks; ++i) {
        int rc = finished(pid);
        if (rc) return rc == 1;
        usleep(20000);
    }
    errno = ETIMEDOUT;
    return 0;
}

static int connect_server(pid_t *pid, const char *path)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof addr.sun_path) return -1;
    strcpy(addr.sun_path, path);
    socklen_t size = offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1;
    for (int i = 0; i < 500; ++i) {
        if (finished(pid)) return -1;
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) return -1;
        if (!connect(fd, (struct sockaddr *)&addr, size)) return fd;
        int error = errno;
        close(fd);
        errno = error;
        if (error != ENOENT && error != ECONNREFUSED && error != EAGAIN) return -1;
        usleep(20000);
    }
    errno = ETIMEDOUT;
    return -1;
}

static int has_lock(const char *path, pid_t pid)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    int ok = !fcntl(fd, F_GETLK, &lock) && lock.l_type == F_WRLCK && lock.l_pid == pid;
    close(fd);
    return ok;
}

/* A Unix connect alone can succeed before Wine has initialized its native
 * object table. Require its first protocol message and actual request pipe. */
int valve_test_event(int sock, int request_fd);

static int receive_pipe(int sock)
{
    uint32_t version = 0;
    struct iovec vec = {&version, sizeof version};
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr msg = {
        .msg_iov = &vec, .msg_iovlen = 1,
        .msg_control = control.data, .msg_controllen = sizeof control.data
    };
    struct pollfd pollfd = {sock, POLLIN, 0};
    if (poll(&pollfd, 1, 10000) != 1 || !(pollfd.revents & POLLIN)) return 0;
    ssize_t bytes = recvmsg(sock, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (bytes < 0) return 0;
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
        c->cmsg_len != CMSG_LEN(sizeof(int))) return 0;
    int request;
    memcpy(&request, CMSG_DATA(c), sizeof request);
    struct stat st;
    int ok = bytes == sizeof version && version == VALVE_WINE_PROTOCOL &&
             !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) &&
             !fstat(request, &st) && S_ISFIFO(st.st_mode) &&
             (fcntl(request, F_GETFL) & O_ACCMODE) == O_WRONLY &&
             fcntl(request, F_GETFD) == FD_CLOEXEC;
    if (ok) fprintf(stderr, "Valve Wine protocol %u, SCM_RIGHTS request pipe\n", version);
    if (ok) ok = valve_test_event(sock, request);
    close(request);
    return ok;
}

static int private_dir(const char *path)
{
    struct stat st;
    return !lstat(path, &st) && S_ISDIR(st.st_mode) &&
           st.st_uid == DESKTOP_UID && !(st.st_mode & 0077);
}

#define REQUIRE(x) do { if (!(x)) { \
    fprintf(stderr, "Valve Wine server failed line %d: %s (errno %d)\n", \
            __LINE__, #x, errno); goto out; } } while (0)

int main(void)
{
    char prefix[] = DESKTOP_TMP "/wine-test-XXXXXX";
    char directory[72], endpoint[96], lock[96];
    int made_prefix = 0, own_dir = 0, sock = -1, result = 1;
    pid_t pid = -1, client = -1;
    struct stat st;
    umask(0077);
    REQUIRE(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID &&
            getgid() == DESKTOP_UID && getegid() == DESKTOP_UID);
    REQUIRE(!syscall(USHERB_PRIVATE_TMP));
    REQUIRE(mkdtemp(prefix));
    made_prefix = 1;
    REQUIRE(private_dir(prefix) && !stat(prefix, &st));
    snprintf(directory, sizeof directory, BASE "/server-%llx-%llx",
             (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
    snprintf(endpoint, sizeof endpoint, "%s/socket", directory);
    snprintf(lock, sizeof lock, "%s/lock", directory);
    REQUIRE(lstat(BASE, &st) < 0 ? errno == ENOENT : private_dir(BASE));
    REQUIRE(lstat(directory, &st) < 0 && errno == ENOENT);
    own_dir = 1;
    REQUIRE(!setenv("WINEPREFIX", prefix, 1));
    pid = start_server(1);
    REQUIRE(pid > 1 && exited(&pid, 250));
    pid = start_server(0);
    REQUIRE(pid > 1);
    sock = connect_server(&pid, endpoint);
    REQUIRE(sock >= 0);
    struct ucred peer;
    socklen_t peer_size = sizeof peer;
    REQUIRE(!getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size));
    REQUIRE(peer_size == sizeof peer && peer.pid == pid &&
            peer.uid == DESKTOP_UID && peer.gid == DESKTOP_UID);
    REQUIRE(private_dir(BASE) && private_dir(directory) && has_lock(lock, pid));
    /* A server thread belongs to a real Unix client. Do not register the
     * supervisor's PID: Wine terminates a disconnected client still alive. */
    pid_t parent = getpid();
    client = fork();
    if (!client) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent)
            _exit(125);
        _exit(receive_pipe(sock) ? 0 : 1);
    }
    REQUIRE(client > 1);
    close(sock);
    sock = -1;
    REQUIRE(exited(&client, 800));
    puts("Valve Wine event create/set/reset/close OK");
    /* The real server must observe disconnect, finish its own cleanup
     * and exit normally. Forced termination is always a failed check. */
    REQUIRE(exited(&pid, 600));
    REQUIRE(lstat(endpoint, &st) < 0 && errno == ENOENT);
    result = 0;
out:
    if (sock >= 0) close(sock);
    if (client > 1) {
        if (!kill(client, SIGKILL) || errno == ESRCH)
            while (waitpid(client, NULL, 0) < 0 && errno == EINTR) {}
    }
    if (pid > 1) {
        if (!kill(pid, SIGKILL) || errno == ESRCH)
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    /* Only the fresh prefix and its own server entry, never another
     * session's base directory, lock, registry or running process. */
    if (own_dir && private_dir(BASE) && private_dir(directory)) {
        if (!lstat(endpoint, &st) && S_ISSOCK(st.st_mode)) unlink(endpoint);
        if (!lstat(lock, &st) && S_ISREG(st.st_mode)) unlink(lock);
        rmdir(directory);
    }
    if (made_prefix && private_dir(prefix)) {
        const char *files[] = {"system.reg", "user.reg", "userdef.reg"};
        for (size_t i = 0; i < sizeof files / sizeof files[0]; ++i) {
            char path[96];
            snprintf(path, sizeof path, "%s/%s", prefix, files[i]);
            if (!lstat(path, &st) && S_ISREG(st.st_mode)) unlink(path);
        }
        rmdir(prefix);
    }
    if (!result) puts("Valve Wine server OK (UID 1000, socket, exit)");
    return result;
}
