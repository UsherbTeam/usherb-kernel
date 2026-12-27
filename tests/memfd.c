/* SPDX-License-Identifier: GPL-2.0-only */
/* Gecko exports a read-only memfd by reopening the proc descriptor link. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "memfdtest FAIL line %d: %s (errno %d)\n", \
                __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

enum { PAGE = 4096 };
static const char text[] = "shared data";

static int create(void)
{
    int fd = memfd_create("test", MFD_ALLOW_SEALING);
    CHECK(fd >= 0);
    CHECK(ftruncate(fd, PAGE) == 0);
    return fd;
}

static int reader(int fd)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    int ro = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(ro >= 0 && ro != fd);
    CHECK((fcntl(ro, F_GETFL) & O_ACCMODE) == O_RDONLY);
    CHECK(fcntl(ro, F_GETFD) == FD_CLOEXEC);
    CHECK(lseek(ro, 0, SEEK_CUR) == 0);
    return ro;
}

static void readonly(int fd)
{
    CHECK(write(fd, "x", 1) == -1 && errno == EBADF);
    CHECK(pwrite(fd, "x", 1, 0) == -1 && errno == EBADF);
    CHECK(ftruncate(fd, 0) == -1 && errno == EINVAL);
    CHECK(fallocate(fd, 0, 0, PAGE) == -1 && errno == EBADF);
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_GROW) == -1 && errno == EPERM);
    CHECK(fcntl(fd, F_GET_SEALS) == 0);
    CHECK(mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED
          && errno == EACCES);
    char path[64];
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    CHECK(open(path, O_RDWR) == -1 && errno == EACCES);
}

/* Leave only an in-flight SCM_RIGHTS reference and allocate a different
   object before the receiving descriptor has been installed. */
static int pass(int fd)
{
    int sock[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sock) == 0);
    char byte = 'm';
    struct iovec vec = { &byte, 1 };
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } buf = {0};
    struct msghdr msg = { .msg_iov = &vec, .msg_iovlen = 1,
                          .msg_control = buf.data, .msg_controllen = sizeof buf.data };
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_len = CMSG_LEN(sizeof fd);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    CHECK(sendmsg(sock[0], &msg, 0) == 1);
    CHECK(close(fd) == 0);
    int other = create();
    CHECK(write(other, "other", 5) == 5);
    memset(&buf, 0, sizeof buf);
    CHECK(recvmsg(sock[1], &msg, MSG_CMSG_CLOEXEC) == 1);
    c = CMSG_FIRSTHDR(&msg);
    CHECK(c && c->cmsg_len == CMSG_LEN(sizeof fd) && c->cmsg_level == SOL_SOCKET &&
          c->cmsg_type == SCM_RIGHTS);
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(close(other) == 0);
    close(sock[0]);
    close(sock[1]);
    return fd;
}

int main(void)
{
    int rw = create();
    CHECK(write(rw, text, sizeof text) == (ssize_t)sizeof text);
    int ro = reader(rw);
    char byte;
    CHECK(read(ro, &byte, 1) == 1 && byte == text[0]);
    CHECK(lseek(rw, 0, SEEK_CUR) == (off_t)sizeof text);
    CHECK(fcntl(rw, F_GETFD) == 0);
    CHECK(fcntl(ro, F_SETFL, O_NONBLOCK) == 0);
    CHECK(!(fcntl(rw, F_GETFL) & O_NONBLOCK));
    readonly(ro);

    /* Unlike an independent reopen, dup shares the reader's offset. */
    int alias = dup(ro);
    CHECK(alias >= 0 && read(alias, &byte, 1) == 1 && byte == text[1]);
    CHECK(lseek(ro, 0, SEEK_CUR) == 2);
    CHECK(close(ro) == 0);
    CHECK(pwrite(rw, "!", 1, 100) == 1);
    CHECK(pread(alias, &byte, 1, 100) == 1 && byte == '!');
    struct stat s;
    CHECK(close(rw) == 0);
    int fd = pass(alias);
    CHECK(fstat(fd, &s) == 0 && S_ISREG(s.st_mode) && s.st_size == PAGE);
    CHECK(read(fd, &byte, 1) == 1 && byte == text[2]);
    readonly(fd);

    char *priv = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(priv != MAP_FAILED);
    priv[0] = 'X';
    CHECK(pread(fd, &byte, 1, 0) == 1 && byte == text[0]);
    CHECK(munmap(priv, PAGE) == 0);

    char *map = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    CHECK(close(fd) == 0);
    int other = create();
    CHECK(mprotect(map, PAGE, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    CHECK(memcmp(map, text, sizeof text) == 0 && map[100] == '!');
    CHECK(munmap(map, PAGE) == 0);
    CHECK(close(other) == 0);

    /* More cycles than the object pool to catch leaked reopen references. */
    for (unsigned i = 0; i < 512; ++i) {
        rw = create();
        ro = reader(rw);
        CHECK(close(ro) == 0);
        CHECK(ftruncate(rw, 0) == 0);
        CHECK(close(rw) == 0);
    }
    puts("memfdtest OK");
    return 0;
}
