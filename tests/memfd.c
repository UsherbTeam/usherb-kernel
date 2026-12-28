/* SPDX-License-Identifier: GPL-2.0-only */
/* Gecko exports a read-only memfd by reopening the proc descriptor link. */
#define _GNU_SOURCE
#include <cpuid.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL 8u
#endif
#ifndef MFD_EXEC
#define MFD_EXEC 16u
#endif
#ifndef F_SEAL_EXEC
#define F_SEAL_EXEC 32
#endif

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

static void noexec(void)
{
    unsigned a, b, c, d;
    int nx = __get_cpuid(0x80000001u, &a, &b, &c, &d) && (d & (1u << 20));
    int fd = memfd_create("noexec", MFD_NOEXEC_SEAL | MFD_CLOEXEC);
    if (!nx) {
        CHECK(fd == -1 && errno == EINVAL);
        return;
    }
    CHECK(fd >= 0);
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(fcntl(fd, F_GET_SEALS) == F_SEAL_EXEC);
    CHECK(ftruncate(fd, PAGE) == 0);
    CHECK(write(fd, text, sizeof text) == (ssize_t)sizeof text);
    struct stat s;
    CHECK(fstat(fd, &s) == 0 && S_ISREG(s.st_mode) && !(s.st_mode & 0111));
    CHECK(fchmod(fd, 0777) == -1);
    int alias = dup(fd);
    CHECK(alias >= 0);
    int ro = reader(alias);
    CHECK(fcntl(alias, F_ADD_SEALS, F_SEAL_EXEC | F_SEAL_SHRINK) == 0);
    CHECK(close(alias) == 0 && close(fd) == 0);
    CHECK(fstat(ro, &s) == 0 && !(s.st_mode & 0111));
    CHECK(fcntl(ro, F_GET_SEALS) == (F_SEAL_EXEC | F_SEAL_SHRINK));
    int rx = PROT_READ | PROT_EXEC;
    CHECK(mmap(NULL, PAGE, rx, MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES);
    CHECK(mmap(NULL, PAGE, rx, MAP_PRIVATE, ro, 0) == MAP_FAILED && errno == EACCES);
    char *shared = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, ro, 0);
    CHECK(shared != MAP_FAILED);
    CHECK(mprotect(shared, PAGE, rx) == -1 && errno == EACCES);
    CHECK(munmap(shared, PAGE) == 0);
    char *copy = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, ro, 0);
    CHECK(copy != MAP_FAILED && !memcmp(copy, text, sizeof text));
    copy[0] = 'Z';
    CHECK(mmap(copy, PAGE, rx, MAP_PRIVATE | MAP_FIXED, ro, 0) == MAP_FAILED &&
          errno == EACCES && copy[0] == 'Z');
    CHECK(close(ro) == 0);
    fd = create(); /* Reuse the fd and object slot while the private copy lives. */
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_EXEC) == -1 && errno == EOPNOTSUPP);
    CHECK(fcntl(fd, F_GET_SEALS) == 0);
    CHECK(close(fd) == 0);
    CHECK(mprotect(copy, PAGE, PROT_NONE) == 0);
    CHECK(mprotect(copy, PAGE, PROT_READ) == 0);
    CHECK(mprotect(copy, PAGE, rx) == -1 && errno == EACCES);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0)
        _exit(mprotect(copy, PAGE, rx) == -1 && errno == EACCES ? 0 : 1);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(copy[0] == 'Z');
    /* A new, unrelated anonymous mapping must start with fresh metadata. */
    CHECK(mmap(copy, PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
               -1, 0) == copy);
    CHECK(copy[0] == 0 && mprotect(copy, PAGE, rx) == 0);
    CHECK(munmap(copy, PAGE) == 0);

    fd = memfd_create("mozilla-ipc-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && fcntl(fd, F_GET_SEALS) == F_SEAL_EXEC);
    CHECK(close(fd) == 0);
}

/* Valve Wine creates its shared-data section using MFD_EXEC. The mapping
 * itself has data permissions, and the receiving process gets an fd via
 * SCM_RIGHTS. Neither operation grants permission to run an unsealed fd. */
static void explicit_exec(void)
{
    CHECK(memfd_create("conflict", MFD_EXEC | MFD_NOEXEC_SEAL) == -1 && errno == EINVAL);
    CHECK(memfd_create("unknown", MFD_EXEC | 0x20u) == -1 && errno == EINVAL);
    int fd = memfd_create("wine-mapping", MFD_EXEC);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st) && (st.st_mode & 0111) == 0111);
    CHECK(fcntl(fd, F_GETFD) == 0 && fcntl(fd, F_GET_SEALS) == F_SEAL_SEAL);
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_GROW) == -1 && errno == EPERM);
    CHECK(!ftruncate(fd, PAGE));
    char *write_view = mmap(NULL, PAGE, PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(write_view != MAP_FAILED);
    fd = pass(fd);
    char *read_view = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(read_view != MAP_FAILED);
    memcpy(write_view, text, sizeof text);
    CHECK(!memcmp(read_view, text, sizeof text));
    CHECK(mmap(NULL, PAGE, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0) == MAP_FAILED &&
          errno == EACCES);
    char *const args[] = {"test", NULL};
    char *const env[] = {NULL};
    CHECK(execveat(fd, "", args, env, AT_EMPTY_PATH) == -1 &&
          (errno == EACCES || errno == EPERM));
    CHECK(!munmap(read_view, PAGE) && !munmap(write_view, PAGE) && !close(fd));
    fd = memfd_create("sealable", MFD_EXEC | MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && !fcntl(fd, F_GET_SEALS));
    CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) && !close(fd));
}

int main(void)
{
    noexec();
    explicit_exec();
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

    /* Firefox freezes the buffer after populating its first view. */
    rw = create();
    int dupfd = dup(rw);
    CHECK(dupfd >= 0);
    char *early = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
    CHECK(early != MAP_FAILED);
    int frozen = F_SEAL_SEAL | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE;
    CHECK(fcntl(rw, F_ADD_SEALS, frozen) == 0 && fcntl(dupfd, F_GET_SEALS) == frozen);
    CHECK(pwrite(dupfd, "x", 1, 0) == -1 && errno == EPERM);
    CHECK(mmap(NULL, PAGE, PROT_WRITE, MAP_SHARED, dupfd, 0) == MAP_FAILED && errno == EPERM);
    char *late = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, dupfd, 0);
    CHECK(late != MAP_FAILED);
    CHECK(mprotect(late, PAGE, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    CHECK(mprotect(early, PAGE, PROT_READ) == 0);
    CHECK(mprotect(early, PAGE, PROT_READ | PROT_WRITE) == 0);
    early[23] = 'Z';
    CHECK(late[23] == 'Z');
    CHECK(!munmap(early, PAGE) && !munmap(late, PAGE));
    CHECK(!close(dupfd) && !close(rw));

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
