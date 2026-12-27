/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise glibc and the Linux PTY ABI entirely inside the native guest. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "ptytest line %d: %s (errno %d)\n", __LINE__, #test, errno); \
    return 1; \
} } while (0)

static int child(int master, int slave)
{
    CHECK(close(master) == 0);
    CHECK(setsid() == getpid());
    CHECK(ioctl(slave, TIOCSCTTY, 0) == 0);
    CHECK(tcsetpgrp(slave, getpgrp()) == 0);
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY);
    CHECK(tty >= 0 && tcgetpgrp(tty) == getpgrp() && tcgetsid(tty) == getsid(0));
    CHECK(dup2(slave, STDIN_FILENO) == STDIN_FILENO);
    CHECK(dup2(slave, STDOUT_FILENO) == STDOUT_FILENO);
    CHECK(close(slave) == 0 && isatty(STDIN_FILENO));
    char buf[16];
    CHECK(read(STDIN_FILENO, buf, sizeof buf) == 5 && !memcmp(buf, "ping\n", 5));
    CHECK(write(tty, "po", 2) == 2);
    CHECK(write(STDOUT_FILENO, "ng\n", 3) == 3);
    return 0;
}

int main(void)
{
    const int flags = O_RDWR | O_NOCTTY | O_CLOEXEC;
    int m = posix_openpt(flags | O_NONBLOCK);
    CHECK(m >= 0 && grantpt(m) == 0);
    char path[64], buf[64];
    CHECK(ptsname_r(m, path, sizeof path) == 0 && !strncmp(path, "/dev/pts/", 9));
    CHECK(open(path, flags) < 0 && errno == EIO);
    CHECK(unlockpt(m) == 0);
    int s = open(path, flags | O_NONBLOCK);
    CHECK(s >= 0 && isatty(s) && isatty(m));
    struct stat st;
    CHECK(stat(path, &st) == 0 && S_ISCHR(st.st_mode));
    int other = ioctl(m, TIOCGPTPEER, flags);
    CHECK(other >= 0 && (fcntl(other, F_GETFD) & FD_CLOEXEC));
    CHECK(close(other) == 0);

    struct winsize sz = { .ws_row = 37, .ws_col = 122 }, got = {0};
    CHECK(ioctl(m, TIOCSWINSZ, &sz) == 0 && ioctl(s, TIOCGWINSZ, &got) == 0);
    CHECK(got.ws_row == 37 && got.ws_col == 122);
    struct termios saved, raw;
    CHECK(tcgetattr(m, &saved) == 0 && (saved.c_lflag & ICANON));
    CHECK(write(m, "ab\177c", 4) == 4);
    struct pollfd poller = { s, POLLIN, 0 };
    CHECK(!poll(&poller, 1, 0));
    CHECK(read(s, buf, sizeof buf) == -1 && errno == EAGAIN);
    CHECK(write(m, "\r", 1) == 1 && poll(&poller, 1, 0) == 1);
    CHECK(read(s, buf, sizeof buf) == 3 && !memcmp(buf, "ac\n", 3));
    int available = 0;
    CHECK(ioctl(m, FIONREAD, &available) == 0 && available == 8);
    CHECK(read(m, buf, sizeof buf) == 8 && !memcmp(buf, "ab\b \bc\r\n", 8));
    CHECK(write(m, "\004", 1) == 1 && read(s, buf, sizeof buf) == 0);

    raw = saved;
    cfmakeraw(&raw);
    CHECK(tcsetattr(s, TCSANOW, &raw) == 0);
    const char data[] = {0, 3, 4, '\r', '\n', (char)0xff};
    CHECK(write(m, data, sizeof data) == sizeof data);
    CHECK(read(s, buf, sizeof buf) == sizeof data && !memcmp(buf, data, sizeof data));
    CHECK(read(m, buf, sizeof buf) == -1 && errno == EAGAIN);
    CHECK(write(s, data, sizeof data) == sizeof data);
    CHECK(read(m, buf, sizeof buf) == sizeof data && !memcmp(buf, data, sizeof data));

    saved.c_lflag &= ~ECHO;
    CHECK(tcsetattr(m, TCSAFLUSH, &saved) == 0);
    CHECK(write(m, "ping\n", 5) == 5);
    int pid = fork(), status;
    CHECK(pid >= 0);
    if (!pid) _exit(child(m, s));
    CHECK(close(s) == 0);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    poller.fd = m;
    CHECK(poll(&poller, 1, 1000) == 1 && (poller.revents & POLLIN));
    CHECK(read(m, buf, sizeof buf) == 6 && !memcmp(buf, "pong\r\n", 6));
    CHECK(poll(&poller, 1, 0) == 1 && (poller.revents & POLLHUP));
    CHECK(read(m, buf, sizeof buf) < 0 && errno == EIO);
    CHECK(close(m) == 0 && stat(path, &st) == -1 && errno == ENOENT);

    /* More cycles than the bounded number of pairs exercises slot reuse. */
    for (int i = 0; i < 12; ++i) {
        m = posix_openpt(flags);
        CHECK(m >= 0 && unlockpt(m) == 0);
        s = ioctl(m, TIOCGPTPEER, flags | O_NONBLOCK);
        CHECK(s >= 0 && close(m) == 0);
        CHECK(read(s, buf, sizeof buf) == 0 && close(s) == 0);
    }
    puts("PTY guest ABI passed");
    return 0;
}
