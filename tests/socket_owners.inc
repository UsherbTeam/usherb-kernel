/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise lsof just as an ordinary unprivileged inspector would.  This
   test owns both peers and discards all output except structural checks. */
#include <netinet/in.h>
#include <sys/prctl.h>

static int owner_entry(const char *text, int pid, int parent, unsigned a, unsigned b)
{
    char pattern[96];
    snprintf(pattern, sizeof pattern, "p%d\n", pid);
    const char *entry = strstr(text, pattern);
    if (!entry || (entry != text && entry[-1] != '\n')) return 0;
    const char *end = strstr(entry, "\np");
    if (!end) end = entry + strlen(entry);
    snprintf(pattern, sizeof pattern, "\nR%d\n", parent);
    const char *ppid = strstr(entry, pattern);
    const char *uid = strstr(entry, "\nu1000\n");
    if (!ppid || ppid >= end || !uid || uid >= end) return 0;
    snprintf(pattern, sizeof pattern, "\nnlocalhost:%u->localhost:%u", a, b);
    const char *name = strstr(entry, pattern);
    if (!name || name >= end) {
        snprintf(pattern, sizeof pattern, "\nn127.0.0.1:%u->127.0.0.1:%u", a, b);
        name = strstr(entry, pattern);
    }
    return name && name < end;
}

static void test_socket_owners(void)
{
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof addr;
    CHECK(listener >= 0 && !bind(listener, (struct sockaddr *)&addr, len));
    CHECK(!listen(listener, 4) && !getsockname(listener, (struct sockaddr *)&addr, &len));
    unsigned server = ntohs(addr.sin_port);
    pid_t peer = fork();
    CHECK(peer >= 0);
    if (!peer) {
        close(listener);
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int hidden = open("/dev/null", O_RDONLY);
        CHECK(fd >= 0 && hidden >= 0 && !connect(fd, (struct sockaddr *)&addr, len));
        int ids[] = {fd, hidden};
        CHECK(write(fd, ids, sizeof ids) == (ssize_t)sizeof ids);
        char c;
        CHECK(read(fd, &c, 1) == 1 && c == 'a');
        CHECK(!prctl(PR_SET_DUMPABLE, 0, 0, 0, 0));
        CHECK(write(fd, "b", 1) == 1 && read(fd, &c, 1) == 1 && c == 'c');
        _exit(0);
    }
    int accepted = accept4(listener, (struct sockaddr *)&addr, &len, SOCK_CLOEXEC);
    int ids[2];
    CHECK(accepted >= 0 && read(accepted, ids, sizeof ids) == (ssize_t)sizeof ids);
    const unsigned client = ntohs(addr.sin_port);
    char path[80], link[64] = {0};
    struct stat st, st2;
    snprintf(path, sizeof path, "/proc/%d/fd/%d", peer, ids[1]);
    CHECK(readlink(path, link, sizeof link - 1) < 0 && open(path, O_RDONLY) < 0);
    snprintf(path, sizeof path, "/proc/%d/fd/%d", peer, ids[0]);
    CHECK(!syscall(SYS_newfstatat, AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW) && S_ISLNK(st.st_mode));
    CHECK(!syscall(SYS_newfstatat, AT_FDCWD, path, &st, 0) && S_ISSOCK(st.st_mode));
    CHECK(!syscall(SYS_fstat, accepted, &st2) && st.st_ino != st2.st_ino);
    CHECK(readlink(path, link, sizeof link - 1) > 0 && !strncmp(link, "socket:[", 8));
    char ident[64];
    snprintf(ident, sizeof ident, "socket:[%lu]", (unsigned long)st.st_ino);
    CHECK(!strcmp(ident, link) && open(path, O_RDWR) < 0 && open(path, O_PATH) < 0);
    int table = open("/proc/net/tcp", O_RDONLY | O_CLOEXEC);
    CHECK(table >= 0);
    char result[8192];
    size_t off = 0;
    for (;;) {
        CHECK(off + 17 < sizeof result);
        ssize_t n = read(table, result + off, 17);
        CHECK(n >= 0);
        if (!n) break;
        off += n;
    }
    close(table);
    result[off] = 0;
    snprintf(ident, sizeof ident, "0100007F:%04X 0100007F:%04X 01", client, server);
    CHECK(strstr(result, ident));
    snprintf(ident, sizeof ident, "0100007F:%04X 0100007F:%04X 01", server, client);
    CHECK(strstr(result, ident));
    static const char ok[] = "TCP proc endpoints and peer metadata OK\n";
    CHECK(write(1, ok, sizeof ok - 1) > 0);

    const char *tool = "/usr/bin/lsof";
    if (access(tool, X_OK)) tool = "/usr/libexec/lsof";
    CHECK(!access(tool, X_OK));
    int pipes[2];
    CHECK(!pipe2(pipes, O_CLOEXEC));
    pid_t probe = fork();
    CHECK(probe >= 0);
    if (!probe) {
        CHECK(dup2(pipes[1], 1) == 1);
        char selection[48];
        snprintf(selection, sizeof selection, "TCP@127.0.0.1:%u", client);
        execl(tool, "lsof", "-P", "-F", "upnR", "-i", selection, (char *)NULL);
        _exit(127);
    }
    close(pipes[1]);
    off = 0;
    for (;;) {
        CHECK(off + 1 < sizeof result);
        ssize_t n = read(pipes[0], result + off, sizeof result - off - 1);
        CHECK(n >= 0);
        if (!n) break;
        off += n;
    }
    result[off] = 0;
    close(pipes[0]);
    int status;
    CHECK(waitpid(probe, &status, 0) == probe);
    int s = owner_entry(result, getpid(), getppid(), server, client);
    int c = owner_entry(result, peer, getpid(), client, server);
    char summary[112];
    int n = snprintf(summary, sizeof summary, "lsof wait=%d bytes=%zu server=%d client=%d\n",
                     status, off, s, c);
    CHECK(n > 0 && n < (int)sizeof summary && write(1, summary, n) == n);
    CHECK(!status && s && c);
    char reply;
    CHECK(write(accepted, "a", 1) == 1 && read(accepted, &reply, 1) == 1 && reply == 'b');
    CHECK(readlink(path, link, sizeof link - 1) < 0);
    CHECK(syscall(SYS_newfstatat, AT_FDCWD, path, &st, 0) < 0);
    CHECK(write(accepted, "c", 1) == 1);
    CHECK(waitpid(peer, &status, 0) == peer && !status);
    close(accepted);
    close(listener);
    static const char verified[] = "lsof identified both TCP owners and respected dumpability OK\n";
    CHECK(write(1, verified, sizeof verified - 1) > 0);
}
