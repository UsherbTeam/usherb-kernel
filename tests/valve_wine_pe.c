/* SPDX-License-Identifier: GPL-2.0-only */
/* Bounded guest runs of two fixed original Windows console executables.
 * A version string, a launched loader or a running server cannot pass it. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

#define LOADER "/usr/lib/wine/x86_64-unix/wine"
/* Wine's documented Unix device path. This guest confines user symlinks,
 * so an absolute Unix argv[1] cannot be resolved through a Z: drive. */
#define PROGRAMS "\\\\?\\unix\\usr\\lib\\wine\\x86_64-windows\\"
#define HELLO PROGRAMS "hello.exe"
#define GAME PROGRAMS "beacon.exe"

/* The detached Wine server can remove its socket before ld.so writes
 * its final trace. Reap only descendants of this single-use launcher,
 * so their diagnostics finish before Bash displays its next prompt. */
static int wait_helpers(void)
{
    for (int tick = 0; tick < 300; ++tick) {
        pid_t pid = waitpid(-1, NULL, WNOHANG);
        if (pid < 0 && errno == ECHILD) return 0;
        if (pid < 0 && errno != EINTR) return -1;
        if (!pid) usleep(20000);
    }
    errno = ETIMEDOUT;
    return -1;
}

static void cleanup(const char *prefix)
{
    /* A freshly started Wine server may still be saving its registry.
     * Never delete any prefix while its server socket is still present. */
    struct stat st;
    char socket[104];
    if (lstat(prefix, &st) || !S_ISDIR(st.st_mode) || st.st_uid != DESKTOP_UID) return;
    snprintf(socket, sizeof socket, DESKTOP_TMP "/.wine-1000/server-%llx-%llx/socket",
             (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
    int i;
    for (i = 0; i < 250; ++i) {
        if (lstat(socket, &st) && errno == ENOENT) break;
        usleep(20000);
    }
    if (i == 250) {
        fprintf(stderr, "Wine server busy, retained test prefix %s\n", prefix);
        return;
    }
    /* A Wine prefix can contain symlinks back to the filesystem root.
     * Remove only files we know, never traverse links or recurse. */
    int base = open(prefix, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (base == -1) return;
    int devices = openat(base, "dosdevices", O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (devices != -1) {
        unlinkat(devices, "c:", 0);
        unlinkat(devices, "z:", 0);
        close(devices);
    }
    unlinkat(base, "dosdevices", AT_REMOVEDIR);
    int drive = openat(base, "drive_c", O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (drive != -1) {
        int windows = openat(drive, "windows", O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (windows != -1) {
            unlinkat(windows, "system32", AT_REMOVEDIR);
            close(windows);
        }
        unlinkat(drive, "windows", AT_REMOVEDIR);
        close(drive);
    }
    unlinkat(base, "drive_c", AT_REMOVEDIR);
    unlinkat(base, "system.reg", 0);
    unlinkat(base, "user.reg", 0);
    unlinkat(base, "userdef.reg", 0);
    unlinkat(base, "input", 0);
    unlinkat(base, "output", 0);
    close(base);
    /* The daemon removes its socket just before releasing the process
     * cwd. A directory can remain busy for that last scheduling slice. */
    for (i = 0; i < 100; ++i) {
        if (!rmdir(prefix) || errno == ENOENT) return;
        if (errno != EBUSY) break;
        usleep(20000);
    }
    fprintf(stderr, "Wine PE retained test prefix %s\n", prefix);
}

/* An authenticated console may talk to the game, but no console descriptor
 * can survive the child's irreversible transition to desktop isolation.
 * Reopen only our 0600 FIFOs inside a fresh, private test directory. */
static int channel(const char *path, int access)
{
    struct stat st;
    if (access == O_RDWR && mkfifo(path, 0600)) return -1;
    int fd = open(path, access | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    if (fstat(fd, &st) || !S_ISFIFO(st.st_mode) || st.st_uid != DESKTOP_UID ||
        (st.st_mode & 0077) || (access != O_RDWR && fcntl(fd, F_SETFL, 0))) {
        close(fd);
        return -1;
    }
    return fd;
}

static void display(const char *data, size_t n)
{
    /* Keep escape sequences out of the parent console. */
    for (size_t i = 0; i < n; ++i)
        if (data[i] == '\n' || (data[i] >= ' ' && data[i] <= '~')) putchar(data[i]);
    fflush(stdout);
}

int main(int argc, char **args)
{
    int trace = argc == 2 && !strcmp(args[1], "--trace");
    int proton = argc == 2 && !strcmp(args[1], "--proton");
    int play = proton || (argc == 2 && !strcmp(args[1], "--play"));
    int test = argc == 2 && !strcmp(args[1], "--game-test");
    int game = play || test;
    if (argc != 1 && !trace && !game) {
        fputs("usage: winepetest [--trace | --play | --proton | --game-test]\n", stderr);
        return 2;
    }
    char scratch[] = DESKTOP_TMP "/wine-pe-XXXXXX";
    char prefix[sizeof scratch + 4];
    char variable[sizeof prefix + sizeof "WINEPREFIX="];
    char inpath[sizeof prefix + 8], outpath[sizeof prefix + 8];
    int input = -1, output[2] = {-1, -1}, status = 0, rc = 1;
    struct stat st;
    umask(0077);
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID) return 1;
    int console = syscall(USHERB_PRIVATE_TMP) != 0;
    if (console && (errno != EPERM || !play || !isatty(STDIN_FILENO))) return 1;
    if (play && !console) {
        fputs("Start the game directly from your user console.\n", stderr);
        return 1;
    }
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)) {
        perror("Wine PE subreaper");
        return 1;
    }
    if (!mkdtemp(scratch)) return 1;
    snprintf(prefix, sizeof prefix, "%s%s", scratch, proton ? "/pfx" : "");
    if (proton && mkdir(prefix, 0700)) {
        rmdir(scratch);
        return 1;
    }
    if (lstat(prefix, &st) || !S_ISDIR(st.st_mode) || st.st_uid != DESKTOP_UID ||
        (st.st_mode & 0077)) goto done;
    if (game) {
        snprintf(inpath, sizeof inpath, "%s/input", prefix);
        snprintf(outpath, sizeof outpath, "%s/output", prefix);
        input = channel(inpath, O_RDWR);
        output[0] = channel(outpath, O_RDWR);
        if (input < 0 || output[0] < 0) {
            fputs("Wine PE game cannot create private channels\n", stderr);
            goto done;
        }
    } else if (pipe2(output, O_CLOEXEC)) goto done;
    snprintf(variable, sizeof variable, "WINEPREFIX=%s", prefix);
    pid_t parent = getpid(), child = fork();
    if (!child) {
        char *const env[] = {
            variable, "WINEARCH=win64", "HOME=" DESKTOP_HOME, "PATH=/usr/bin:/bin",
            /* The guest ships the en_US.utf8 locale generated by localedef. */
            "TMPDIR=" DESKTOP_TMP, "LC_ALL=en_US.UTF-8",
            trace ? "LD_DEBUG=files" : NULL,
            trace ? "WINEDEBUG=+process,+module" : NULL, NULL
        };
        char *const argv[] = {LOADER, game ? GAME : HELLO, NULL};
        if (console) {
            if (syscall(USHERB_ENTER_DESKTOP) || syscall(USHERB_PRIVATE_TMP)) _exit(125);
        } else {
            close(output[0]);
            if (game) close(input);
        }
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent ||
            setsid() < 0) _exit(125);
        if (game) {
            input = channel(inpath, O_RDONLY);
            output[1] = channel(outpath, O_WRONLY);
            if (input < 0 || output[1] < 0 || dup2(input, STDIN_FILENO) < 0) _exit(125);
            close(input);
        }
        if (dup2(output[1], STDOUT_FILENO) < 0) _exit(125);
        close(output[1]);
        /* Set up just C: before the server chooses its default drives. */
        if (chdir(prefix) || mkdir("dosdevices", 0700) ||
            symlink("../drive_c", "dosdevices/c:") ||
            mkdir("drive_c", 0700) || chdir("drive_c") ||
            mkdir("windows", 0700) || mkdir("windows/system32", 0700)) {
            perror("Wine PE prefix");
            _exit(125);
        }
        if (proton) {
            /* Only the fixed, local Beacon Run program is selectable. The
               unmodified Proton module sets up the existing prefix session. */
            char *const launcher[] = {
                "/usr/bin/python3.12", "-I", "-B", "-S",
                "/usr/share/usherb/proton_check.py", "--beacon-child", NULL
            };
            execve(launcher[0], launcher, env);
            perror(launcher[0]);
        } else {
            execve(LOADER, argv, env);
            perror(LOADER);
        }
        _exit(126);
    }
    if (!game) close(output[1]);
    if (child < 0) goto done;
    if (game) signal(SIGPIPE, SIG_IGN);
    fprintf(stderr, "Valve Wine starting %s\n", game ? "Beacon Run PE64" : "original PE64 console test");
    char data[4096] = {0};
    static const char moves[] = "LSRRS";
    unsigned sent = 0;
    size_t n = 0, answered = 0;
    int flags = fcntl(output[0], F_GETFL);
    int reading = flags >= 0 && !fcntl(output[0], F_SETFL, flags | O_NONBLOCK);
    int tick_limit = play ? 7200 : 1800;
    for (int i = 0; reading && i < tick_limit; ++i) {
        pid_t w = waitpid(child, &status, WNOHANG);
        if (w == child || (w < 0 && errno != EINTR)) child = -1;
        if (w < 0 && errno != EINTR) break;
        size_t previous = n;
        while (n < sizeof data - 1) {
            ssize_t got = read(output[0], data + n, sizeof data - 1 - n);
            if (got <= 0) break;
            n += got;
        }
        if (play && n != previous) display(data + previous, n - previous);
        if (n == sizeof data - 1) break;
        if (w == 0 && game && n != answered && n >= 7 && !memcmp(data + n - 7, "Move > ", 7)) {
            if (test) {
                /* Exercise ReadFile one turn at a time, never feed commands
                 * to an uninitialized loader or to the guest shell. */
                if (sent >= sizeof moves - 1 || write(input, moves + sent, 1) != 1) break;
                ++sent;
                answered = n;
            } else {
                struct pollfd tty = {STDIN_FILENO, POLLIN, 0};
                if (poll(&tty, 1, 0) == 1) {
                    char line[64];
                    ssize_t count = read(STDIN_FILENO, line, sizeof line);
                    if (count < 1) break;
                    for (ssize_t j = 0; j < count; ++j) {
                        if (line[j] == '\r' || line[j] == '\n') continue;
                        if (line[j] == ' ') continue;
                        if (write(input, line + j, 1) != 1) reading = 0;
                        answered = n;
                        break;
                    }
                }
            }
        }
        if (w > 0) {
            static const char expected[] = "Hello from Usherb PE64\r\n";
            static const char win[] = "BEACON RUN WIN 3/3\r\n";
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            if (test && code == 74 && sent == 5 &&
                strstr(data, "Gate 1/5    Beacons 0/3") &&
                strstr(data, "Gate 5/5    Beacons 2/3") &&
                n >= sizeof win - 1 && !memcmp(data + n - (sizeof win - 1), win, sizeof win - 1)) {
                fwrite(data, 1, n, stdout);
                puts("Valve Wine PE game OK");
                rc = 0;
            } else if (play && code >= 74 && code <= 77) {
                rc = 0;
            } else if (!game && code == 73 &&
                n == sizeof expected - 1 && !memcmp(data, expected, n)) {
                fwrite(data, 1, n, stdout);
                puts("Valve Wine PE console OK");
                rc = 0;
            } else fprintf(stderr, "Wine PE incomplete: wait status %d, %zu bytes\n", status, n);
            break;
        }
        usleep(25000);
    }
    if (child > 1) {
        fprintf(stderr, "Wine PE input, output or time limit reached\n");
        kill(-child, SIGKILL);
        kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    }
done:
    if (input >= 0) close(input);
    if (output[0] >= 0) close(output[0]);
    if (wait_helpers()) {
        perror("Wine PE descendants still running, retaining prefix");
        return 1;
    }
    cleanup(prefix);
    if (proton && lstat(prefix, &st) < 0 && errno == ENOENT) {
        int base = open(scratch, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (base >= 0) {
            unlinkat(base, "pfx.lock", 0);
            close(base);
        }
        if (rmdir(scratch) && errno != ENOENT) {
            perror("Proton test directory cleanup");
            return 1;
        }
    }
    return rc;
}
