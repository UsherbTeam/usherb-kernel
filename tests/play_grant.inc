/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by desktopuser. Test grants on a private VM with the bundled
   signed-off PE fixture. No account, title, library database or network. */
#include <stdlib.h>
#include <netinet/in.h>
#include "../sha256.h"
#include "game_ipc.inc"

#define TEST_APP 0xfffffffeUL
enum { PLAY_OK = 63 };

static int test_pe(unsigned char **data, unsigned *size)
{
    int fd = open("/usr/lib/wine/x86_64-windows/argv.exe", O_RDONLY);
    struct stat s;
    CHECK(fd >= 0 && !fstat(fd, &s) && s.st_size >= 256 && s.st_size <= USHERB_PLAY_MAX);
    *size = (unsigned)s.st_size;
    *data = malloc(*size);
    CHECK(*data && read(fd, *data, *size) == (ssize_t)*size && !close(fd));
    return 0;
}

static int test_offer(int expected, unsigned long app)
{
    CHECK(!syscall(USHERB_ENTER_STEAM) && !syscall(USHERB_PRIVATE_TMP));
    CHECK(DENIED(syscall(USHERB_PLAY_APPROVE, app, NULL)));
    CHECK(DENIED(syscall(USHERB_PLAY_APPROVE_FOLDER, app, NULL)));
    CHECK(DENIED(syscall(USHERB_PLAY_APPROVE_NET, app, NULL, 0UL)));
    CHECK(DENIED(syscall(USHERB_PLAY_NETWORK, 0UL)));
    CHECK(syscall(USHERB_PLAY_IS_FOLDER, app) == 0);
    CHECK(DENIED(syscall(USHERB_PLAY_PENDING)));
    CHECK(DENIED(syscall(USHERB_PLAY_PREVIEW)));
    CHECK(DENIED(syscall(USHERB_ENTER_PLAY_WINDOW, 3, 4, 0UL)));
    unsigned char *data;
    unsigned size;
    CHECK(!test_pe(&data, &size));
    for (int bad = 1; bad >= 0; --bad) {
        int fd = memfd_create("play-fixture", MFD_NOEXEC_SEAL | MFD_ALLOW_SEALING);
        if (bad) data[size - 1] ^= 1;
        CHECK(fd >= 0 && write(fd, data, size) == (ssize_t)size);
        CHECK(syscall(USHERB_PLAY_OFFER, app, fd) < 0 && errno == EACCES);
        CHECK(!fcntl(fd, F_ADD_SEALS,
                     F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE));
        CHECK(syscall(USHERB_PLAY_OFFER, TEST_APP - 2, fd) < 0 && errno == EACCES);
        if (bad || expected < 0) {
            CHECK(syscall(USHERB_PLAY_OFFER, app, fd) < 0 && errno == EACCES);
            if (bad) data[size - 1] ^= 1;
        } else {
            CHECK(!syscall(USHERB_PLAY_OFFER, app, fd));
            CHECK(syscall(USHERB_PLAY_OFFER, app, fd) < 0 && errno == EBUSY);
        }
        CHECK(!close(fd));
    }
    free(data);
    if (expected < 0) return 0;
    for (unsigned i = 0; i < 1000; ++i) {
        long result = syscall(USHERB_PLAY_STATUS);
        if (result == USHERB_PLAY_DONE + expected) return 0;
        CHECK(result == 0 || result == 1);
        usleep(10000);
    }
    return failed(__LINE__);
}

static int check_play_network(ino_t seat, int online)
{
    struct stat s;
    CHECK(!stat("/proc/self/ns/net", &s) && s.st_ino && (s.st_ino == seat) == online);
    /* Unshared profiles must retain local IPC even with the VM online.
       No external packets or DNS queries are needed for this test. */
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int server = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(server >= 0 && !bind(server, (const void *)&local, sizeof local) &&
          !listen(server, 1) && !close(server));
    if (online) return 0;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        struct stat child;
        CHECK(!stat("/proc/self/ns/net", &child) && child.st_ino == s.st_ino);
        struct sockaddr_in dest = {.sin_family = AF_INET, .sin_port = htons(443),
                                   .sin_addr.s_addr = htonl(0xc0000201)}; /* TEST-NET-1 */
        for (int udp = 0; udp <= 1; ++udp) {
            int fd = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, 0);
            CHECK(fd >= 0);
            CHECK(connect(fd, (const void *)&dest, sizeof dest) < 0 && errno == ENETUNREACH);
            CHECK(!close(fd));
        }
        _exit(0);
    }
    return profile_wait(pid);
}

