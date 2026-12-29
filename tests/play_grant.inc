/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by desktopuser. Test grants on a private VM with the bundled
   signed-off PE fixture. No account, title, library database or network. */
#include <stdlib.h>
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

static int play_test(void)
{
    CHECK(!game_ipc_test());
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
    CHECK(!syscall(USHERB_PLAY_APPROVE, TEST_APP - 1, digest.bytes));
    long previous = 0;
    CHECK(syscall(USHERB_PLAY_PREVIEW) == 0);
    for (unsigned round = 0; round < 6; ++round) {
        unsigned long app = round == 2 ? TEST_APP - 1 : TEST_APP;
        int code = round < 4 ? PLAY_OK : round == 4 ? 126 : -1;
        pid_t source = fork();
        CHECK(source >= 0);
        if (!source) _exit(test_offer(code, app));
        if (round == 5) {
            CHECK(!profile_wait(source));
            break;
        }
        for (int i = 0; i < 1000 && !syscall(USHERB_PLAY_PENDING); ++i) usleep(10000);
        CHECK(syscall(USHERB_PLAY_PENDING) == 1);
        long shown = syscall(USHERB_PLAY_PREVIEW);
        CHECK(shown > 0 && (unsigned)shown == app && shown != previous);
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
                CHECK(!check_game_view(round));
                CHECK(!game_ipc_view(round));
                _exit(PLAY_OK);
            }
            int status;
            CHECK(waitpid(view, &status, 0) == view && WIFEXITED(status) &&
                  WEXITSTATUS(status) == PLAY_OK && !profile_wait(source));
        } else {
            CHECK(!syscall(USHERB_PLAY_APPROVE, TEST_APP, NULL));
            CHECK(!profile_wait(source));
        }
        CHECK(!syscall(USHERB_PLAY_PENDING) && !syscall(USHERB_PLAY_PREVIEW));
        previous = shown;
    }
    CHECK(!syscall(USHERB_PLAY_APPROVE, TEST_APP - 1, NULL));
    free(data);
    puts("Distinct AppID Home and temporary storage OK");
    puts("Play approval, transfer, sender exit and revoke OK");
    return 0;
}
