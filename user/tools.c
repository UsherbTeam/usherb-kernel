/* SPDX-License-Identifier: GPL-2.0-only */
/* A small multi-call program. Runs in user mode with the same syscall ABI
 * that Bash uses, without a C library. */
#include <stddef.h>
#include <stdint.h>

static long call(long n, long a, long b, long c)
{
    long ret;
    __asm__ volatile ("syscall" : "=a"(ret)
                      : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "rcx", "r11", "cc", "memory");
    return ret;
}

static int equal(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static int send(int fd, const char *str)
{
    long n = 0;
    while (str[n]) ++n;
    return call(1, fd, (long)str, n) == n ? 0 : 1;
}

static int error(const char *cmd, const char *path)
{
    send(2, cmd);
    send(2, ": cannot access ");
    send(2, path);
    send(2, "\n");
    return 1;
}

static int list(const char *dir)
{
    long fd = call(2, (long)dir, 0200000, 0); /* O_DIRECTORY */
    if (fd < 0) return error("ls", dir);
    unsigned char buf[1024];
    int failed = 0;
    for (;;) {
        long n = call(217, fd, (long)buf, sizeof buf); /* getdents64 */
        if (n <= 0) {
            if (n < 0) failed = error("ls", dir);
            break;
        }
        for (long i = 0; i < n; ) {
            if (n - i < 20) { failed = 1; break; }
            unsigned size = buf[i + 16] | (buf[i + 17] << 8);
            if (size < 20 || size > n - i) { failed = 1; break; }
            char *name = (char *)buf + i + 19;
            if (*name != '.') {
                failed |= send(1, name);
                failed |= send(1, buf[i + 18] == 4 ? "/\n" : "\n");
            }
            i += size;
        }
        if (failed) break;
    }
    call(3, fd, 0, 0);
    return failed;
}

static int cat(const char *path)
{
    long fd = call(2, (long)path, 0, 0);
    if (fd < 0) return error("cat", path);
    char buf[1024];
    int failed = 0;
    for (;;) {
        long n = call(0, fd, (long)buf, sizeof buf);
        if (!n) break;
        if (n < 0 || call(1, 1, (long)buf, n) != n) {
            failed = error("cat", path);
            break;
        }
    }
    call(3, fd, 0, 0);
    return failed;
}

static int utility(int argc, char **argv)
{
    const char *cmd = argv[0];
    if (equal(cmd, "uname"))
        return send(1, argc > 1 ? "Usherb usherb 0.2 x86_64\n" : "Usherb\n");
    if (equal(cmd, "clear")) return send(1, "\033[2J\033[H");
    if (equal(cmd, "reboot") || equal(cmd, "halt"))
        return call(169, 0xfee1dead, 672274793,
                    equal(cmd, "halt") ? 0xcdef0123 : 0x01234567) < 0;
    if (equal(cmd, "ls")) return list(argc > 1 ? argv[1] : ".");
    if (argc < 2) { send(2, "A path is required.\n"); return 2; }
    if (equal(cmd, "write")) {
        if (argc < 3) { send(2, "Usage: write FILE TEXT\n"); return 2; }
        long fd = call(2, (long)argv[1], 01101, 0644);
        if (fd < 0) return error(cmd, argv[1]);
        int status = 0;
        for (int i = 2; i < argc; ++i) {
            if (i > 2) status |= send(fd, " ");
            status |= send(fd, argv[i]);
        }
        status |= send(fd, "\n");
        call(3, fd, 0, 0);
        return status;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        long path = (long)argv[i], rc;
        if (equal(cmd, "cat")) { status |= cat(argv[i]); continue; }
        if (equal(cmd, "mkdir")) rc = call(83, path, 0755, 0);
        else if (equal(cmd, "rm")) rc = call(87, path, 0, 0);
        else if (equal(cmd, "touch")) {
            rc = call(2, path, 0101, 0644);
            if (rc >= 0) rc = call(3, rc, 0, 0);
        } else return 127;
        if (rc < 0) status = error(cmd, argv[i]);
    }
    return status;
}

__attribute__((section(".entry"), noreturn))
void tools_start(int argc, char **argv)
{
    call(60, utility(argc, argv), 0, 0);
    __builtin_unreachable();
}
