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
    int from_stdin = equal(path, "-");
    long fd = from_stdin ? 0 : call(2, (long)path, 0, 0);
    if (fd < 0) return error("cat", path);
    char buf[1024];
    int failed = 0;
    for (;;) {
        long n = call(0, fd, (long)buf, sizeof buf);
        if (!n) break;
        if (n < 0) { failed = error("cat", path); break; }
        for (long offset = 0; offset < n; ) {
            long wrote = call(1, 1, (long)(buf + offset), n - offset);
            if (wrote <= 0) { failed = error("cat", "stdout"); break; }
            offset += wrote;
        }
        if (failed) break;
    }
    if (!from_stdin) call(3, fd, 0, 0);
    return failed;
}

/* Record requests on the guest data disk. Only the explicit host sync command
 * performs downloads. No shell text from the guest is run by the host. */
static int package(int argc, char **argv)
{
    static const char request[] = "/etc/usherb.request";
    if (argc == 2 && equal(argv[1], "list")) return cat("/etc/usherb.packages");
    if (argc == 2 && equal(argv[1], "pending")) return cat(request);
    if (argc == 2 && equal(argv[1], "clear")) {
        long fd = call(2, (long)request, 01101, 0644);
        if (fd < 0) return error("pkg", request);
        call(3, fd, 0, 0);
        return 0;
    }
    if (argc != 4 || !equal(argv[1], "add") ||
        (!equal(argv[2], "apt") && !equal(argv[2], "pacman"))) {
        send(2, "Usage: pkg list | pending | clear | add apt NAME | add pacman NAME\n");
        return 2;
    }
    char record[80];
    unsigned n = 0;
    for (const char *s = argv[2]; *s; ++s) record[n++] = *s;
    record[n++] = ' ';
    const char *name = argv[3];
    for (unsigned i = 0; ; ++i) {
        char c = name[i];
        if (!c && i) break;
        if (i >= 63 || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        (i && (c == '.' || c == '-' || c == '+' || c == '_')))) {
            send(2, "pkg: invalid package name\n");
            return 2;
        }
        record[n++] = c;
    }
    record[n++] = '\n';
    long fd = call(2, (long)request, 02101, 0644); /* append */
    if (fd < 0) return error("pkg", request);
    long result = call(1, fd, (long)record, n);
    call(3, fd, 0, 0);
    if (result != (long)n) return error("pkg", request);
    return send(1, "Queued. Stop the VM, then run sh run.sh --sync on the host.\n");
}

static int utility(int argc, char **argv)
{
    const char *cmd = argv[0];
    if (equal(cmd, "pkg")) return package(argc, argv);
    if (equal(cmd, "uname")) {
        if (argc == 1 || (argc == 2 && equal(argv[1], "-s"))) return send(1, "Usherb\n");
        if (argc == 2 && equal(argv[1], "-m")) return send(1, "x86_64\n");
        if (argc == 2 && equal(argv[1], "-r")) return send(1, "0.3\n");
        if (argc == 2 && equal(argv[1], "-a")) return send(1, "Usherb usherb 0.3 x86_64\n");
        send(2, "Usage: uname [-s|-m|-r|-a]\n");
        return 2;
    }
    if (equal(cmd, "cat") && argc == 1) return cat("-");
    if (equal(cmd, "clear")) return send(1, "\033[2J\033[H");
    if (equal(cmd, "reboot") || equal(cmd, "halt"))
        return call(169, 0xfee1dead, 672274793,
                    equal(cmd, "halt") ? 0xcdef0123 : 0x01234567) < 0;
    if (equal(cmd, "ls")) return list(argc > 1 ? argv[1] : ".");
    if (argc < 2) { send(2, "A path is required.\n"); return 2; }
    if (equal(cmd, "write")) {
        if (argc < 3) { send(2, "Usage: write FILE TEXT\n"); return 2; }
        /* Check the whole line before truncating a pre-existing file. */
        char line[1024];
        size_t used = 0;
        for (int i = 2; i < argc; ++i) {
            if (i > 2) {
                if (used == sizeof line - 1) return error(cmd, "line too long");
                line[used++] = ' ';
            }
            for (const char *s = argv[i]; *s; ++s) {
                if (used == sizeof line - 1) return error(cmd, "line too long");
                line[used++] = *s;
            }
        }
        line[used++] = '\n';
        long fd = call(2, (long)argv[1], 01101, 0644);
        if (fd < 0) return error(cmd, argv[1]);
        long wrote = call(1, fd, (long)line, used);
        call(3, fd, 0, 0);
        return wrote == (long)used ? 0 : error(cmd, argv[1]);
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