static int check_game_view(unsigned round)
{
    static const char *names[] = {GAME_HOME "/.private-approval-test", GAME_TMP "/.private-approval-test"};
    CHECK(open(GAME_HOME "-fffffffe", O_RDONLY | O_DIRECTORY) < 0);
    CHECK(open(GAME_HOME "-fffffffd", O_RDONLY | O_DIRECTORY) < 0);
    for (unsigned i = 0; i < 2; ++i) {
        char c = 0;
        if (round == 1) {
            int fd = open(names[i], O_WRONLY | O_CREAT | O_EXCL, 0600);
            CHECK(fd >= 0 && write(fd, "G", 1) == 1 && !close(fd));
        } else if (round == 2) {
            CHECK(open(names[i], O_RDONLY) < 0 && errno == ENOENT);
            int fd = open(names[i], O_WRONLY | O_CREAT | O_EXCL, 0600);
            CHECK(fd >= 0 && write(fd, "F", 1) == 1 && !close(fd));
            CHECK(!unlink(names[i]));
        } else {
            int fd = open(names[i], O_RDONLY);
            CHECK(fd >= 0 && read(fd, &c, 1) == 1 && c == 'G' && !close(fd));
            CHECK(!unlink(names[i]));
        }
    }
    return 0;
}

/* Synchronize the synthetic game with its test seat over just fd 3/4.
   No clock-based assumption about when the sender or payload exits. */
static int play_pause(char stage)
{
    CHECK(pwrite(3, &stage, 1, 0) == 1);
    for (unsigned i = 0; i < 1000; ++i) {
        char c;
        ssize_t n = read(4, &c, 1);
        if (n == 1) {
            CHECK(c == stage);
            return 0;
        }
        CHECK(n < 0 && errno == EAGAIN);
        usleep(10000);
    }
    return failed(__LINE__);
}

