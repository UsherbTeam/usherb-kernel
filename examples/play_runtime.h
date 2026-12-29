/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional local Steam Linux Runtime copy. Only a trusted, explicitly
 * approved console session can start either unprivileged side. */
#ifndef USHERB_PLAY_RUNTIME_H
#define USHERB_PLAY_RUNTIME_H
#include "session_filter.h"

#define PLAY_STAGE_SCRIPT "/usr/share/usherb/slr4_prepare.py"

static void runtime_child(pid_t parent, unsigned app, int operation, int fd)
{
    int send = operation == USHERB_STAGE_SEND;
    if (syscall(USHERB_RUNTIME_STAGE, (unsigned long)app, (unsigned long)operation,
                (unsigned long)fd) || syscall(USHERB_PRIVATE_TMP) ||
        prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != parent ||
        getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID ||
        getgid() != DESKTOP_UID || getegid() != DESKTOP_UID ||
        syscall(USHERB_IS_STEAM) != send || syscall(USHERB_IS_GAME) != !send ||
        session_filter()) {
        fputs("Runtime setup unavailable. Approve this AppID and close Steam and games first.\n", stderr);
        _exit(126);
    }
    umask(0077);
    char *args[] = {"/usr/bin/python3.12", "-I", "-B", "-S", PLAY_STAGE_SCRIPT,
                    send ? "--send" : operation == USHERB_STAGE_RECEIVE ? "--receive" : "--check", NULL};
    char *env[] = {send ? "HOME=" STEAM_HOME : "HOME=" GAME_HOME,
                   send ? "TMPDIR=" STEAM_TMP : "TMPDIR=" GAME_TMP,
                   "PATH=/usr/bin:/bin", "LC_ALL=C.UTF-8", NULL};
    execve(args[0], args, env);
    _exit(126);
}

static int runtime_command(unsigned app, int check)
{
    if (access(PLAY_STAGE_SCRIPT, R_OK)) {
        fputs("This image has no local runtime preparation tool.\n", stderr);
        return 126;
    }
    int channel[2] = {0, 0};
    if (!check && (pipe2(channel, O_CLOEXEC) || channel[0] < 3 || channel[1] < 3))
        return 126;
    pid_t parent = getpid(), receiver = fork();
    if (!receiver)
        runtime_child(parent, app, check ? USHERB_STAGE_CHECK : USHERB_STAGE_RECEIVE, channel[0]);
    if (check) return receiver > 0 ? play_collect(receiver, 0) : 126;
    pid_t sender = receiver > 0 ? fork() : -1;
    if (!sender)
        runtime_child(parent, app, USHERB_STAGE_SEND, channel[1]);
    close(channel[0]);
    close(channel[1]);
    if (receiver < 0) return 126;
    if (sender < 0) {
        kill(receiver, SIGKILL);
        play_collect(receiver, 0);
        return 126;
    }
    int status = play_collect(receiver, 0);
    if (status) kill(sender, SIGKILL);
    int sent = play_collect(sender, 0);
    if (status) return status;
    if (sent) return 126;
    printf("Steam Linux Runtime 4 verified for AppID %u in offline game storage.\n", app);
    return 0;
}
#endif
