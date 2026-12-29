/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional diagnostic only. This static front end accepts no filenames.
 * Start Python only after losing access to the Steam and desktop profiles. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"

/* Drive the installed static compatibility tool through the two directional
 * anonymous pipes permitted by the kernel's Steam -> GAME handoff. Its own
 * child reaper, game filter and SHA-256 checks stay in the launch path. */
static int beacon_test(void)
{
    static const char moves[] = "LSRRS";
    static const char prompt[] = "Move > ";
    static const char *const gates[] = {
        "Gate 1/5    Beacons 0/3\r\n",
        "Gate 2/5    Beacons 1/3\r\n",
        "Gate 3/5    Beacons 1/3\r\n",
        "Gate 4/5    Beacons 2/3\r\n",
        "Gate 5/5    Beacons 2/3\r\n"
    };
    static const char finish[] = "Beacon collected!\r\nBEACON RUN WIN 3/3\r\n";
    int input[2], output[2];
    if (pipe2(input, O_CLOEXEC) || pipe2(output, O_CLOEXEC)) return 1;
    pid_t parent = getpid(), child = fork();
    if (child < 0) return 1;
    if (!child) {
        char *const args[] = {
            "/usr/lib/usherb/steam-pe64/proton", "--isolated-game", "--session-beacon", NULL
        };
        char *const env[] = { NULL };
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent ||
            setsid() < 0 || dup2(input[0], STDIN_FILENO) < 0 ||
            dup2(output[1], STDOUT_FILENO) < 0) _exit(125);
        execve(args[0], args, env);
        _exit(126);
    }
    close(input[0]);
    close(output[1]);
    signal(SIGPIPE, SIG_IGN);
    char data[2048] = {0};
    size_t used = 0, answered = 0, turn = 0;
    int status = 0, code = -1;
    int flags = fcntl(output[0], F_GETFL);
    int reading = flags >= 0 && !fcntl(output[0], F_SETFL, flags | O_NONBLOCK);
    for (unsigned tick = 0; reading && tick < 10000; ++tick) {
        pid_t ended = waitpid(child, &status, WNOHANG);
        if (ended < 0 && errno == EINTR) continue;
        if (ended < 0) {
            child = -1;
            break;
        }
        if (ended == child) {
            child = -1;
            if (WIFEXITED(status)) code = WEXITSTATUS(status);
        }
        while (used < sizeof data - 1) {
            ssize_t n = read(output[0], data + used, sizeof data - 1 - used);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno != EAGAIN) reading = 0;
            if (n <= 0) break;
            used += (size_t)n;
        }
        if (!reading || used == sizeof data - 1 || memchr(data, 0, used)) break;
        if (ended) {
            if (code == 74 && turn == sizeof moves - 1 &&
                used - answered == sizeof finish - 1 &&
                !memcmp(data + answered, finish, sizeof finish - 1)) {
                close(input[1]);
                close(output[0]);
                fwrite(data, 1, used, stdout);
                puts("Valve Proton Session.run Beacon Run five moves exit 74 OK");
                return 0;
            }
            break;
        }
        /* Require the next board and its score before sending each move.
         * Never preload a successful command sequence into a shell or Wine. */
        const char *chunk = data + answered;
        const char *request = strstr(chunk, prompt);
        if (request) {
            const char *expected = !turn ? "BEACON RUN   /   Usherb PE64\r\n" :
                                   turn % 2 ? "Beacon collected!\r\n" : "Clear.\r\n";
            if (turn >= sizeof moves - 1 || request + sizeof prompt - 1 != data + used ||
                strncmp(chunk, expected, strlen(expected)) || !strstr(chunk, gates[turn]) ||
                write(input[1], moves + turn, 1) != 1) break;
            ++turn;
            answered = used;
        }
        usleep(25000);
    }
    close(input[1]);
    close(output[0]);
    if (child > 1) {
        kill(-child, SIGKILL);
        kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    }
    fprintf(stderr, "Beacon Run incomplete, status %d, moves %zu, bytes %zu\n", code, turn, used);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "--preloader") && strcmp(argv[1], "--prefix") &&
                      strcmp(argv[1], "--helper") && strcmp(argv[1], "--beacon"))) {
        fputs("usage: wineboottest --preloader | --prefix | --helper | --beacon\n", stderr);
        return 2;
    }
    if (getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID ||
        syscall(USHERB_IS_STEAM) != 1 || syscall(USHERB_PRIVATE_TMP)) return 1;
    if (!strcmp(argv[1], "--beacon")) return beacon_test();
    if (syscall(USHERB_ENTER_GAME) || syscall(USHERB_IS_GAME) != 1 ||
        syscall(USHERB_IS_STEAM) != 0 || syscall(USHERB_PRIVATE_TMP)) return 1;
    struct stat st;
    if (!stat(STEAM_HOME, &st) || errno != EACCES ||
        !stat(DESKTOP_HOME, &st) || errno != EACCES) return 1;
    umask(0077);
    if (chdir(GAME_TMP) || prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)) return 1;
    char *const env[] = {
        "HOME=" GAME_HOME, "TMPDIR=" GAME_TMP, "PATH=/usr/bin:/bin",
        "LC_ALL=en_US.UTF-8", "HOST_LC_ALL=en_US.UTF-8", NULL
    };
    char *const args[] = {
        "/usr/bin/python3.12", "-I", "-B", "-S",
        "/usr/lib/usherb/wineboot/test.py", argv[1], NULL
    };
    execve(args[0], args, env);
    perror("wineboottest");
    return 1;
}