static int play_sender_exit(pid_t source, long ticket, unsigned char *data, unsigned size,
                            const SHA256_HASH *digest)
{
    int frame = memfd_create("play-lifetime", MFD_NOEXEC_SEAL | MFD_ALLOW_SEALING);
    int input[2];
    CHECK(frame >= 0 && !ftruncate(frame, USHERB_XWINDOW_BYTES));
    CHECK(!fcntl(frame, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
    CHECK(!pipe2(input, O_NONBLOCK | O_CLOEXEC));
    pid_t view = fork();
    CHECK(view >= 0);
    if (!view) {
        CHECK(syscall(USHERB_ENTER_PLAY_WINDOW, frame, input[0], ticket) == (long)TEST_APP);
        CHECK(syscall(USHERB_IS_GAME) == 1 && !syscall(USHERB_IS_STEAM));
        CHECK(fcntl(USHERB_PLAY_PAYLOAD, F_GETFD) == FD_CLOEXEC && !play_pause('H'));
        /* The sender is gone and the first restart was rejected. The
           confirmed bytes must still be readable and unchanged. */
        CHECK(read(USHERB_PLAY_PAYLOAD, data, size) == (ssize_t)size);
        SHA256_HASH actual;
        Sha256Calculate(data, size, &actual);
        CHECK(!memcmp(&actual, digest, sizeof actual) && !close(USHERB_PLAY_PAYLOAD));
        CHECK(!play_pause('C') && open(STEAM_HOME, O_RDONLY) < 0);
        _exit(0);
    }
    for (int closed = 0; closed < 2; ++closed) {
        char stage = closed ? 'C' : 'H', c = 0;
        for (unsigned i = 0; i < 1000; ++i) {
            CHECK(pread(frame, &c, 1, 0) == 1);
            if (c == stage) break;
            usleep(10000);
        }
        CHECK(c == stage);
        if (!closed) {
            int status;
            CHECK(!kill(source, SIGKILL) && waitpid(source, &status, 0) == source &&
                  WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
            CHECK(!syscall(USHERB_PLAY_PENDING) && !syscall(USHERB_PLAY_PREVIEW));
        }
        /* No live STEAM group remains. Only the outstanding fd 5 can
           delay the next launch, even if the game itself stays open. */
        pid_t probe = fork();
        CHECK(probe >= 0);
        if (!probe) {
            long rc = syscall(USHERB_ENTER_STEAM);
            if (!closed) _exit(!(rc == -1 && errno == EBUSY));
            CHECK(!rc && !syscall(USHERB_PRIVATE_TMP) && !profile_ipc_empty(NULL, 1));
            _exit(0);
        }
        CHECK(!profile_wait(probe) && write(input[1], &stage, 1) == 1);
    }
    CHECK(!profile_wait(view) && !close(frame) && !close(input[0]) && !close(input[1]));
    puts("Approved payload survives sender exit, Steam restarts after last close OK");
    return 0;
}

/* No Steam files, network access or Windows code needed here. Each child
 * starts independently on the seat, as in steam-game prepare-runtime. */
static int test_runtime_stage(ino_t seat)
{
    const unsigned long app = TEST_APP - 1; /* even with an online grant */
    CHECK(DENIED(syscall(USHERB_RUNTIME_STAGE, TEST_APP - 2, USHERB_STAGE_CHECK, 0UL)));
    CHECK(syscall(USHERB_RUNTIME_STAGE, app, 0UL, 0UL) == -1 && errno == EINVAL);
    int fds[2];
    CHECK(!pipe2(fds, O_CLOEXEC | O_NONBLOCK));
    CHECK(syscall(USHERB_RUNTIME_STAGE, app, USHERB_STAGE_SEND, fds[1]) == -1 && errno == EACCES);
    CHECK(!close(fds[0]) && !close(fds[1]) && !pipe2(fds, O_CLOEXEC));
    CHECK(syscall(USHERB_RUNTIME_STAGE, app, USHERB_STAGE_SEND, fds[0]) == -1 && errno == EACCES);
    CHECK(syscall(USHERB_RUNTIME_STAGE, app, USHERB_STAGE_RECEIVE, fds[1]) == -1 && errno == EACCES);
    CHECK(syscall(USHERB_RUNTIME_STAGE, app, USHERB_STAGE_CHECK, fds[0]) == -1 && errno == EINVAL);
    int spare = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(spare >= 3 && syscall(USHERB_RUNTIME_STAGE, app, USHERB_STAGE_RECEIVE, spare) == -1 &&
          errno == EACCES);
    pid_t sides[2];
    for (unsigned send = 0; send < 2; ++send) {
        sides[send] = fork();
        CHECK(sides[send] >= 0);
        if (!sides[send]) {
            CHECK(!syscall(USHERB_RUNTIME_STAGE, app,
                           send ? USHERB_STAGE_SEND : USHERB_STAGE_RECEIVE, fds[send]));
            CHECK(identity() && !syscall(USHERB_PRIVATE_TMP));
            CHECK(syscall(USHERB_IS_STEAM) == send && syscall(USHERB_IS_GAME) == !send);
            CHECK(DENIED(syscall(USHERB_RUNTIME_STAGE, app, USHERB_STAGE_CHECK, 0UL)));
            CHECK(DENIED(syscall(USHERB_ENTER_CONSOLE)));
            CHECK(fcntl(fds[0], F_GETFD) < 0 && fcntl(fds[1], F_GETFD) < 0 && fcntl(spare, F_GETFD) < 0);
            struct stat st;
            CHECK(!fstat(send, &st) && S_ISFIFO(st.st_mode) &&
                  (fcntl(send, F_GETFL) & (O_ACCMODE | O_NONBLOCK)) == (int)send);
            CHECK(stat(send ? GAME_HOME : STEAM_HOME, &st) < 0 && errno == EACCES);
            CHECK(!check_play_network(seat, 0));
            if (send) {
                CHECK(write(1, "M4", 2) == 2);
            } else {
                char data[2];
                CHECK(read(0, data, sizeof data) == 2 && !memcmp(data, "M4", 2));
                CHECK(!read(0, data, sizeof data));
                CHECK(!profile_mark(GAME_HOME "/.install-stage", 'R'));
            }
            _exit(0);
        }
    }
    CHECK(!close(spare) && !close(fds[0]) && !close(fds[1]));
    CHECK(!profile_wait(sides[1]) && !profile_wait(sides[0]));
    for (unsigned same = 0; same < 2; ++same) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(!syscall(USHERB_RUNTIME_STAGE, same ? app : TEST_APP, USHERB_STAGE_CHECK, 0UL));
            CHECK(identity() && !syscall(USHERB_PRIVATE_TMP) && syscall(USHERB_IS_GAME) == 1);
            struct stat st;
            CHECK(!fstat(0, &st) && S_ISCHR(st.st_mode));
            CHECK(!check_play_network(seat, 0));
            if (same) {
                CHECK(!profile_read(GAME_HOME "/.install-stage", 'R') &&
                      !unlink(GAME_HOME "/.install-stage"));
            } else {
                CHECK(stat(GAME_HOME "/.install-stage", &st) < 0 && errno == ENOENT);
            }
            _exit(0);
        }
        CHECK(!profile_wait(child));
    }
    puts("Approved runtime transfer, one-way pipe, offline AppID check OK");
    return 0;
}

static int play_test(void)
{
    CHECK(!game_ipc_test());
    struct stat seat_network;
    CHECK(!stat("/proc/self/ns/net", &seat_network) && seat_network.st_ino);
    CHECK(syscall(USHERB_PLAY_PENDING) == 0);
    unsigned char *data;
    unsigned size;
    CHECK(!test_pe(&data, &size));
    SHA256_HASH digest;
    Sha256Calculate(data, size, &digest);
    CHECK(DENIED(syscall(USHERB_PLAY_IS_FOLDER, TEST_APP)));
    CHECK(!syscall(USHERB_PLAY_APPROVE_FOLDER, TEST_APP, digest.bytes));
    pid_t check = fork();
    CHECK(check >= 0);
    if (!check) {
        CHECK(!syscall(USHERB_ENTER_STEAM) && !syscall(USHERB_PRIVATE_TMP));
        CHECK(syscall(USHERB_PLAY_IS_FOLDER, TEST_APP) == 1);
        CHECK(!syscall(USHERB_PLAY_IS_FOLDER, TEST_APP - 1));
        int fd = memfd_create("wrong-type", MFD_NOEXEC_SEAL | MFD_ALLOW_SEALING);
        CHECK(fd >= 0 && write(fd, data, size) == (ssize_t)size);
        CHECK(!fcntl(fd, F_ADD_SEALS,
                     F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE));
        CHECK(syscall(USHERB_PLAY_OFFER, TEST_APP, fd) < 0 && errno == ENOEXEC);
        _exit(0);
    }
    CHECK(!profile_wait(check) && !syscall(USHERB_PLAY_PENDING));
    CHECK(!syscall(USHERB_PLAY_APPROVE, TEST_APP, digest.bytes));
    CHECK(DENIED(syscall(USHERB_PLAY_OFFER, TEST_APP, 5)));
    CHECK(syscall(USHERB_PLAY_APPROVE_NET, TEST_APP, NULL, 0UL) == -1 && errno == EINVAL);
    CHECK(syscall(USHERB_PLAY_APPROVE_NET, TEST_APP, digest.bytes, 2UL) == -1 && errno == EINVAL);
    CHECK(!syscall(USHERB_PLAY_APPROVE_NET, TEST_APP - 1, digest.bytes, 0UL));
    CHECK(!test_runtime_stage(seat_network.st_ino));
    long previous = 0;
    CHECK(syscall(USHERB_PLAY_PREVIEW) == 0);
    for (unsigned round = 0; round < 7; ++round) {
        unsigned long app = round == 2 ? TEST_APP - 1 : TEST_APP;
        int code = round < 5 ? PLAY_OK : round == 5 ? 126 : -1;
        pid_t source = fork();
        CHECK(source >= 0);
        if (!source) _exit(test_offer(code, app));
        if (round == 6) {
            CHECK(!profile_wait(source));
            break;
        }
        for (int i = 0; i < 1000 && !syscall(USHERB_PLAY_PENDING); ++i) usleep(10000);
        CHECK(syscall(USHERB_PLAY_PENDING) == 1);
        long shown = syscall(USHERB_PLAY_PREVIEW);
        CHECK(shown > 0 && (unsigned)shown == app && shown != previous);
        CHECK(syscall(USHERB_PLAY_NETWORK, shown) == (round == 2));
        CHECK(syscall(USHERB_PLAY_NETWORK, previous) < 0 && errno == ENOENT);
        if (!round) {
            int status;
            CHECK(!kill(source, SIGKILL) && waitpid(source, &status, 0) == source &&
                  WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        } else if (round <= 3) {
            pid_t view = fork();
            CHECK(view >= 0);
            if (!view) {
                int frame = memfd_create("play-screen", MFD_NOEXEC_SEAL | MFD_ALLOW_SEALING);
                int events[2];
                CHECK(frame >= 0 && !ftruncate(frame, USHERB_XWINDOW_BYTES));
                CHECK(!pipe2(events, O_NONBLOCK));
                CHECK(syscall(USHERB_ENTER_PLAY_WINDOW, frame, events[0], shown) < 0 && errno == EACCES);
                CHECK(!fcntl(frame, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL));
                CHECK(syscall(USHERB_ENTER_PLAY_WINDOW, frame, events[0], previous) < 0 && errno == ENOENT);
                CHECK(syscall(USHERB_PLAY_PREVIEW) == shown);
                CHECK(syscall(USHERB_ENTER_PLAY_WINDOW, frame, events[0], shown) == (long)app);
                CHECK(syscall(USHERB_IS_GAME) == 1 && !syscall(USHERB_IS_STEAM));
                CHECK(open(STEAM_HOME, O_RDONLY) < 0 && open(DESKTOP_HOME, O_RDONLY) < 0);
                CHECK(DENIED(syscall(USHERB_PLAY_STATUS)));
                CHECK(DENIED(syscall(USHERB_PLAY_APPROVE, TEST_APP, digest.bytes)));
                CHECK(fcntl(5, F_GETFD) == FD_CLOEXEC && (fcntl(5, F_GETFL) & 3) == O_RDONLY);
                CHECK((fcntl(5, F_GET_SEALS) & 47) == 47 && write(5, "x", 1) < 0);
                CHECK(read(5, data, size) == (ssize_t)size);
                SHA256_HASH actual;
                Sha256Calculate(data, size, &actual);
                CHECK(!memcmp(&actual, &digest, sizeof actual));
                CHECK(DENIED(syscall(USHERB_PLAY_APPROVE_NET, app, digest.bytes, 0UL)));
                CHECK(DENIED(syscall(USHERB_PLAY_NETWORK, shown)));
                CHECK(!check_play_network(seat_network.st_ino, round == 2));
                CHECK(!check_game_view(round));
                CHECK(!game_ipc_view(round));
                _exit(PLAY_OK);
            }
            int status;
            CHECK(waitpid(view, &status, 0) == view && WIFEXITED(status) &&
                  WEXITSTATUS(status) == PLAY_OK && !profile_wait(source));
        } else if (round == 4) {
            CHECK(!play_sender_exit(source, shown, data, size, &digest));
        } else {
            CHECK(!syscall(USHERB_PLAY_APPROVE, TEST_APP, NULL));
            CHECK(!profile_wait(source));
        }
        CHECK(!syscall(USHERB_PLAY_PENDING) && !syscall(USHERB_PLAY_PREVIEW));
        previous = shown;
    }
    CHECK(!syscall(USHERB_PLAY_APPROVE, TEST_APP - 1, NULL));
    free(data);
    puts("AppID network consent, loopback and offline child TCP UDP OK");
    puts("Distinct AppID Home and temporary storage OK");
    puts("Play approval, transfer, sender exit and revoke OK");
    return 0;
}
