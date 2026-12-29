/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by profile.inc. The owner and its sibling are ordinary UID 1000
 * desktop processes in the SAME IPC profile. All file contents are single
 * test bytes. No display, Valve program or real cookie is involved. */
#include <signal.h>
#include "../examples/x_authority.h"
#include "private_stream.inc"

#define XA_LEAF ".Xauthority-0123456789abcdef0123456789abcdef"
#define XA_FILE DESKTOP_RUN "/" XA_LEAF
#define XA_SECOND X_AUTH_PREFIX "fedcba9876543210fedcba9876543210"
#define XA_ALIAS DESKTOP_RUN "/.xauth-test-alias"
#define XA_OTHER DESKTOP_RUN "/.xauth-test-file"
#define XA_SHM "/dev/shm/" XA_LEAF

static ssize_t xauth_send(int sock, int fd)
{
    char byte = 'D';
    struct iovec vec = { &byte, 1 };
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof fd)]; } control = {0};
    struct msghdr msg = { .msg_iov = &vec, .msg_iovlen = 1,
                          .msg_control = control.data, .msg_controllen = sizeof control.data };
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof fd);
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    return sendmsg(sock, &msg, MSG_NOSIGNAL);
}

static int xauth_owner_test(int sock)
{
    int fd = open(XA_FILE, X_AUTH_CREATE, 0600);
    CHECK(fd >= 0 && x_authority_file(fd, 0));
    CHECK(open(XA_FILE, O_RDONLY) < 0 && ftruncate(fd, 4097) < 0 && errno == EFBIG);
    CHECK(write(fd, "S", 1) == 1 && x_authority_file(fd, 1));
    CHECK(write(fd, "T", 1) < 0 && xauth_send(sock, fd) < 0 && errno == EACCES);
    CHECK(!close(fd));
    pid_t reader = fork();
    CHECK(reader >= 0);
    if (!reader) {
        char env[X_AUTH_ENV_SIZE];
        CHECK(!setenv("XAUTHORITY", XA_FILE, 1) && !x_authority_environment(env));
        CHECK(!profile_read(XA_FILE, 'S') && !profile_read(XA_ALIAS, 'S'));
        CHECK(open(XA_FILE, O_RDWR) < 0 && unlink(XA_FILE) < 0);
        fd = open(XA_FILE, O_RDONLY);
        CHECK(fd >= 0 && xauth_send(sock, fd) < 0 && errno == EACCES);
        CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED);
        _exit(0);
    }
    CHECK(!profile_wait(reader) && !profile_read(XA_FILE, 'S'));
    CHECK(write(sock, "R", 1) == 1);
    /* A failed supervisor closes its socket and also releases the owner. */
    char c;
    ssize_t received;
    do received = read(sock, &c, 1); while (received < 0 && errno == EINTR);
    return 1;
}

