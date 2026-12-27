/* SPDX-License-Identifier: GPL-2.0-only */
/* Guest test for x86-64 POSIX byte-range locks on the desktop home disk. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "locktest FAIL line %d: %s (errno %d)\n", \
                __LINE__, #test, errno); \
        _exit(1); \
    } \
} while (0)

static const char name[] = "/home/desktop/.locktest";
static const off_t high = 1L << 30;  /* SQLite-style locking beyond EOF */

static int lock(int fd, int cmd, short type, off_t start, off_t length)
{
    struct flock range = {
        .l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = length
    };
    return fcntl(fd, cmd, &range);
}

static void query(int fd, off_t at, pid_t pid, short type, off_t first, off_t length)
{
    struct flock range = {
        .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = at, .l_len = 1
    };
    CHECK(fcntl(fd, F_GETLK, &range) == 0);
    CHECK(range.l_type == type);
    if (type != F_UNLCK) {
        CHECK(range.l_pid == pid);
        CHECK(range.l_whence == SEEK_SET && range.l_start == first && range.l_len == length);
    }
}

static void receive(int fd, char expected)
{
    char c;
    CHECK(read(fd, &c, 1) == 1 && c == expected);
}

int main(void)
{
    int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    int alias = dup(fd);
    CHECK(alias >= 0);
    CHECK(lock(fd, F_SETLK, F_WRLCK, 10, 10) == 0);
    CHECK(lock(alias, F_SETLK, F_WRLCK, 20, 10) == 0);
    CHECK(lseek(fd, 25, SEEK_SET) == 25);
    struct flock gap = { .l_type = F_UNLCK, .l_whence = SEEK_CUR, .l_len = -10 };
    CHECK(fcntl(alias, F_SETLK, &gap) == 0); /* [10,15) and [25,30) remain */
    CHECK(lock(fd, F_SETLK, F_RDLCK, high, 0) == 0);
    query(alias, 11, 0, F_UNLCK, 0, 0); /* no conflict with ourselves */

    int ready[2], go[2];
    CHECK(pipe(ready) == 0 && pipe(go) == 0);
    pid_t parent = getpid(), child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(ready[0]);
        close(go[1]);
        /* The open description is inherited, the parent's locks are not. */
        query(fd, 11, parent, F_WRLCK, 10, 5);
        query(fd, 26, parent, F_WRLCK, 25, 5);
        query(fd, high + 512, parent, F_RDLCK, high, 0);
        CHECK(lock(fd, F_SETLK, F_WRLCK, 15, 10) == 0);
        CHECK(lock(fd, F_SETLK, F_WRLCK, high, 1) == -1 && errno == EAGAIN);
        CHECK(lock(fd, F_SETLK, F_RDLCK, high, 512) == 0);
        CHECK(lock(fd, F_SETLK, F_RDLCK, 11, 1) == -1 && errno == EAGAIN);
        CHECK(write(ready[1], "R", 1) == 1);
        CHECK(lock(fd, F_SETLKW, F_WRLCK, 11, 1) == 0);
        CHECK(write(ready[1], "W", 1) == 1);
        receive(go[0], 'X');
        _exit(0); /* release all child locks while the parent keeps fd open */
    }
    close(ready[1]);
    close(go[0]);
    receive(ready[0], 'R');
    query(fd, 17, child, F_WRLCK, 15, 10);
    CHECK(close(alias) == 0); /* releases all our locks on this inode */
    receive(ready[0], 'W');
    query(fd, 11, child, F_WRLCK, 11, 1);
    query(fd, 26, 0, F_UNLCK, 0, 0);
    CHECK(write(go[1], "X", 1) == 1);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(lock(fd, F_SETLK, F_WRLCK, 0, 0) == 0);
    CHECK(close(fd) == 0);
    CHECK(unlink(name) == 0);
    puts("locktest OK");
    return 0;
}
