// SPDX-License-Identifier: GPL-2.0-only
// Exercise Konsole's actual KF5/Qt5 PTY launch path without a graphical shell.
#include <termios.h>
#include <KPtyDevice>
#include <KPtyProcess>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QThread>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
class Probe final : public KPtyProcess {
public:
    // The slave replaces stdout and stderr. Keep a separate diagnostic FD
    // through setup, but close it automatically at the real exec boundary.
    const int diagnostic = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);

protected:
    void setupChildProcess() override
    {
        mark("kpty child: entering KF5 setup\n");
        KPtyProcess::setupChildProcess();
        mark("kpty child: KF5 setup returned\n");
        if (tcgetpgrp(0) != getpid() || !isatty(1) || !isatty(2))
            mark("kpty child: wrong foreground group or missing tty\n");

        // Match Konsole::Pty::setupChildProcess on Qt 5.
        struct sigaction action{};
        action.sa_handler = SIG_DFL;
        sigemptyset(&action.sa_mask);
        for (int n = 1; n < NSIG; ++n)
            sigaction(n, &action, nullptr);
        mark("kpty child: returning to Qt exec\n");
    }

private:
    template<size_t N> void mark(const char (&s)[N])
    {
        const auto written = ::write(diagnostic, s, N - 1);
        (void)written;
    }
};

[[noreturn]] void fail(const char *where, Probe &proc)
{
    const int saved = errno;
    std::fprintf(stderr, "kptytest FAIL: %s, state=%d pid=%lld error=%d (%s), errno=%d\n",
                 where, int(proc.state()), static_cast<long long>(proc.processId()),
                 int(proc.error()), qPrintable(proc.errorString()), saved);
    if (proc.processId() > 0) proc.kill();
    // In particular, do not mask a failed startup with an unbounded
    // QProcess destructor waiting for the same child a second time.
    _exit(1);
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const bool utmp = argc == 1;
    if (!utmp && (argc != 2 || std::strcmp(argv[1], "--no-utmp"))) return 2;

    // As in the KDE application, another Qt thread exists at fork.
    QThread worker;
    worker.start();
    Probe proc;
    auto *pty = proc.pty();
    std::fprintf(stderr, "kpty: utmp=%d master=%d slave=%d\n",
                 int(utmp), pty->masterFd(), pty->slaveFd());
    if (proc.diagnostic < 0 || !pty->isOpen() || pty->slaveFd() < 0)
        fail("openpty", proc);
    struct termios mode{};
    if (!pty->tcGetAttr(&mode)) fail("tcgetattr", proc);
    mode.c_iflag |= IXON | IXOFF | IUTF8;
    mode.c_cc[VERASE] = 127;
    if (!pty->tcSetAttr(&mode) || !pty->setWinSize(24, 80, 384, 640))
        fail("PTY attributes", proc);

    proc.setUseUtmp(utmp);
    proc.setPtyChannels(KPtyProcess::AllChannels);
    proc.setWorkingDirectory(QDir::currentPath());
    proc.setEnv(QStringLiteral("PWD"), QDir::currentPath());
    proc.setEnv(QStringLiteral("TERM"), QStringLiteral("xterm-256color"));
    proc.setProgram(QStringLiteral("/bin/bash"));
    QObject::connect(&proc, &QProcess::errorOccurred, [&proc](QProcess::ProcessError e) {
        std::fprintf(stderr, "kpty: Qt error %d: %s\n", int(e), qPrintable(proc.errorString()));
    });
    std::fprintf(stderr, "kpty: starting Bash\n");
    proc.start();
    // The child has its own copy of this flag already. Avoid launching a
    // second utmp helper during parent cleanup of an unsuccessful start.
    proc.setUseUtmp(false);
    if (!proc.waitForStarted(12000)) fail("waitForStarted", proc);
    const auto pid = pid_t(proc.processId());
    std::fprintf(stderr, "kpty: started pid=%d foreground=%d\n",
                 int(pid), int(tcgetpgrp(pty->masterFd())));
    if (pid <= 0 || tcgetpgrp(pty->masterFd()) != pid) fail("foreground", proc);

    // Echoed input cannot contain the expected expansion. Verify all three
    // standard streams, the PTY writer, the reader and real Bash evaluation.
    const QByteArray command =
        "[[ -t 0 && -t 1 && -t 2 ]] && echo kpty$((6*7))\r";
    if (pty->write(command) != command.size()) fail("write", proc);
    QByteArray reply;
    QElapsedTimer timer;
    timer.start();
    while (!reply.contains("kpty42\n") && timer.elapsed() < 10000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 25);
        reply += pty->readAll();
        reply.replace("\r", "");
        if (reply.size() > 8192) fail("excess PTY output", proc);
        QThread::msleep(10);
    }
    if (!reply.contains("kpty42\n")) fail("Bash reply", proc);
    std::fprintf(stderr, "kpty: verified Bash arithmetic through PTY\n");

    // Observe shutdown separately. The test covers PTY startup and I/O even
    // on kernels without delivery of user-installed SIGCHLD handlers.
    if (pty->write("exit\r") != 5 || !pty->waitForBytesWritten(2000))
        fail("sending exit", proc);
    if (!proc.waitForFinished(2000)) {
        int status = 0;
        if (waitpid(pid, &status, WNOHANG) != pid || !WIFEXITED(status) || WEXITSTATUS(status))
            fail("Bash exit", proc);
        std::fprintf(stderr, "kpty: reaped Bash via waitpid, Qt missed child notification\n");
    } else if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
        fail("Bash exit code", proc);
    }
    worker.quit();
    if (!worker.wait(2000)) fail("worker join", proc);
    std::fprintf(stderr, "kptytest OK\n");
    _exit(0);
}