static int xauth_test(void)
{
    struct statfs before, live, after;
    struct stat st;
    char byte, via[128];
    CHECK(!private_stream_test());
    CHECK(!profile_mark(XA_OTHER, 'F'));
    CHECK(open(XA_FILE, O_CREAT | O_EXCL | O_RDWR, 0600) < 0);
    CHECK(link(XA_OTHER, XA_FILE) < 0 && rename(XA_OTHER, XA_FILE) < 0);
    CHECK(symlink(".xauth-test-file", XA_FILE) < 0 && mkfifo(XA_FILE, 0600) < 0);
    int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = XA_FILE};
    CHECK(server >= 0 && bind(server, (void *)&addr, sizeof addr) < 0 && !close(server));
    CHECK(!profile_read(XA_OTHER, 'F') && !unlink(XA_OTHER));
    CHECK(!symlink(XA_LEAF, XA_ALIAS));
    int dir = open(DESKTOP_RUN, O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0 && !statfs("/dev/shm", &before));
    snprintf(via, sizeof via, "/proc/self/fd/%d/" XA_LEAF, dir);
    int pair[2], status;
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pair[0]);
        _exit(xauth_owner_test(pair[1]));
    }
    CHECK(!close(pair[1]) && read(pair[0], &byte, 1) == 1 && byte == 'R');
    CHECK(!statfs("/dev/shm", &live) && live.f_bfree + 1 == before.f_bfree &&
          live.f_ffree + 1 == before.f_ffree);
    /* A second X supervisor with a valid grant of its own still cannot
     * use the first supervisor's exact path, symlink or backing alias. */
    int second = open(XA_SECOND, X_AUTH_CREATE, 0600);
    CHECK(second >= 0 && write(second, "B", 1) == 1 && !close(second));
    CHECK(!profile_read(XA_SECOND, 'B'));
    CHECK(open(XA_FILE, O_RDONLY) < 0 && lstat(XA_FILE, &st) < 0);
    char env[X_AUTH_ENV_SIZE];
    CHECK(!setenv("XAUTHORITY", XA_FILE, 1) && x_authority_environment(env) < 0);
    CHECK(open(XA_ALIAS, O_RDONLY) < 0 && openat(dir, XA_LEAF, O_RDONLY) < 0);
    CHECK(open(via, O_RDONLY) < 0 && open("/proc/self/root" XA_FILE, O_RDONLY) < 0);
    CHECK(open(DESKTOP_RUN_STORE "/" XA_LEAF, O_RDONLY) < 0 &&
          open("/tmp/.xdg-runtime/" XA_LEAF, O_RDONLY) < 0);
    CHECK(open(XA_FILE, X_AUTH_CREATE, 0600) < 0 && unlink(XA_FILE) < 0);
    CHECK(link(XA_FILE, XA_OTHER) < 0 && rename(XA_FILE, XA_OTHER) < 0);
    CHECK(open(XA_SHM, O_RDONLY) < 0 && !profile_mark(XA_SHM, 'D'));
    CHECK(!profile_read(XA_SHM, 'D') && !unlink(XA_SHM));
    CHECK(!profile_read(XA_SECOND, 'B') && !unlink(XA_SECOND));
    CHECK(!kill(child, SIGKILL) && waitpid(child, &status, 0) == child &&
          WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(!close(pair[0]) && !close(dir) && !unlink(XA_ALIAS));
    CHECK(lstat(XA_FILE, &st) < 0 && errno == ENOENT);
    CHECK(!statfs("/dev/shm", &after) && before.f_bfree == after.f_bfree &&
          before.f_ffree == after.f_ffree);

    /* Reuse the name. Unlink also revokes retained descriptors, and an
     * unrelated object in a recycled SHM slot can still travel via SCM. */
    int fd = open(XA_FILE, X_AUTH_CREATE, 0600);
    CHECK(fd >= 0 && write(fd, "U", 1) == 1 && !close(fd));
    fd = open(XA_FILE, O_RDONLY);
    CHECK(fd >= 0 && !socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pair[0]);
        /* The child's grant predates replacement by the same live owner. */
        CHECK(read(pair[1], &byte, 1) == 1 && byte == 'R');
        CHECK(read(fd, &byte, 1) == 0 && byte == 'R' && open(XA_FILE, O_RDONLY) < 0);
        _exit(0);
    }
    CHECK(!unlink(XA_FILE) && !fstat(fd, &st) && !st.st_nlink && !st.st_size);
    /* Both processes still hold the old description. Its payload page
     * is already gone, before reuse of the exact same public name. */
    CHECK(!statfs("/dev/shm", &after) && before.f_bfree == after.f_bfree);
    CHECK(xauth_send(pair[0], fd) < 0 && errno == EACCES && !close(fd));
    fd = open(XA_FILE, X_AUTH_CREATE, 0600);
    CHECK(fd >= 0 && write(fd, "V", 1) == 1 && !close(fd));
    CHECK(write(pair[0], "R", 1) == 1 && !profile_wait(child));
    CHECK(!profile_read(XA_FILE, 'V') && !unlink(XA_FILE));
    fd = open(XA_SHM, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && xauth_send(pair[0], fd) == 1);
    CHECK(!private_rights(pair[1], fd, MSG_PEEK) && !private_rights(pair[1], fd, 0));
    CHECK(!close(fd) && !unlink(XA_SHM) && !close(pair[0]) && !close(pair[1]));
    CHECK(!statfs("/dev/shm", &after) && before.f_bfree == after.f_bfree &&
          before.f_ffree == after.f_ffree);
    puts("Xauthority same-UID isolation and crash cleanup OK");
    return 0;
}
