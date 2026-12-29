/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by desktopuser. Console, Steam and a sibling app have the same
 * Linux UID. The only test rendezvous is a sealed desktop surface + pipe,
 * exactly as for X11. No Valve download, account or real secret. */
#include <arpa/inet.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/un.h>
#include <time.h>
#include "../examples/steam_install.h"

struct profile_sync { int ready, shmid, semid, port; };
#define PROFILE_SHM "/dev/shm/usherb-profile-check"
#define PROFILE_RT DESKTOP_RUN "/.profile-check"
#define PROFILE_MARK STEAM_HOME "/.profile-check"
#define PROFILE_KEY 0x537403

static int profile_wait(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    return 0;
}

static int profile_socket(int server)
{
    struct sockaddr_un u = {.sun_family = AF_UNIX, .sun_path = "\0usherb-profile-check"};
    socklen_t len = sizeof u.sun_family + sizeof "\0usherb-profile-check" - 1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (server) {
        if (!bind(fd, (void *)&u, len) && !listen(fd, 2)) return fd;
    } else if (connect(fd, (void *)&u, len) < 0 && (errno == ECONNREFUSED ||
               errno == ENOENT || errno == EACCES)) return fd;
    close(fd);
    return -1;
}

static int profile_mark(const char *path, char c)
{
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, &c, 1) == 1 && !close(fd));
    return 0;
}

static int profile_read(const char *path, char c)
{
    char v;
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0 && read(fd, &v, 1) == 1 && v == c && !close(fd));
    return 0;
}

/* Reproduce the on-disk state after an interrupted installation using
 * one-byte fixtures only. No path in the real client tree is touched. */
static int profile_bootstrap(void)
{
    const char *dir = STEAM_HOME "/.bootstrap-check";
    const char *target = STEAM_HOME "/.bootstrap-check/steam";
    const char *legacy = STEAM_HOME "/.bootstrap-check/.new-bootstrap";
    char partial[STEAM_STAGE_BYTES];
    struct stat st;
    CHECK(!mkdir(dir, 0700) && !profile_mark(legacy, 'L'));
    int fd = steam_stage_open(target, partial);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && !fstat(fd, &st));
    CHECK(S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0600);
    CHECK(write(fd, "P", 1) == 1 && !close(fd));
    CHECK(lstat(target, &st) < 0 && errno == ENOENT);

    CHECK(!steam_install_bootstrap(target, (const unsigned char *)"A", 1));
    CHECK(!lstat(target, &st) && S_ISREG(st.st_mode) && st.st_uid == DESKTOP_UID &&
          (st.st_mode & 07777) == 0700 && st.st_nlink == 1 && st.st_size == 1);
    CHECK(steam_install_bootstrap(target, (const unsigned char *)"B", 1) < 0 && errno == EEXIST);
    CHECK(!profile_read(target, 'A') && !profile_read(legacy, 'L') && !profile_read(partial, 'P'));
    CHECK(!unlink(target) && !unlink(legacy) && !unlink(partial) && !rmdir(dir));
    return 0;
}

static int profile_game(int output)
{
    pid_t parent = getppid();
    int fd = open(PROFILE_MARK, O_RDONLY);
    CHECK(fd > 4 && dup2(fd, 0) == 0 && dup2(output, 1) == 1);
    CHECK(!syscall(USHERB_ENTER_GAME) && syscall(USHERB_IS_GAME) == 1);
    CHECK(identity() && !syscall(USHERB_IS_STEAM) && !syscall(USHERB_PRIVATE_TMP));
    CHECK(DENIED(syscall(USHERB_ENTER_STEAM)) && DENIED(syscall(USHERB_ENTER_GAME)));
    CHECK(DENIED(syscall(USHERB_ENTER_CONSOLE)) && DENIED(kill(parent, 0)));
    CHECK(open("/dev/ptmx", O_RDWR) < 0 && open("/dev/tty", O_RDWR) < 0);
    CHECK(open(PROFILE_MARK, O_RDONLY) < 0 && open(PROFILE_RT, O_RDONLY) < 0 &&
          open(PROFILE_SHM, O_RDONLY) < 0 && open("/proc/self/root" PROFILE_MARK, O_RDONLY) < 0);
    char c, cwd[64];
    CHECK(read(0, &c, 1) == 0); /* client file on stdin became /dev/null */
    CHECK(fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    CHECK(fcntl(3, F_GETFD) < 0 && errno == EBADF); /* no X11 frame or input */
    CHECK(fcntl(4, F_GETFD) < 0 && errno == EBADF);
    CHECK(getcwd(cwd, sizeof cwd) && !strcmp(cwd, GAME_HOME));
    struct desktop_account account;
    CHECK(!desktop_account_read(&account));
    CHECK(profile_socket(0) >= 0);
    CHECK(!profile_mark(PROFILE_RT, 'G') && !profile_read(GAME_RUN_STORE "/.profile-check", 'G'));
    CHECK(!unlink(PROFILE_RT));
    CHECK(write(1, "G", 1) == 1); /* explicitly retained one-way stdout */
    return 0;
}

static int profile_owner(int frame, int input)
{
    CHECK(!syscall(USHERB_ENTER_STEAM_WINDOW, frame, input));
    struct profile_sync *p = mmap(NULL, USHERB_XWINDOW_BYTES, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, 3, 0);
    CHECK(p != MAP_FAILED && identity() && syscall(USHERB_IS_STEAM) == 1);
    CHECK(DENIED(syscall(USHERB_ENTER_DESKTOP)) && DENIED(syscall(USHERB_ENTER_CONSOLE)));
    CHECK(!syscall(USHERB_PRIVATE_TMP) && !syscall(USHERB_PRIVATE_TMP));
    CHECK(open("/dev/tty", O_RDWR) < 0 && open("/dev/fb0", O_RDWR) < 0);
    CHECK(open(DESKTOP_HOME, O_RDONLY | O_DIRECTORY) < 0);
    CHECK(DENIED(syscall(USHERB_ENTER_GAME_WINDOW, 3, 4)));
    struct desktop_account account;
    CHECK(!desktop_account_read(&account));
    CHECK(!profile_bootstrap());
    CHECK(!profile_mark(PROFILE_MARK, 'S') && !profile_mark(PROFILE_RT, 'T'));
    CHECK(!profile_read(STEAM_RUN_STORE "/.profile-check", 'T'));
    CHECK(!profile_mark(PROFILE_SHM, 'M'));
    CHECK(profile_socket(1) >= 0);
    p->shmid = shmget(PROFILE_KEY, 4096, IPC_CREAT | IPC_EXCL | 0600);
    p->semid = semget(PROFILE_KEY, 1, IPC_CREAT | IPC_EXCL | 0600);
    CHECK(p->shmid >= 0 && p->semid >= 0);
    struct shmid_ds st;
    CHECK(!shmctl(p->shmid, IPC_STAT, &st) && st.shm_perm.uid == DESKTOP_UID);
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    socklen_t len = sizeof local;
    CHECK(listener >= 0 && !bind(listener, (void *)&local, len) && !listen(listener, 2));
    CHECK(!getsockname(listener, (void *)&local, &len) && local.sin_port);
    p->port = local.sin_port;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(syscall(USHERB_IS_STEAM) != 1 || profile_read(PROFILE_MARK, 'S'));
    CHECK(!profile_wait(pid));
    int channel[2];
    CHECK(!pipe2(channel, O_CLOEXEC));
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(profile_game(channel[1]));
    char proof;
    CHECK(!close(channel[1]) && !profile_wait(pid));
    CHECK(read(channel[0], &proof, 1) == 1 && proof == 'G' && !close(channel[0]));
    CHECK(open(GAME_HOME, O_RDONLY) < 0);
    __atomic_store_n(&p->ready, 1, __ATOMIC_RELEASE);
    char c = 0;
    for (int i = 0; i < 3000 && read(4, &c, 1) < 0 && errno == EAGAIN; ++i) usleep(10000);
    CHECK(c == 'Q');
    CHECK(!profile_read(PROFILE_SHM, 'M') && !profile_read(PROFILE_RT, 'T') &&
          !profile_read(PROFILE_MARK, 'S'));
    CHECK(!unlink(PROFILE_MARK) && !unlink(PROFILE_RT) && !unlink(PROFILE_SHM));
    CHECK(!shmctl(p->shmid, IPC_RMID, NULL) && !semctl(p->semid, 0, IPC_RMID));
    return 0;
}

#include "x_authority.inc"

static int profile_sibling(pid_t owner, struct profile_sync copy)
{
    CHECK(!syscall(USHERB_ENTER_DESKTOP) && !syscall(USHERB_PRIVATE_TMP));
    CHECK(identity() && !syscall(USHERB_IS_STEAM));
    CHECK(!xauth_test());
    CHECK(DENIED(syscall(USHERB_ENTER_GAME)));
    CHECK(DENIED(syscall(USHERB_ENTER_STEAM)) && DENIED(syscall(USHERB_ENTER_CONSOLE)));
    char path[80];
    snprintf(path, sizeof path, "/proc/%d/status", (int)owner);
    CHECK(access(path, F_OK) < 0 && DENIED(kill(owner, 0)) &&
          DENIED(syscall(SYS_tgkill, owner, owner, 0)));
    CHECK(open(PROFILE_MARK, O_RDONLY) < 0 && unlink(PROFILE_MARK) < 0 &&
          open("/proc/self/root" PROFILE_MARK, O_RDONLY) < 0 &&
          open(STEAM_RUN_STORE "/.profile-check", O_RDONLY) < 0);
    CHECK(!profile_mark(PROFILE_RT, 'G') && !profile_read(PROFILE_RT, 'G'));
    CHECK(!profile_mark(PROFILE_SHM, 'P') && !profile_read(PROFILE_SHM, 'P'));
    CHECK(!unlink(PROFILE_RT) && !unlink(PROFILE_SHM));
    struct shmid_ds st;
    CHECK(shmctl(copy.shmid, IPC_STAT, &st) == -1 && errno == EACCES);
    CHECK(shmget(PROFILE_KEY, 4096, 0) == -1 && errno == ENOENT);
    CHECK(semctl(copy.semid, 0, GETVAL) == -1 && errno == EACCES);
    CHECK(semget(PROFILE_KEY, 1, 0) == -1 && errno == ENOENT);
    CHECK(profile_socket(0) >= 0 && profile_socket(1) >= 0);
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_port = copy.port,
                                 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(client >= 0 && connect(client, (void *)&local, sizeof local) < 0 &&
          errno == ECONNREFUSED);
    return 0;
}

/* A separately launched game gets its own fresh channel. Keeping the
   client alive also checks that the two domains can safely coexist. */
static int profile_game_window(int client_frame, int client_events, pid_t owner)
{
    int frame = memfd_create("standalone-game", MFD_NOEXEC_SEAL | MFD_ALLOW_SEALING);
    int input[2];
    CHECK(frame >= 0 && !ftruncate(frame, USHERB_XWINDOW_BYTES));
    CHECK(!pipe2(input, O_NONBLOCK | O_CLOEXEC));
    /* A seat process with an existing child cannot itself change
       domain. Check channel validation separately in a fresh child. */
    CHECK(syscall(USHERB_ENTER_GAME_WINDOW, frame, input[0]) < 0 && errno == EBUSY);
    CHECK(write(input[1], "I", 1) == 1);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(syscall(USHERB_ENTER_GAME_WINDOW, frame, input[0]) < 0 && errno == EACCES);
        CHECK(!fcntl(frame, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
        CHECK(!syscall(USHERB_ENTER_GAME_WINDOW, frame, input[0]));
        CHECK(identity() && syscall(USHERB_IS_GAME) == 1 && !syscall(USHERB_IS_STEAM));
        CHECK(!syscall(USHERB_PRIVATE_TMP) && DENIED(kill(owner, 0)));
        CHECK(DENIED(syscall(USHERB_ENTER_GAME_WINDOW, 3, 4)));
        CHECK(fcntl(frame, F_GETFD) < 0 && errno == EBADF);
        CHECK(fcntl(input[0], F_GETFD) < 0 && errno == EBADF);
        CHECK(open(PROFILE_MARK, O_RDONLY) < 0 && open(PROFILE_RT, O_RDONLY) < 0);
        char c;
        CHECK(read(4, &c, 1) == 1 && c == 'I');
        CHECK(pwrite(3, "W", 1, 0) == 1);
        _exit(0);
    }
    CHECK(!profile_wait(pid));
    char c;
    CHECK(pread(frame, &c, 1, 0) == 1 && c == 'W');
    CHECK(pread(client_frame, &c, 1, 0) == 1 && c != 'W');
    CHECK(read(client_events, &c, 1) == -1 && errno == EAGAIN);
    CHECK(!close(frame) && !close(input[0]) && !close(input[1]));
    return 0;
}

static int profile_test(void)
{
    CHECK(!syscall(USHERB_IS_STEAM));
    int frame = memfd_create("profile-check", MFD_NOEXEC_SEAL | MFD_ALLOW_SEALING | MFD_CLOEXEC);
    int input[2];
    CHECK(frame >= 0 && !ftruncate(frame, USHERB_XWINDOW_BYTES));
    CHECK(!fcntl(frame, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
    CHECK(!pipe2(input, O_NONBLOCK | O_CLOEXEC));
    struct profile_sync *p = mmap(NULL, USHERB_XWINDOW_BYTES, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, frame, 0);
    CHECK(p != MAP_FAILED);
    pid_t owner = fork();
    CHECK(owner >= 0);
    if (!owner) _exit(profile_owner(frame, input[0]));
    for (int i = 0; i < 1000 && !__atomic_load_n(&p->ready, __ATOMIC_ACQUIRE); ++i) {
        int status;
        CHECK(waitpid(owner, &status, WNOHANG) == 0);
        usleep(10000);
    }
    CHECK(__atomic_load_n(&p->ready, __ATOMIC_ACQUIRE));
    if (getuid()) CHECK(open(PROFILE_MARK, O_RDONLY) < 0);
    CHECK(!profile_game_window(frame, input[0], owner));
    struct profile_sync copy = *p;
    pid_t other = fork();
    CHECK(other >= 0);
    if (!other) {
        if (syscall(USHERB_ENTER_STEAM) != -1 || errno != EBUSY) _exit(1);
        _exit(profile_sibling(owner, copy));
    }
    int failed_sibling = profile_wait(other);
    CHECK(write(input[1], "Q", 1) == 1 && !profile_wait(owner) && !failed_sibling);
    /* A completely reaped window must not leave the profile locked. */
    other = fork();
    CHECK(other >= 0);
    if (!other) _exit(syscall(USHERB_ENTER_STEAM) || !syscall(USHERB_IS_STEAM));
    CHECK(!profile_wait(other));
    puts("Private bootstrap retry and no replacement OK");
    puts("Steam profile isolation OK");
    return 0;
}
